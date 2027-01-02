// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2019 MediaTek Inc.
 * BL8000 adaptation of wifi_pwr_on and wmt_chrdev_wifi. Matched against
 * wmt_chrdev_wifi.ko +41fc, +427c, +3e6c..+4198 and +433c. Only one
 * consumer. Registering its functions is separate from starting it.
 */
#include <linux/atomic.h>
#include <linux/capability.h>
#include <linux/device.h>
#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/soc/mediatek/bl8000-nvdata.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include <conninfra.h>
#include <bl8000_wmt.h>

#ifdef CONFIG_MTK_BL8000_WLAN
#include <bl8000_wlan.h>
#include <linux/soc/mediatek/mt6877-emi.h>
int mtk_wcn_wlan_gen4_init(void);
void mtk_wcn_wlan_gen4_exit(void);
#endif

enum wmt_state {
	WMT_OFF, WMT_STARTING, WMT_ON, WMT_STOPPING, WMT_RESET,
	WMT_PARKED, WMT_FAULT,
};

static const char * const states[] = {
	"off", "starting", "on", "stopping", "reset", "parked", "fault",
};

/* admin serializes user requests and PM. Guard the copied callbacks,
 * power, epoch and the private calibration buffer with owner. A reset
 * worker must be able to take owner while admin is cancelling it. */
static DEFINE_MUTEX(admin);
static DEFINE_MUTEX(owner);
static atomic_t permit = ATOMIC_INIT(0);
static struct MTK_WCN_WLAN_CB_INFO client;
static struct task_struct *consumer;
static u8 *calibration;
static enum wmt_state state;
static bool bound, loaded, sleeping, closing, need_remove;
static bool resume_requested;
static u32 generation, restarting, parked, resumes, recoveries;
static int failure, cleanup;

/* Historical, per accepted manual check or start. All fields below are protected
 * by owner. A successful stop, recovery or resume does not start a new
 * attempt and may not overwrite the original failure.
 */
struct wmt_attempt {
	u32 number;
	const char *step;
	int error;
	unsigned int driver;
	const char *nv_step;
	int nv_error;
	const char *cal_mode;
	const char *cal_check;
	const char *cal_detail;
	const char *cal_path;
	const char *cal_tail;
};

static struct wmt_attempt attempt;

static bool owns_device(void)
{
#ifdef CONFIG_MTK_BL8000_WLAN
	return bl8000_wlan_owns_power() || bl8000_wlan_owns_rf();
#else
	return false;
#endif
}

static int normalized(int ret)
{
	return ret > 0 || ret < -MAX_ERRNO ? -EIO : ret;
}

static int driver_snapshot(unsigned int *stage)
{
#ifdef CONFIG_MTK_BL8000_WLAN
	return bl8000_wlan_snapshot(stage);
#else
	*stage = 0;
	return 0;
#endif
}

static void begin_attempt(void)
{
	u32 next = attempt.number + 1;

	lockdep_assert_held(&owner);
	attempt = (struct wmt_attempt){ .number = next ?: 1 };
	failure = cleanup = 0;
}

static int first_failure(const char *step, int error, unsigned int driver)
{
	lockdep_assert_held(&owner);
	if (attempt.number && error && !attempt.error) {
		attempt.step = step;
		attempt.error = normalized(error);
		attempt.driver = driver;
	}
	return error;
}

static void driver_failure(const char *step, int fallback)
{
	unsigned int stage;
	int error;

	lockdep_assert_held(&owner);
	error = driver_snapshot(&stage);
	first_failure(step, error ?: fallback, error ? stage : 0);
}

static void forget_calibration(void)
{
	lockdep_assert_held(&owner);
	if (calibration) {
		memzero_explicit(calibration, BL8000_WIFI_CAL_SIZE);
		kfree(calibration);
		calibration = NULL;
	}
}

int mtk_wcn_wlan_reg(struct MTK_WCN_WLAN_CB_INFO *ops)
{
	int ret = 0;

	if (!ops || !ops->wlan_probe_cb || !ops->wlan_remove_cb)
		return -EINVAL;
	mutex_lock(&owner);
	if (!bound || closing)
		ret = -ENODEV;
	else if (client.wlan_probe_cb || state != WMT_OFF)
		ret = -EBUSY;
	else
		client = *ops;
	mutex_unlock(&owner);
	return ret;
}
EXPORT_SYMBOL_GPL(mtk_wcn_wlan_reg);

