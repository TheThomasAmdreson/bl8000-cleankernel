// SPDX-License-Identifier: GPL-2.0
/*
 * Blackview BL8000 explicit GPU owner. The board controls the lifetime
 * of the rails and of the JM registration, not arbitrary clocks or MMIO.
 */
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>

#include "bl-gpu.h"

#define GUARD_MS	100
#define IDLE_NS		(30ULL * NSEC_PER_SEC)
#define RETRY_MS	1000

enum bl_phase {
	BL_OFF,
	BL_STARTING,
	BL_READY,
	BL_DRAINING,
	BL_BLOCKED,
};

static DEFINE_MUTEX(owner_lock);
static DEFINE_SPINLOCK(gate_lock);
static DEFINE_SPINLOCK(load_lock);
static struct bl_gpu_hw domain;
static struct bl_gpu_policy policy;
static struct bl8000_gpu_load last_load;
static struct kobject *gpu_kobj;
static enum bl_phase phase;
static struct bl_gpu_hw *online;
static bool attached;
static bool sleeping;
static bool shutting_down;
static bool dynamic;
static bool accepting;
static bool tripped;
static int wa_error;
static bool thermal_revoked;
static unsigned int clients;
static unsigned int cap_idx = BL_GPU_FLOOR_IDX;
static u64 deadline;
static int last_error;
static int cleanup_error;
static const char *reason = "idle";

static void bl_check(struct work_struct *work);
static DECLARE_DELAYED_WORK(guard, bl_check);

static void bl_schedule(unsigned int ms)
{
	if (!READ_ONCE(shutting_down))
		mod_delayed_work(system_highpri_wq, &guard, msecs_to_jiffies(ms));
}

static void bl_revoke(void)
{
	unsigned long flags;

	spin_lock_irqsave(&gate_lock, flags);
	accepting = false;
	spin_unlock_irqrestore(&gate_lock, flags);
}

/* Never take owner_lock from an IRQ, a regulator notifier or misc_open.
 * misc_deregister() can run from the owner with the client count at zero.
 */
static void bl_trip(int wa)
{
	unsigned long flags;

	spin_lock_irqsave(&gate_lock, flags);
	if (wa && !wa_error)
		WRITE_ONCE(wa_error, wa);
	tripped = true;
	accepting = false;
	spin_unlock_irqrestore(&gate_lock, flags);
	bl_schedule(0);
}

void bl_gpu_fault(void)
{
	bl_trip(0);
}

void bl_gpu_rail_fault(void)
{
	WRITE_ONCE(domain.rail_fault, true);
	bl_gpu_fault();
}

void bl_gpu_wa_fault(int error)
{
	bl_trip(error);
}

void bl8000_gpu_limits_changed(void)
{
	struct bl8000_gpu_limits limits;
	unsigned long flags;

	if (READ_ONCE(phase) == BL_OFF)
		return;
	if (bl8000_gpu_get_limits(&limits) || limits.inhibit) {
		spin_lock_irqsave(&gate_lock, flags);
		thermal_revoked = true;
		accepting = false;
		spin_unlock_irqrestore(&gate_lock, flags);
	}
	bl_schedule(0);
}

struct bl_gpu_hw *bl_gpu_online_hw(void)
{
	return smp_load_acquire(&online);
}

u32 bl_gpu_max_khz(void)
{
	if (!bl_gpu_online_hw() || !policy.opp)
		return 0;
	return policy.opp[policy.top].khz;
}

/* Re-read the power snapshot after the potentially slow PMIC ramp. */
int bl_gpu_check_raise(unsigned int idx)
{
	unsigned int cap;
	int ret;

	lockdep_assert_held(&owner_lock);
	if (READ_ONCE(thermal_revoked))
		return -ESHUTDOWN;
	if (READ_ONCE(shutting_down) || READ_ONCE(tripped) ||
	    READ_ONCE(domain.fault))
		return -EIO;
	ret = bl_gpu_limit(&policy, true, &cap);
	if (ret)
		return ret;
	return idx < cap ? -EAGAIN : 0;
}

/* Only for putting the original VSEL back, with every MFG domain off.
 * No higher clock is requested. A stale or inhibited thermal snapshot
 * or a real rail trip must not lead to an unmonitored voltage change.
 */
int bl_gpu_restore_permit(void)
{
	unsigned int cap;

	lockdep_assert_held(&owner_lock);
	if (READ_ONCE(shutting_down) || READ_ONCE(domain.rail_fault))
		return -ESHUTDOWN;
	return bl_gpu_limit(&policy, false, &cap);
}

bool bl_gpu_permitted(void)
{
	return smp_load_acquire(&accepting) && !READ_ONCE(domain.fault) &&
	       !READ_ONCE(shutting_down) &&
	       ktime_get_boot_ns() < READ_ONCE(policy.valid_until);
}

int bl_gpu_user_get(void)
{
	unsigned long flags;
	int ret = 0;

	if (!uid_eq(current_euid(), GLOBAL_ROOT_UID) || !capable(CAP_SYS_ADMIN))
		return -EPERM;
	spin_lock_irqsave(&gate_lock, flags);
	if (!bl_gpu_permitted() || tripped)
		ret = -ESHUTDOWN;
	else if (!clients && ktime_get_boot_ns() >= deadline)
		ret = -ETIMEDOUT;
	else if (clients == UINT_MAX)
		ret = -EOVERFLOW;
	else
		clients++;
	spin_unlock_irqrestore(&gate_lock, flags);
	return ret;
}

void bl_gpu_user_put(void)
{
	unsigned long flags;
	bool last = false;

	spin_lock_irqsave(&gate_lock, flags);
	if (clients && !--clients) {
		deadline = ktime_get_boot_ns() + IDLE_NS;
		last = true;
	}
	spin_unlock_irqrestore(&gate_lock, flags);
	if (last)
		bl_schedule(0);
}

static unsigned int bl_count(void)
{
	unsigned long flags;
	unsigned int n;

	spin_lock_irqsave(&gate_lock, flags);
	n = clients;
	spin_unlock_irqrestore(&gate_lock, flags);
	return n;
}

static bool bl_expired(void)
{
	unsigned long flags;
	bool expired;

	spin_lock_irqsave(&gate_lock, flags);
	expired = !clients && ktime_get_boot_ns() >= deadline;
	if (expired)
		accepting = false;
	spin_unlock_irqrestore(&gate_lock, flags);
	return expired;
}

static void bl_publish(bool enabled)
{
	struct bl8000_gpu_load load = { };
	unsigned long flags;

	if (policy.opp) {
		load.minimum_mw = bl_gpu_dynamic_mw(policy.opp + BL_GPU_FLOOR_IDX);
		load.maximum_mw = bl_gpu_dynamic_mw(policy.opp + policy.top);
		if (enabled) {
			load.enabled = true;
			load.current_khz = policy.opp[domain.idx].khz;
			load.dynamic_mw = bl_gpu_dynamic_mw(policy.opp + domain.idx);
		}
	}
	spin_lock_irqsave(&load_lock, flags);
	last_load = load;
	spin_unlock_irqrestore(&load_lock, flags);
}

int bl8000_gpu_load(struct bl8000_gpu_load *out)
{
	unsigned long flags;

	if (!out)
		return -EINVAL;
	spin_lock_irqsave(&load_lock, flags);
	*out = last_load;
	spin_unlock_irqrestore(&load_lock, flags);
	return out->maximum_mw ? 0 : -ENODEV;
}

static const char *bl_limit_error(int error)
{
	switch (error) {
	case -EAGAIN:
	case -ESTALE:
		return "thermal_stale";
	case -ENODATA:
		return "budget_unknown";
	case -ERANGE:
		return "sensor_range";
	case -ENOSPC:
		return "below_minimum";
	case -ESHUTDOWN:
		return "inhibited";
	default:
		return "cooling";
	}
}

/* Called after closing admission under gate_lock. Existing files and
 * their VMAs keep the bound context alive until the last release.
 */
static int bl_drain(void)
{
	int ret;

	phase = BL_DRAINING;
	dynamic = false;
	cap_idx = BL_GPU_FLOOR_IDX;
	if (bl_count()) {
#ifdef CONFIG_BL8000_GPU_JM
		bl_gpu_jm_wake();
#endif
		ret = bl_gpu_change(&domain, policy.opp, BL_GPU_FLOOR_IDX);
		if (ret)
			cleanup_error = ret;
		else
			bl_publish(true);
		queue_delayed_work(system_highpri_wq, &guard,
				   msecs_to_jiffies(GUARD_MS));
		return -EINPROGRESS;
	}
#ifdef CONFIG_BL8000_GPU_JM
	if (attached) {
		/* Stop jobs and release interrupts before touching clocks. */
		bl_gpu_jm_detach();
		attached = false;
	}
#endif
	smp_store_release(&online, NULL);
	ret = bl_gpu_power_down(&domain);
	if (ret) {
		cleanup_error = ret;
		phase = BL_BLOCKED;
		queue_delayed_work(system_highpri_wq, &guard,
				   msecs_to_jiffies(RETRY_MS));
		return ret;
	}
	bl_publish(false);
	cleanup_error = 0;
	phase = BL_OFF;
	return 0;
}