int mtk_wcn_wlan_unreg(void)
{
	int ret = 0;

	mutex_lock(&owner);
	if (state != WMT_OFF || need_remove || atomic_read(&permit) || owns_device())
		ret = -EBUSY;
	else
		memset(&client, 0, sizeof(client));
	mutex_unlock(&owner);
	return ret;
}
EXPORT_SYMBOL_GPL(mtk_wcn_wlan_unreg);

int get_wifi_process_status(void)
{
	enum wmt_state snapshot = READ_ONCE(state);

	return snapshot == WMT_STARTING || snapshot == WMT_STOPPING || snapshot == WMT_RESET;
}
EXPORT_SYMBOL_GPL(get_wifi_process_status);

int get_wifi_powered_status(void)
{
	return READ_ONCE(state) == WMT_ON;
}
EXPORT_SYMBOL_GPL(get_wifi_powered_status);

/* Reached only from the registered AXI probe, synchronously, before PG.
 * A recovery or resume reuses this explicitly granted RAM copy. */
int bl8000_wmt_calibration(void *out, size_t bytes)
{
	if (!out || bytes != BL8000_WIFI_CAL_SIZE)
		return -EINVAL;
	if (READ_ONCE(consumer) != current)
		return -EPERM;
	lockdep_assert_held(&owner);
	if (!calibration || state != WMT_STARTING || !atomic_read(&permit) ||
	    closing || sleeping || !bound)
		return -EACCES;
	memcpy(out, calibration, bytes);
	return 0;
}

/* Do not take down a running MCU or a live DMA mapping from here.
 * Its owner has to drain first. If PG failed while the WM was never
 * granted, an incomplete supplier rollback has its own retry path. */
static int release_locked(enum wmt_state next, const char *step)
{
	int ret = 0, power;

	lockdep_assert_held(&owner);
	/* Preserve a runtime driver failure before any release callback. */
	if (state == WMT_ON)
		driver_failure("gen4m", 0);
	WRITE_ONCE(state, WMT_STOPPING);
	if (need_remove || owns_device()) {
		ret = client.wlan_remove_cb ? normalized(client.wlan_remove_cb()) : -ENODEV;
		if (!ret && owns_device())
			ret = -EBUSY;
		if (!ret)
			need_remove = false;
	}
	power = conninfra_wlan_power_state();
	if (!ret && power == -EUCLEAN && !need_remove && !owns_device()) {
		ret = normalized(conninfra_pwr_off(CONNDRV_TYPE_WIFI));
		power = conninfra_wlan_power_state();
	}
	if (!ret && power)
		ret = power < 0 ? power : -EBUSY;
	cleanup = ret;
	if (ret) {
		driver_failure(step, ret);
		atomic_set(&permit, 0);
		resume_requested = false;
		WRITE_ONCE(state, WMT_FAULT);
	} else {
		WRITE_ONCE(state, next);
	}
	return ret;
}

static int start_locked(const char *step)
{
	unsigned int stage;
	int ret, driver_error;

	lockdep_assert_held(&owner);
	if (!atomic_read(&permit) || closing || !bound || sleeping)
		return first_failure(step, -ECANCELED, 0);
	if (!loaded || !client.wlan_probe_cb || !client.wlan_remove_cb || !calibration)
		return first_failure(step, -ENOLINK, 0);
	if (need_remove || owns_device() || conninfra_wlan_power_state())
		return first_failure(step, -EBUSY, 0);
	WRITE_ONCE(state, WMT_STARTING);
	WRITE_ONCE(consumer, current);
	ret = normalized(client.wlan_probe_cb());
	WRITE_ONCE(consumer, NULL);
	/* AXI only rolls back its private staging before PG. Once power
	 * is owned we preserve the first error, revoke permission, and
	 * run release_locked exactly once. A second explicit stop can
	 * retry a failed release, never a second station destruction.
	 */
	need_remove = !ret || owns_device();
	driver_error = driver_snapshot(&stage);
#ifdef CONFIG_MTK_BL8000_WLAN
	if (ret && stage == BL_WLAN_QUIESCE)
		need_remove = true;
	if (!ret && (stage != BL_WLAN_ON || driver_error || !bl8000_wlan_owns_power()))
		ret = -EIO;
#endif
	if (ret)
		first_failure(step, driver_error ?: ret, driver_error ? stage : 0);
	if (!ret && conninfra_wlan_power_state() != 1)
		ret = first_failure("power", -EIO, 0);
	if (!ret && (!atomic_read(&permit) || conninfra_reset_stop_only()))
		ret = -ECANCELED;
	if (!ret) {
		failure = cleanup = 0;
		WRITE_ONCE(state, WMT_ON);
		return 0;
	}
	failure = first_failure(step, ret, 0);
	atomic_set(&permit, 0);
	if (release_locked(WMT_OFF, "cleanup"))
		return cleanup;
	return ret;
}