static int bl_stop(const char *why, int error)
{
	int ret;

	bl_revoke();
	reason = why;
	last_error = error;
	ret = bl_drain();
	return error ? error : ret;
}

static int bl_start(void)
{
	unsigned long flags;
	unsigned int limit;
	int ret;

	if (phase != BL_OFF)
		return -EBUSY;
	if (sleeping || READ_ONCE(shutting_down))
		return -EBUSY;
	spin_lock_irqsave(&gate_lock, flags);
	tripped = false;
	WRITE_ONCE(wa_error, 0);
	thermal_revoked = false;
	spin_unlock_irqrestore(&gate_lock, flags);
	last_error = 0;
	cleanup_error = 0;
	dynamic = false;
	phase = BL_STARTING;
	reason = "silicon";
	domain.power_step = "none";
	domain.rail_entry = "unread";
	domain.rail_return = "none";
	domain.old_core_uv = 0;
	domain.old_sram_uv = 0;
	WRITE_ONCE(domain.rail_fault, false);
	ret = bl_gpu_policy_init(&policy);
	if (ret)
		return bl_stop(reason, ret);
	bl_publish(false);
	ret = bl_gpu_limit(&policy, false, &limit);
	if (ret)
		return bl_stop(bl_limit_error(ret), ret);
	reason = "power";
	ret = bl_gpu_power_up(&domain, &policy);
	if (ret)
		return bl_stop(reason, ret);
	bl_publish(true);
	ret = bl_gpu_limit(&policy, false, &limit);
	if (ret)
		return bl_stop(bl_limit_error(ret), ret);
	if (READ_ONCE(tripped))
		return bl_stop("rail_trip", -EIO);

	smp_store_release(&online, &domain);
#ifdef CONFIG_BL8000_GPU_JM
	reason = "jm_probe";
	ret = bl_gpu_jm_attach();
	if (ret)
		return bl_stop(reason, ret);
	attached = true;
#endif
	ret = bl_gpu_limit(&policy, false, &limit);
	if (ret)
		return bl_stop(bl_limit_error(ret), ret);
	ret = bl_gpu_health(&domain, policy.opp + BL_GPU_FLOOR_IDX);
	if (ret)
		return bl_stop("readback", ret);
	spin_lock_irqsave(&gate_lock, flags);
	if (thermal_revoked) {
		spin_unlock_irqrestore(&gate_lock, flags);
		return bl_stop("thermal_revoked", -ESHUTDOWN);
	}
	if (tripped || READ_ONCE(shutting_down)) {
		spin_unlock_irqrestore(&gate_lock, flags);
		return bl_stop("rail_trip", -EIO);
	}
	deadline = ktime_get_boot_ns() + IDLE_NS;
	phase = BL_READY;
	smp_store_release(&accepting, true);
	spin_unlock_irqrestore(&gate_lock, flags);
	reason = attached ? "minimum" : "power_only";
	bl_schedule(GUARD_MS);
	return 0;
}

static int bl_update(bool automatic)
{
	unsigned int cap, target;
	int ret, util = -1;

	if (READ_ONCE(thermal_revoked))
		return bl_stop("thermal_revoked", -ESHUTDOWN);
	ret = READ_ONCE(wa_error);
	if (ret)
		return bl_stop("jm_wa", ret);
	if (READ_ONCE(tripped) || READ_ONCE(domain.fault))
		return bl_stop("rail_or_clock_trip", -EIO);
	if (bl_expired())
		return bl_stop("idle_timeout", -ETIMEDOUT);
	ret = bl_gpu_limit(&policy, automatic, &cap);
	if (ret)
		return bl_stop(bl_limit_error(ret), ret);

#ifdef CONFIG_BL8000_GPU_JM
	if (automatic && attached && bl_count())
		util = bl_gpu_jm_load();
#endif
	target = bl_gpu_next(&policy, domain.idx, util, cap);
	ret = bl_gpu_change(&domain, policy.opp, target);
	if (ret)
		return bl_stop("transition", ret);
	cap_idx = cap;
	dynamic = automatic;
	reason = !attached ? "power_only" : !automatic ? "minimum" :
		 cap == BL_GPU_FLOOR_IDX ? "limited_to_floor" : "policy";
	bl_publish(true);
	return 0;
}