/* Reset work calls pre and post separately. No mutex is transferred
 * between tasks. Confirm the permit again after the provider's OFF edge. */
int bl8000_wmt_reset_pre(void)
{
	bool restart;
	int ret;

	mutex_lock(&owner);
	if (!bound || state != WMT_ON || !need_remove) {
		ret = -ENOTCONN;
		goto out;
	}
	restarting = generation;
	restart = atomic_read(&permit) && !sleeping && !closing &&
		  !conninfra_reset_stop_only();
	ret = release_locked(restart ? WMT_RESET : WMT_OFF, "reset_pre");
	if (ret || !restart || conninfra_reset_stop_only()) {
		bool was_permitted = atomic_xchg(&permit, 0);

		if (!ret) {
			WRITE_ONCE(state, WMT_OFF);
			/* A concurrent manual stop or park is intentional. */
			if (was_permitted && !sleeping && !closing)
				failure = first_failure("reset_pre", -ECANCELED, 0);
		}
		forget_calibration();
	}
out:
	mutex_unlock(&owner);
	return ret;
}

int bl8000_wmt_reset_post(void)
{
	int ret;

	mutex_lock(&owner);
	/* A callback from a retired generation owns neither the current
	 * calibration nor its diagnostic receipt.
	 */
	if (state != WMT_RESET || generation != restarting) {
		ret = -ECANCELED;
		goto out;
	}
	if (!atomic_read(&permit) || closing || sleeping || conninfra_reset_stop_only()) {
		ret = -ECANCELED;
	} else {
		ret = start_locked("reset_post");
		if (!ret)
			recoveries++;
	}
	if (ret) {
		bool was_permitted = atomic_xchg(&permit, 0);

		if (ret != -ECANCELED || was_permitted)
			failure = first_failure("reset_post", ret, 0);
		/* A cancelled post has no authority to power-cycle. The pre
		 * callback already completed removal before WMT_RESET.
		 */
		if (state == WMT_RESET) {
			cleanup = need_remove || owns_device() || conninfra_wlan_power_state() ?
				  -EBUSY : 0;
			WRITE_ONCE(state, cleanup ? WMT_FAULT : WMT_OFF);
		}
		forget_calibration();
	}
out:
	mutex_unlock(&owner);
	return ret;
}

/* The Gen4m platform driver registers the callback pair from its own
 * probe. Never wait for probe under owner, or initialize a second copy. */
static int load_station(void)
{
#ifdef CONFIG_MTK_BL8000_WLAN
	int ret;

	lockdep_assert_held(&admin);
	if (loaded)
		return 0;
	ret = normalized(mtk_wcn_wlan_gen4_init());
	if (!ret) {
		mutex_lock(&owner);
		loaded = true;
		mutex_unlock(&owner);
	}
	return ret;
#else
	return -EOPNOTSUPP;
#endif
}

/* Validate in place before any power permit. Keep only closed labels,
 * never the offsets, lengths, tags, identity or contents of the record.
 */
static int validate_calibration(void)
{
#ifdef CONFIG_MTK_BL8000_WLAN
	struct bl8000_wlan_cal_status result = {};
	int ret;

	lockdep_assert_held(&owner);
	BUILD_BUG_ON(BL8000_WIFI_CAL_SIZE != BL8000_WLAN_CAL_BYTES);
	ret = bl8000_wlan_cal_check(calibration, BL8000_WIFI_CAL_SIZE, &result);
	attempt.cal_check = ret ? "failed" : "ok";
	attempt.cal_detail = result.detail;
	attempt.cal_path = result.path;
	attempt.cal_tail = result.tail;
	return ret ? first_failure("gen4m", ret, BL_WLAN_CAL_FILE) : 0;
#else
	return -EOPNOTSUPP;
#endif
}