static void bl_check(struct work_struct *work)
{
	mutex_lock(&owner_lock);
	if (READ_ONCE(shutting_down))
		goto out;
	if (phase == BL_DRAINING || phase == BL_BLOCKED) {
		bl_drain();
	} else if (phase == BL_READY && !bl_update(dynamic)) {
		/* Do not postpone a pending urgent power/temperature event. */
		queue_delayed_work(system_highpri_wq, &guard,
				   msecs_to_jiffies(GUARD_MS));
	}
out:
	mutex_unlock(&owner_lock);
}

static ssize_t command_store(struct kobject *kobj, struct kobj_attribute *attr,
			     const char *buf, size_t count)
{
	int ret;

	if (!uid_eq(current_euid(), GLOBAL_ROOT_UID) || !capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!count || memchr(buf, '\0', count))
		return -EINVAL;
	if (READ_ONCE(shutting_down))
		return -ESHUTDOWN;
	mutex_lock(&owner_lock);
	if (sysfs_streq(buf, "start")) {
		ret = bl_start();
	} else if (sysfs_streq(buf, "stop")) {
		if (phase == BL_OFF)
			ret = 0;
		else if (phase == BL_DRAINING || phase == BL_BLOCKED)
			ret = bl_drain();
		else
			ret = bl_stop("manual", 0);
	} else if (sysfs_streq(buf, "min") || sysfs_streq(buf, "auto")) {
		if (phase != BL_READY)
			ret = -EHOSTDOWN;
		else if (!attached && sysfs_streq(buf, "auto"))
			ret = -EOPNOTSUPP;
		else
			ret = bl_update(sysfs_streq(buf, "auto"));
	} else {
		ret = -EINVAL;
	}
	mutex_unlock(&owner_lock);
	if (ret)
		return ret;
	return count;
}

static ssize_t state_show(struct kobject *kobj, struct kobj_attribute *attr,
			  char *buf)
{
	const char *state;
	unsigned int n, cap = 0;
	ssize_t len;

	mutex_lock(&owner_lock);
	n = bl_count();
	switch (phase) {
	case BL_READY:
		state = n ? "active" : "armed";
		cap = policy.opp[cap_idx].khz;
		break;
	case BL_DRAINING:
		state = "draining";
		break;
	case BL_BLOCKED:
		state = "blocked";
		break;
	case BL_STARTING:
		state = "starting";
		break;
	default:
		state = "off";
		break;
	}
	len = scnprintf(buf, PAGE_SIZE,
			"state=%s mode=%s clients=%u khz=%u ceiling_khz=%u "
			"dynamic_mw=%u reason=%s error=%d cleanup_error=%d "
			"opp_table=%u power_step=%s rail_entry=%s "
			"initial_core_uv=%u initial_sram_uv=%u rail_return=%s\n",
			state, dynamic ? "auto" : "min", n,
			last_load.current_khz, cap, last_load.dynamic_mw,
			reason, last_error, cleanup_error, policy.table_id,
			domain.power_step ?: "none", domain.rail_entry ?: "unread",
			domain.old_core_uv, domain.old_sram_uv, domain.rail_return ?: "none");
	mutex_unlock(&owner_lock);
	return len;
}

static const char *bl_limit_reason(enum bl_gpu_thermal_reason code)
{
	switch (code) {
	case BL_TH_NORMAL:	return "normal";
	case BL_TH_SENSOR:	return "incomplete";
	case BL_TH_RANGE:	return "range";
	case BL_TH_STALE:	return "stale";
	case BL_TH_UNBOUND:	return "unbound";
	case BL_TH_ADAPTIVE:	return "adaptive";
	case BL_TH_WARM_START:	return "warm_start";
	case BL_TH_STATIC:	return "static";
	case BL_TH_CPU_ERROR:	return "cpu_error";
	case BL_TH_CRITICAL:	return "critical";
	case BL_TH_SLEEP:	return "suspend";
	default:		return "unavailable";
	}
}

static ssize_t limits_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	static const char * const levels[] = { "normal", "low", "low2" };
	struct bl8000_gpu_limits l = { };
	const char *lbat = "unknown";
	u64 now;
	int ret, n;

	ret = bl8000_gpu_get_limits(&l);
	now = ktime_get_boot_ns();
	if (l.lbat_known && l.lbat_level < ARRAY_SIZE(levels))
		lbat = levels[l.lbat_level];
	n = scnprintf(buf, PAGE_SIZE,
		      "thermal_valid=%u reason=%s inhibit=%u error=%d ",
		      l.thermal_valid, bl_limit_reason(l.thermal_reason),
		      ret || l.inhibit, ret);
	if (!ret && now >= l.sample_ns) {
		n += scnprintf(buf + n, PAGE_SIZE - n,
			       "age_ms=%llu gpu_mc=%d hottest_mc=%d "
			       "thermal_mw=%u cpu_mw=%u ",
			       (unsigned long long)div_u64(now - l.sample_ns,
							    NSEC_PER_MSEC),
			       l.gpu_mc, l.hottest_mc, l.thermal_mw, l.cpu_mw);
	} else {
		n += scnprintf(buf + n, PAGE_SIZE - n,
			       "age_ms=na gpu_mc=na hottest_mc=na "
			       "thermal_mw=na cpu_mw=na ");
	}
	if (l.leakage_valid)
		n += scnprintf(buf + n, PAGE_SIZE - n,
			       "leakage_bound_mw=%u ", l.leakage_mw);
	else
		n += scnprintf(buf + n, PAGE_SIZE - n, "leakage_bound_mw=na ");
	n += scnprintf(buf + n, PAGE_SIZE - n,
		       "cpu_error=%d lbat_event=%s battery_valid=%u "
		       "battery_oc=%s pbm_valid=%u ",
		       l.cpu_error, lbat, l.battery_valid,
		       !l.battery_valid ? "unknown" :
		       l.battery_oc ? "active" : "normal", l.pbm_valid);
	if (l.pbm_valid)
		n += scnprintf(buf + n, PAGE_SIZE - n, "pbm_mw=%u\n", l.pbm_mw);
	else
		n += scnprintf(buf + n, PAGE_SIZE - n, "pbm_mw=na\n");
	return n;
}

/* The LK word was measured during boot. Presence is not freshness. */
static const char *bl_boot_rac(void)
{
	struct device_node *chosen;
	const u8 *p;
	const char *status = "absent";
	int len, value;

	chosen = of_find_node_by_path("/chosen");
	if (!chosen)
		return status;
	p = of_get_property(chosen, "atag,imix_r", &len);
	if (p) {
		status = "invalid";
		if (len == 4 && !p[2] && !p[3]) {
			value = p[0] | (p[1] << 8);
			if (value > 0 && value <= 10000)
				status = "boot_only";
		}
	}
	of_node_put(chosen);
	return status;
}

/*
 * Explicit inspection only. Nothing in the policy or the periodic guard
 * invokes this code. No sampled register or calibration is published.
 */
static ssize_t budget_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	struct bl_gpu_battery_state bat = { .cache_error = -ENODATA };
	struct bl8000_gpu_limits limits = { };
	const char *mask = "unknown", *profile = "unknown", *cache;
	int oc = -EOPNOTSUPP;
	bool hot, blocked;
	int ret;

	if (!uid_eq(current_euid(), GLOBAL_ROOT_UID) || !capable(CAP_SYS_ADMIN))
		return -EPERM;
	/* Serialize the PMIC snapshot with PM_PREPARE and power transitions.
	 * A diagnostic should fail immediately while the owner is busy.
	 */
	if (!mutex_trylock(&owner_lock))
		return -EBUSY;
	if (sleeping || READ_ONCE(shutting_down)) {
		mutex_unlock(&owner_lock);
		return -EBUSY;
	}
#ifdef CONFIG_MT6359P_BL8000_BATTERY
	oc = bl8000_gpu_battery_state(&bat);