static int manual_request(bool check_only)
{
	struct bl_nv_failure nv = {};
	int ret;

	lockdep_assert_held(&admin);
	mutex_lock(&owner);
	if (closing) {
		mutex_unlock(&owner);
		return -ENODEV;
	}
	if (state == WMT_ON) {
		mutex_unlock(&owner);
		return -EALREADY;
	}
	if (sleeping || state != WMT_OFF || need_remove || calibration ||
	    resume_requested || atomic_read(&permit) ||
	    conninfra_reset_status() == -EINPROGRESS) {
		mutex_unlock(&owner);
		return -EBUSY;
	}
	begin_attempt();
	attempt.cal_mode = check_only ? "check" : "start";
	if (!check_only)
		pr_info("BL8000 Wi-Fi WMT begin=%u\n", attempt.number);
	if (!bound) {
		ret = first_failure("bind", -ENODEV, 0);
		goto done;
	}
	if (!IS_ENABLED(CONFIG_MTK_BL8000_WLAN)) {
		ret = first_failure("bind", -EOPNOTSUPP, 0);
		goto done;
	}
#ifdef CONFIG_MTK_BL8000_WLAN
	/* A second cold start can reuse the AXI binding. Do not attribute
	 * a previous Gen4m error to a fresh failure before its new probe.
	 */
	if (!owns_device() && !conninfra_wlan_power_state())
		bl8000_wlan_begin(loaded ? BL_WLAN_OFF : BL_WLAN_IDLE);
#endif
	if (!check_only) {
		mutex_unlock(&owner);
		ret = load_station();
		mutex_lock(&owner);
		if (ret) {
			driver_failure("bind", ret);
			goto done;
		}
		if (!client.wlan_probe_cb || !client.wlan_remove_cb || !bound || closing) {
			ret = first_failure("bind", -ENODEV, 0);
			goto done;
		}
	}
	if (conninfra_wlan_power_state() || owns_device()) {
		ret = first_failure("power", -EBUSY, 0);
		goto done;
	}
	calibration = kzalloc(BL8000_WIFI_CAL_SIZE, GFP_KERNEL);
	if (!calibration) {
		ret = bl_nv_fail(&nv, "wifi", "wifi_alloc", -ENOMEM);
		goto done;
	}
	/* Only the existing, fixed record. No caller-supplied path. */
	ret = bl8000_nv_wifi_read_status(calibration, BL8000_WIFI_CAL_SIZE, &nv);
	if (!ret && (!memchr_inv(calibration, 0, BL8000_WIFI_CAL_SIZE) ||
		     !memchr_inv(calibration, 0xff, BL8000_WIFI_CAL_SIZE)))
		ret = bl_nv_fail(&nv, "wifi", "wifi_empty", -ENODATA);
	if (!ret)
		ret = validate_calibration();
	if (!ret && (state != WMT_OFF || atomic_read(&permit) || owns_device() ||
		     conninfra_wlan_power_state() || conninfra_reset_status() == -EINPROGRESS))
		ret = first_failure("power", -EBUSY, 0);
	if (!ret && !check_only) {
		++generation;
		atomic_set(&permit, 1);
		ret = start_locked("gen4m");
	}
done:
	if (ret) {
		if (nv.error && !attempt.error) {
			first_failure(nv.step, nv.error, 0);
			attempt.nv_step = nv.detail;
			attempt.nv_error = nv.error;
		}
		atomic_set(&permit, 0);
		failure = first_failure("start", ret, 0);
	}
	if (ret || check_only)
		forget_calibration();
	if (!check_only)
		pr_info("BL8000 Wi-Fi WMT end=%u\n", attempt.number);
	mutex_unlock(&owner);
	return ret;
}

static int manual_stop(void)
{
	int ret = 0;

	lockdep_assert_held(&admin);
	atomic_set(&permit, 0);
	conninfra_cancel_whole_chip_rst();
	mutex_lock(&owner);
	++generation;
	resume_requested = false;
	if (bound && (state != WMT_OFF || need_remove || owns_device() ||
		      conninfra_wlan_power_state() == -EUCLEAN))
		ret = release_locked(WMT_OFF, "stop");
	forget_calibration();
	mutex_unlock(&owner);
	return ret;
}

#ifdef CONFIG_MTK_BL8000_WLAN
/* Only the first hit in the verified DMA range reaches this path.
 * Revoke in IRQ context. WMT handles teardown in the normal order,
 * without requesting a reset or replaying an incomplete release. */
static u32 emi_epoch;

static void emi_stop_workfn(struct work_struct *work)
{
	bool stop = false;

	mutex_lock(&admin);
	mutex_lock(&owner);
	if (READ_ONCE(emi_epoch) == generation && !atomic_read(&permit) &&
	    bound && !closing && state == WMT_ON) {
		driver_failure("gen4m", -EIO);
		stop = true;
	}
	mutex_unlock(&owner);
	if (stop) {
		int ret = manual_stop();

		mutex_lock(&owner);
		failure = ret ?: -EIO;
		mutex_unlock(&owner);
	}
	mutex_unlock(&admin);
}
static DECLARE_WORK(emi_stop_work, emi_stop_workfn);

void bl8000_wmt_emi_violation(void)
{
	u32 epoch = READ_ONCE(generation);

	if (!atomic_xchg(&permit, 0))
		return;
	bl8000_wlan_fail(BL_WLAN_POOL_FAULT, -EIO);
	WRITE_ONCE(emi_epoch, epoch);
	queue_work(system_unbound_wq, &emi_stop_work);
}
#endif

/* cfg80211 may notify the station with RTNL held. Closing the network
 * device there can deadlock. Withdraw the grant immediately, then let
 * process context drain the exact generation which lost its domain. */
static u32 regulatory_epoch;

static void regulatory_workfn(struct work_struct *work)
{
	mutex_lock(&admin);
	if (READ_ONCE(regulatory_epoch) == READ_ONCE(generation) &&
	    !atomic_read(&permit)) {
		int ret;

		mutex_lock(&owner);
		driver_failure("gen4m", 0);
		first_failure("regulatory", -EACCES, 0);
		mutex_unlock(&owner);
		ret = manual_stop();
		mutex_lock(&owner);
		failure = ret ?: -EACCES;
		mutex_unlock(&owner);
	}
	mutex_unlock(&admin);
}
static DECLARE_WORK(regulatory_work, regulatory_workfn);

void bl8000_wmt_regulatory_fault(void)
{
	u32 epoch = READ_ONCE(generation);

	if (!atomic_xchg(&permit, 0))
		return;
	WRITE_ONCE(regulatory_epoch, epoch);
	queue_work(system_unbound_wq, &regulatory_work);
}

static void resume_workfn(struct work_struct *work)
{
	int ret = -ESTALE;

	mutex_lock(&admin);
	mutex_lock(&owner);
	if (state != WMT_PARKED || !resume_requested)
		goto done;
	resume_requested = false;
	if (generation == parked && !closing && !sleeping && bound && calibration) {
		atomic_set(&permit, 1);
		ret = start_locked("resume");
	}
	if (!ret) {
		resumes++;
	} else {
		atomic_set(&permit, 0);
		if (state == WMT_PARKED)
			WRITE_ONCE(state, WMT_OFF);
		failure = first_failure("resume", ret, 0);
		forget_calibration();
	}
done:
	mutex_unlock(&owner);
	mutex_unlock(&admin);
}
static DECLARE_WORK(resume_work, resume_workfn);

/* No unverified WoWLAN retention. PM_SUSPEND_PREPARE runs before the
 * freezer in this 4.19 tree. Remove the station while its workers can
 * still finish. A failed removal vetoes suspend. PM_POST_SUSPEND also
 * runs when a later device aborts the transition; restore at most once. */
static int wmt_pm(struct notifier_block *nb, unsigned long action, void *ptr)
{
	bool restore = false;
	int ret = 0;

	if (action == PM_POST_SUSPEND) {
		mutex_lock(&owner);
		sleeping = false;
		restore = resume_requested && !closing && state == WMT_PARKED;
		mutex_unlock(&owner);
		if (restore)
			queue_work(system_freezable_wq, &resume_work);
		return NOTIFY_OK;
	}
	if (action != PM_SUSPEND_PREPARE)
		return NOTIFY_DONE;
	if (!mutex_trylock(&admin))
		return NOTIFY_BAD;
	if (!mutex_trylock(&owner)) {
		mutex_unlock(&admin);
		return NOTIFY_BAD;
	}
	if (!bound || closing)
		goto done;
	if (state == WMT_OFF && !need_remove && !calibration) {
		sleeping = true;
		goto done;
	}
	if (state != WMT_ON || conninfra_reset_status() == -EINPROGRESS ||
	    !calibration || !atomic_read(&permit)) {
		ret = -EBUSY;
		goto done;
	}
	sleeping = true;
	parked = generation;
	atomic_set(&permit, 0);
	mutex_unlock(&owner);
	conninfra_cancel_whole_chip_rst();
	mutex_lock(&owner);
	/* A racing stop-only reset (e.g. VCN13 OC) cannot earn a restart. */
	if (!calibration || !bound || closing || state != WMT_ON)
		ret = -ECANCELED;
	else
		ret = release_locked(WMT_PARKED, "suspend");
	if (ret) {
		first_failure("suspend", ret, 0);
		sleeping = false;
		forget_calibration();
	} else {
		resume_requested = true;
	}
done:
	mutex_unlock(&owner);
	mutex_unlock(&admin);
	return notifier_from_errno(ret);
}