#endif
	mutex_unlock(&owner_lock);
	if (!oc) {
		profile = bat.thresholds_match ? "match" : "different";
		if (bat.high_irq_enabled)
			mask = bat.low_irq_enabled ? "both" : "high_only";
		else
			mask = bat.low_irq_enabled ? "low_only" : "masked";
	}
	switch (bat.cache_error) {
	case 0:
		cache = "fresh";
		break;
	case -ESTALE:
		cache = "stale";
		break;
	case -ENODATA:
		cache = "unavailable";
		break;
	default:
		cache = "fault";
		break;
	}
	ret = bl8000_gpu_get_limits(&limits);
	hot = ret || limits.inhibit || limits.hottest_mc >= BL_GPU_TARGET_MC;
	blocked = hot || !limits.leakage_valid || !limits.battery_valid ||
		  !limits.pbm_valid;
	return scnprintf(buf, PAGE_SIZE,
			 "thermal=%s lvts_error=%d thermal_inhibit=%u "
			 "leakage_bound=%s battery_cache=%s battery_error=%d "
			 "lbat_event=%s oc_thresholds=%s fg_cur_enable=%s "
			 "oc_read_error=%d oc_event=%s "
			 "rac=%s ptim_series=unavailable dlpt=unavailable "
			 "pbm=%s above_floor=%s thermal_block=%u battery_block=%u "
			 "pbm_block=%u leakage_block=%u\n",
			 bl_limit_reason(limits.thermal_reason), ret,
			 !!ret || limits.inhibit,
			 limits.leakage_valid ? "present" : "unknown",
			 cache, bat.cache_error,
			 limits.lbat_known ? "seen" : "unknown", profile,
			 mask, oc, !limits.battery_valid ? "unknown" :
			 limits.battery_oc ? "active" : "normal", bl_boot_rac(),
			 limits.pbm_valid ? "present" : "unknown",
			 blocked ? "blocked" : "check_state", hot,
			 !limits.battery_valid, !limits.pbm_valid,
			 !limits.leakage_valid);
}

static struct kobj_attribute budget_attr = __ATTR(budget, 0400, budget_show, NULL);
static struct kobj_attribute limits_attr = __ATTR(limits, 0400, limits_show, NULL);
static struct kobj_attribute command_attr = __ATTR(command, 0200, NULL, command_store);
static struct kobj_attribute state_attr = __ATTR(state, 0400, state_show, NULL);

static struct attribute *gpu_attrs[] = {
	&command_attr.attr,
	&state_attr.attr,
	&limits_attr.attr,
	&budget_attr.attr,
	NULL,
};

static const struct attribute_group gpu_group = {
	.attrs = gpu_attrs,
};

static int bl_pm_event(struct notifier_block *nb, unsigned long event, void *arg)
{
	int ret = NOTIFY_OK;

	mutex_lock(&owner_lock);
	switch (event) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
		if (phase != BL_OFF)
			ret = NOTIFY_BAD;
		else
			sleeping = true;
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
		sleeping = false;
		break;
	}
	mutex_unlock(&owner_lock);
	return ret;
}

static struct notifier_block bl_pm_nb = {
	.notifier_call = bl_pm_event,
};

static int bl_probe(struct platform_device *pdev)
{
	struct device_node *node;
	int ret;

	node = of_find_node_by_path("/gpufreq");
	if (!node || node != pdev->dev.of_node) {
		of_node_put(node);
		return -ENODEV;
	}
	of_node_put(node);
	ret = bl_gpu_resources(&domain, &pdev->dev);
	if (ret)
		return ret;
	ret = register_pm_notifier(&bl_pm_nb);
	if (ret)
		return ret;

	gpu_kobj = kobject_create_and_add("bl8000_gpu", kernel_kobj);
	if (!gpu_kobj) {
		ret = -ENOMEM;
		goto undo_pm;
	}
	ret = sysfs_create_group(gpu_kobj, &gpu_group);
	if (!ret)
		return 0;
	kobject_put(gpu_kobj);
	gpu_kobj = NULL;
undo_pm:
	unregister_pm_notifier(&bl_pm_nb);
	return ret;
}

static void bl_shutdown(struct platform_device *pdev)
{
	/* device_shutdown holds the parent device lock. Do not unregister
	 * another platform driver here or wait for users during a critical
	 * poweroff. Normal stop is handled outside the driver-core shutdown.
	 */
	WRITE_ONCE(shutting_down, true);
	bl_revoke();
	cancel_delayed_work(&guard);
}

static const struct of_device_id board_match[] = {
	{ .compatible = "mediatek,gpufreq" },
	{ }
};

static struct platform_driver gpu_owner = {
	.probe = bl_probe,
	.shutdown = bl_shutdown,
	.driver = {
		.name = "bl8000-gpufreq",
		.of_match_table = board_match,
		.suppress_bind_attrs = true,
	},
};

builtin_platform_driver(gpu_owner);
MODULE_LICENSE("GPL v2");