static struct notifier_block wmt_notifier = { .notifier_call = wmt_pm };

static ssize_t state_show(struct kobject *obj, struct kobj_attribute *a, char *buf)
{
	struct wmt_attempt snapshot;
	unsigned int stage;
	int err, power, reset;
	ssize_t n;

	mutex_lock(&owner);
	snapshot = attempt;
	err = driver_snapshot(&stage);
	/* A driver failure may precede its asynchronous WMT teardown.
	 * Never mutate the receipt or launch work from this read.
	 */
	if (state == WMT_ON && !snapshot.error && err) {
		snapshot.error = normalized(err);
		snapshot.step = "gen4m";
		snapshot.driver = stage;
	}
	power = conninfra_wlan_power_state();
	reset = conninfra_reset_status();
	n = scnprintf(buf, PAGE_SIZE,
			"state=%s bound=%u driver=%u registered=%u grant=%d power=%d "
			"stage=%u driver_error=%d error=%d cleanup=%d reset=%d "
			"recoveries=%u parked=%u resumes=%u "
			"attempt=%u first_step=%s first_error=%d first_driver=%u "
			"nv_step=%s nv_error=%d cal_mode=%s cal_check=%s "
			"cal_detail=%s cal_path=%s cal_tail=%s\n",
			states[state], bound, IS_ENABLED(CONFIG_MTK_BL8000_WLAN),
			!!client.wlan_probe_cb, atomic_read(&permit), power,
			stage, err, failure, cleanup, reset, recoveries,
			resume_requested, resumes, snapshot.number,
			snapshot.step ?: "none", snapshot.error, snapshot.driver,
			snapshot.nv_step ?: "none", snapshot.nv_error,
			snapshot.cal_mode ?: "none", snapshot.cal_check ?: "unread",
			snapshot.cal_detail ?: "none", snapshot.cal_path ?: "none",
			snapshot.cal_tail ?: "none");
	mutex_unlock(&owner);
	return n;
}

static ssize_t command_store(struct kobject *obj, struct kobj_attribute *a,
			     const char *buf, size_t count)
{
	int ret;

	if (!capable(CAP_NET_ADMIN) || !capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!count || count > 16 || memchr(buf, 0, count))
		return -EINVAL;
	if (mutex_lock_interruptible(&admin))
		return -ERESTARTSYS;
	if (sysfs_streq(buf, "start-nvdata"))
		ret = manual_request(false);
	else if (sysfs_streq(buf, "check-nvdata"))
		ret = manual_request(true);
	else if (sysfs_streq(buf, "stop"))
		ret = manual_stop();
	else
		ret = -EINVAL;
	mutex_unlock(&admin);
	return ret ? ret : count;
}

static struct kobj_attribute state_attr = __ATTR_RO_MODE(state, 0400);
static struct kobj_attribute command_attr = __ATTR(command, 0200, NULL, command_store);
#ifdef CONFIG_MTK_BL8000_WLAN
static ssize_t memory_show(struct kobject *obj, struct kobj_attribute *a,
			   char *buf)
{
	return bl8000_wlan_memory_status(buf, PAGE_SIZE);
}
static struct kobj_attribute memory_attr = __ATTR_RO_MODE(memory, 0400);

static ssize_t caps_show(struct kobject *obj, struct kobj_attribute *a, char *buf)
{
	int n;

	mutex_lock(&owner);
	n = bl8000_wlan_caps_status(buf, PAGE_SIZE, attempt.number);
	mutex_unlock(&owner);
	return n;
}
static struct kobj_attribute caps_attr = __ATTR_RO_MODE(caps, 0400);

static ssize_t join_show(struct kobject *obj, struct kobj_attribute *a, char *buf)
{
	int n;

	mutex_lock(&owner);
	n = bl8000_join_status(buf, PAGE_SIZE, attempt.number);
	mutex_unlock(&owner);
	return n;
}
static struct kobj_attribute join_attr = __ATTR_RO_MODE(join, 0400);

static ssize_t roles_show(struct kobject *obj, struct kobj_attribute *a, char *buf)
{
	int n;

	mutex_lock(&owner);
	n = bl8000_role_status(buf, PAGE_SIZE, attempt.number);
	mutex_unlock(&owner);
	return n;
}
static struct kobj_attribute roles_attr = __ATTR_RO_MODE(roles, 0400);
#endif
static struct attribute *wmt_attrs[] = {
	&state_attr.attr, &command_attr.attr,
#ifdef CONFIG_MTK_BL8000_WLAN
	&memory_attr.attr,
	&caps_attr.attr,
	&join_attr.attr,
	&roles_attr.attr,
#endif
	NULL,
};
static const struct attribute_group wmt_group = { .attrs = wmt_attrs };

static int supplier(struct device *dev, const char *compat)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, compat);
	struct platform_device *pdev;
	int ret = -EPROBE_DEFER;

	if (!np || !of_device_is_available(np)) {
		of_node_put(np);
		return -ENODEV;
	}
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return ret;
	device_lock(&pdev->dev);
	if (device_is_bound(&pdev->dev) && platform_get_drvdata(pdev))
		ret = device_link_add(dev, &pdev->dev, DL_FLAG_AUTOREMOVE_CONSUMER) ?
		      0 : -ENODEV;
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
	return ret;
}

static int wmt_probe(struct platform_device *pdev)
{
	int ret;

	ret = supplier(&pdev->dev, "mediatek,mt6877-consys");
	if (!ret)
		ret = supplier(&pdev->dev, "mediatek,mt6877-connfem");
	if (ret)
		return ret;
	mutex_lock(&owner);
	bound = true;
	closing = false;
	mutex_unlock(&owner);
	return 0;
}

static void wmt_shutdown(struct platform_device *pdev)
{
	mutex_lock(&admin);
	mutex_lock(&owner);
	closing = true;
	mutex_unlock(&owner);
	if (manual_stop())
		dev_err(&pdev->dev, "WLAN power-off incomplete\n");
	mutex_unlock(&admin);
	cancel_work_sync(&resume_work);
	cancel_work_sync(&regulatory_work);
#ifdef CONFIG_MTK_BL8000_WLAN
	cancel_work_sync(&emi_stop_work);
#endif
}

static int wmt_remove(struct platform_device *pdev)
{
	wmt_shutdown(pdev);
	mutex_lock(&admin);
#ifdef CONFIG_MTK_BL8000_WLAN
	if (loaded && state == WMT_OFF)
		mtk_wcn_wlan_gen4_exit();
#endif
	mutex_lock(&owner);
	loaded = false;
	bound = false;
	mutex_unlock(&owner);
	mutex_unlock(&admin);
	return 0;
}

static struct platform_driver wmt_driver = {
	.driver = { .name = "bl8000-wmt", .suppress_bind_attrs = true },
	.probe = wmt_probe,
	.remove = wmt_remove,
	.shutdown = wmt_shutdown,
};

static int __init wmt_init(void)
{
	struct kobject *root;
	struct platform_device *pdev;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;
	ret = platform_driver_register(&wmt_driver);
	if (ret)
		return ret;
	pdev = platform_device_register_simple("bl8000-wmt", PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(pdev)) {
		ret = PTR_ERR(pdev);
		goto driver;
	}
	ret = register_pm_notifier(&wmt_notifier);
	if (ret)
		goto device;
	root = kobject_create_and_add("bl8000_wifi", kernel_kobj);
	if (!root) {
		ret = -ENOMEM;
		goto notifier;
	}
	ret = sysfs_create_group(root, &wmt_group);
	if (!ret)
		return 0;
	kobject_put(root);
notifier:
	unregister_pm_notifier(&wmt_notifier);
device:
	platform_device_unregister(pdev);
driver:
	platform_driver_unregister(&wmt_driver);
	return ret;
}
late_initcall_sync(wmt_init);

MODULE_DESCRIPTION("BL8000 native WMT Wi-Fi owner");
MODULE_LICENSE("GPL v2");
