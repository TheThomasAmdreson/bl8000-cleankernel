// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000 MT6360/MT6359P/SC8541 power policy. Static data and the
 * explicit permissions for each operation are local to this board.
 *
 * Lock order: power_lock -> bc->lock -> PMU register I/O. BC1.2 IRQs
 * publish generation changes without taking power_lock. The slow ADC
 * and battery operations borrow the device under power_lifetime; they
 * never hold the locks needed for an urgent stop. Revalidate the lease
 * and independent cable epochs before using any result.
 */
#include <linux/capability.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm_wakeup.h>
#include <linux/power/bl8000-power.h>
#include <linux/rwsem.h>
#include <linux/sysfs.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>
#ifdef CONFIG_BL8000_GAUGE_SOC
#include <linux/power/bl8000-gauge.h>
#endif

#include "mt6360_pmu.h"
#include "mt6360-bc12-internal.h"
#include "bl8000-power-internal.h"
#include "bl8000-charge-policy.h"
#include "bl8000-charge-board.h"
#include "bl8000-charge-pmu.h"
#include "bl8000-charge-pump.h"
#include "bl8000-charge-pps.h"

#define BP_PREPARE_NS		(30ULL * NSEC_PER_SEC)
#define BP_DCP_NS		(30ULL * NSEC_PER_SEC)
#define BP_ACTIVE_NS		(60ULL * NSEC_PER_SEC)
#define BP_OTG_TIMEOUT_NS	(2ULL * NSEC_PER_SEC)
#define BP_PD_TIMEOUT_NS	(3500ULL * NSEC_PER_MSEC)
#define BP_REQUEST_NS		(1800ULL * NSEC_PER_MSEC)
#define BP_FRESH_NS		(2ULL * NSEC_PER_SEC)
#define BP_CONTROL_MS		200
#define BP_SAMPLE_MS		700
#define BP_LAB			IS_ENABLED(CONFIG_BL8000_POWER_LAB)

enum bp_owner {
	BP_NONE, BP_ASSESS, BP_OTG, BP_PD, BP_CHARGE,
};

struct bp_session {
	enum bp_owner owner;
	u32 id, generation;
	u64 begin_ns, end_ns, deadline, contact_ns;
	bool prepared, active, stopped, valid;
	bool probe_attempted, probe_returned;
	const char *stage;
	struct bp_reading last;
	enum bp_jeita zone;
	int error, cleanup, pmu_error, pd_entry_aicr;
	struct bp_path path;
	struct bp_pump pump;
#ifdef CONFIG_BL8000_POWER_LAB
	struct bp_pps pd;
#endif
};

static DEFINE_MUTEX(power_lock);
static DECLARE_RWSEM(power_lifetime);
static struct mt6360_bc12 *power_bc;
static struct bp_session session = {
	.stage = "idle",
	.zone = BP_TEMP_UNKNOWN,
	.pd_entry_aicr = -1,
	.pmu_error = -ENODATA,
	.last = {
		.soc = -1, .soc_error = -ENODATA, .input_error = -ENODATA,
		.battery_error = -ENODATA, .divider_error = -ENODATA,
	},
};
static bool board_ok, pe_board_ok, suspended, removing, blocked;
static bool sampling;
static u32 cookie;
static bool sysfs_ready;
static DECLARE_COMPLETION(sample_done);

#ifdef CONFIG_BL8000_POWER_LAB
#define BP_GATE_ACTIVE	BIT(0)
#define BP_GATE_READY	BIT(1)
#define BP_GATE_STUCK	BIT(2)
static unsigned int source_gate;
static u64 source_valid_until;
static void bp_guard_fn(struct work_struct *work);
static void bp_monitor_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(bp_guard, bp_guard_fn);
static DECLARE_DELAYED_WORK(bp_monitor, bp_monitor_fn);

bool bl8000_vbus_active(void)
{
	/* Pairs with publication before enabling or retiring OPA. */
	return smp_load_acquire(&source_gate) & BP_GATE_ACTIVE;
}

bool bl8000_vbus_ready(void)
{
	/* Acquire the deadline before exposing an approved source. */
	return (smp_load_acquire(&source_gate) & BP_GATE_READY) &&
	       ktime_get_boot_ns() < READ_ONCE(source_valid_until);
}

static bool bp_wdt_allowed(void)
{
	lockdep_assert_held(&power_lock);
	/* Pair with publishing the boost shutdown result in bp_lease_stop. */
	return !(smp_load_acquire(&source_gate) & BP_GATE_STUCK) &&
	       !session.path.off_unknown;
}

/* Called by the threaded WDT IRQ without bc->lock. Serialize the actual
 * servicing read with shutdown. A check followed by an unlocked I2C
 * transaction could service the watchdog after a failed shutdown.
 */
int bl8000_power_service_wdt(struct mt6360_bc12 *bc)
{
	int ret = 0;

	mutex_lock(&power_lock);
	if (bp_wdt_allowed())
		ret = mt6360_pmu_reg_read(bc->pmu, BP_OP);
	mutex_unlock(&power_lock);
	return ret;
}
#endif

void bl8000_power_cable_changed(struct mt6360_bc12 *bc)
{
	lockdep_assert_held(&bc->lock);
	if (!++bc->generation)
		bc->generation++;
#ifdef CONFIG_BL8000_POWER_LAB
	if (bc == READ_ONCE(power_bc) && !READ_ONCE(removing) &&
	    READ_ONCE(session.owner) != BP_NONE)
		mod_delayed_work(system_highpri_wq, &bp_guard, 0);
#endif
}

static int bp_available(void)
{
	if (!power_bc || removing || !board_ok)
		return -ENODEV;
	if (suspended || sampling || session.owner != BP_NONE)
		return -EBUSY;
	return blocked ? -EIO : 0;
}

static void bp_reset(enum bp_owner owner, u32 id)
{
	struct mt6360_bc12 *bc = power_bc;

	lockdep_assert_held(&power_lock);
	lockdep_assert_held(&bc->lock);
	cookie++;
	memset(&session, 0, sizeof(session));
	session.owner = owner;
	session.id = id;
	session.generation = bc->generation;
	session.begin_ns = ktime_get_boot_ns();
	session.contact_ns = session.begin_ns;
	session.deadline = session.begin_ns + BP_PREPARE_NS;
	session.stage = "prepare";
	session.pd_entry_aicr = -1;
	session.zone = BP_TEMP_UNKNOWN;
	session.last.soc = -1;
	session.last.soc_error = -ENODATA;
	session.last.input_error = -ENODATA;
	session.last.battery_error = -ENODATA;
	session.last.divider_error = -ENODATA;
	session.pmu_error = -ENODATA;
	bc->claimed = owner == BP_OTG || owner == BP_PD;
	pm_stay_awake(bc->dev);
}

static void bp_error(const char *where, int error)
{
	if (!session.error) {
		session.error = error;
		session.stage = where;
	}
}

static void bp_block(int err)
{
	blocked = true;
	if (!session.cleanup)
		session.cleanup = err;
}

static void bp_finish(const char *stage)
{
	struct mt6360_bc12 *bc = power_bc;

	lockdep_assert_held(&power_lock);
	cookie++;
	if (!session.error && !session.cleanup)
		session.stage = stage;
	session.active = false;
	session.prepared = false;
	session.end_ns = ktime_get_boot_ns();
	session.owner = BP_NONE;
	mutex_lock(&bc->lock);
	bc->claimed = false;
	mutex_unlock(&bc->lock);
	pm_relax(bc->dev);
}

static bool bp_dcp_locked(struct mt6360_bc12 *bc)
{
	return !bc->removing && !bc->reset_failed && bc->attach &&
	       bc->online && bc->type == MT6360_STANDARD_CHARGER &&
	       READ_ONCE(bc->detected) == 1 && !bc->claimed;
}

static bool bp_cable_idle_locked(struct mt6360_bc12 *bc)
{
	return !bc->removing && !bc->reset_failed && !bc->attach &&
	       !bc->online && !bc->usbchgen && !bc->claimed &&
	       bc->type == MT6360_CHARGER_UNKNOWN;
}

/* Exclusivity is acquired while the BC1.2 owner is locked. Supplied
 * generation is compulsory for a DCP action, even if VBUS never fell.
 */
static int bp_reserve(enum bp_owner owner, u32 id)
{
	struct mt6360_bc12 *bc = power_bc;
	int ret = bp_available();

	if (ret)
		return ret;
	if (owner != BP_ASSESS && (!BP_LAB || !id))
		return -EINVAL;
	mutex_lock(&bc->lock);
	if (bc->removing) {
		ret = -ENODEV;
	} else if (owner == BP_CHARGE) {
		if (bc->generation != id)
			ret = -ESTALE;
		else if (!bp_dcp_locked(bc))
			ret = -ENOLINK;
	} else if (owner != BP_ASSESS && !bp_cable_idle_locked(bc)) {
		ret = -EBUSY;
	} else if (owner == BP_PD && bc->detected != 1) {
		/* A TCPC VBUS indication can precede the PMU CHRDET IRQ.
		 * Reserve nothing until that first generation is visible.
		 */
		ret = bc->detected ? -EIO : -EINPROGRESS;
	}
	if (!ret)
		bp_reset(owner, id);
	mutex_unlock(&bc->lock);
	return ret;
}

/* Some hardware has no trusted, fresh SOC even with a working ADC.
 * A raw voltage, a stale RTC value or a missing daemon cannot substitute.
 */
static int bp_soc(struct bp_reading *r)
{
#ifdef CONFIG_BL8000_GAUGE_SOC
	int ret = bl8000_gauge_soc(&r->soc, &r->soc_ns);
	u64 now = ktime_get_boot_ns();

	if (ret || !r->soc_ns || r->soc_ns > now ||
	    now - r->soc_ns > BP_FRESH_NS || r->soc < 0 || r->soc > 100) {
		r->soc = -1;
		r->soc_ns = 0;
		return ret ?: -ESTALE;
	}
	return 0;
#else
	return -ENODATA;
#endif
}

/* power_lock is held before and after this function, not over the waits.
 * A stop increments cookie before doing anything that may take time.
 * No stale operation can turn a path on after a stop.
 */
static int bp_capture(bool pump_adc)
{
	struct mt6360_bc12 *bc = power_bc;
	struct mt6360_pmu *pmu = bc->pmu;
	struct bp_reading r = { .soc = -1 };
	u32 ticket = cookie, before, epoch;
	u64 start = ktime_get_boot_ns(), now;
	int cleanup = 0, ret = 0;

	lockdep_assert_held(&power_lock);
	if (sampling || !down_read_trylock(&power_lifetime))
		return -EBUSY;
	reinit_completion(&sample_done);
	sampling = true;
	epoch = (u32)bl8000_input_epoch(pmu);
	mutex_lock(&bc->lock);
	before = bc->generation;
	mutex_unlock(&bc->lock);
	mutex_unlock(&power_lock);

	r.input_error = bl8000_input_snapshot(pmu, &r.in);
	r.battery_error = bl8000_battery_snapshot(&r.bat);
	r.soc_error = bp_soc(&r);
	r.divider_error = bp_div_snapshot(&r);
#ifdef CONFIG_BL8000_POWER_LAB
	if (pump_adc && !r.input_error && !r.battery_error &&
	    !r.divider_error && !r.soc_error &&
	    !bp_missing_protections(&r) && ticket == READ_ONCE(cookie))
		r.divider_error = bp_div_acquire_adc(&r, &cleanup);
#endif
	mutex_lock(&power_lock);
	sampling = false;
	if (cleanup)
		bp_block(cleanup);
	if (power_bc != bc || removing || cookie != ticket ||
	    suspended || session.owner == BP_NONE || session.stopped) {
		ret = -ECANCELED;
		goto out;
	}

	session.pmu_error = bp_read_pmu(pmu, &r);
	now = ktime_get_boot_ns();
	r.at_ns = now;
	mutex_lock(&bc->lock);
	if (bc->generation != before || bc->removing ||
	    (u32)bl8000_input_epoch(pmu) != epoch ||
	    (!r.input_error && r.in.epoch != epoch))
		ret = -ESTALE;
	mutex_unlock(&bc->lock);
	if (!ret && (now - start > BP_REQUEST_NS ||
		     now >= session.deadline))
		ret = -ETIMEDOUT;
	if (!r.battery_error && (!r.bat.time_ns || now < r.bat.time_ns ||
				 now - r.bat.time_ns > BP_FRESH_NS))
		r.battery_error = -ESTALE;
	if (!r.battery_error)
		session.zone = bp_jeita_next(session.zone, r.bat.decic);
	ret = ret ?: session.pmu_error ?: r.input_error ?:
	      r.battery_error ?: r.divider_error;
	session.valid = !ret;
	session.last = r;
out:
	complete_all(&sample_done);
	up_read(&power_lifetime);
	return ret;
}

static int bp_assess(void)
{
	struct bp_reading *r = &session.last;
	int ret;

	mutex_lock(&power_lock);
	ret = bp_reserve(BP_ASSESS, 0);
	if (ret)
		goto out;
	ret = bp_capture(false);
	if (!power_bc || removing || session.owner != BP_ASSESS)
		goto out;
	if (!ret)
		ret = bp_thermal(r, session.zone);
	if (ret)
		bp_error("assessment", ret);
	bp_finish("assessed");
out:
	mutex_unlock(&power_lock);
	return ret;
}

#ifdef CONFIG_BL8000_POWER_LAB
static bool bp_owner(enum bp_owner owner, u32 id)
{
	return power_bc && !removing && id && session.owner == owner &&
	       session.id == id;
}

static int bp_live(enum bp_owner owner, u32 id)
{
	if (!bp_owner(owner, id))
		return -ESTALE;
	if (session.stopped || blocked || suspended)
		return -ESHUTDOWN;
	return ktime_get_boot_ns() < session.deadline ? 0 : -ETIMEDOUT;
}

static void bp_schedule(void)
{
	if (session.active || session.prepared)
		mod_delayed_work(system_highpri_wq, &bp_guard,
				 msecs_to_jiffies(BP_CONTROL_MS));
}

static int bp_lease_stop(const char *where, int reason)
{
	struct bp_path *path = &session.path;
	struct mt6360_pmu *pmu = power_bc->pmu;
	int ret = 0, tmp;

	if (reason)
		bp_error(where, reason);
	else if (!session.error)
		session.stage = where;
	if (!session.stopped)
		cookie++;
	session.stopped = true;
	session.active = false;
	session.prepared = false;
	switch (session.owner) {
	case BP_OTG:
		/* Withdraw readiness before touching the PMU. */
		smp_store_release(&source_gate, path->source_maybe ?
				  BP_GATE_ACTIVE : 0U);
		ret = bp_boost_off(pmu, path);
		/* Publish confirmed removal or a stuck-hardware warning. */
		smp_store_release(&source_gate, path->source_maybe ?
				  BP_GATE_ACTIVE | BP_GATE_STUCK : 0U);
		break;
	case BP_PD:
		ret = bp_div_switch(&session.pump, false);
		if (ret)
			ret = bp_div_switch(&session.pump, false);
		tmp = bp_switch_off(pmu, path);
		ret = ret ?: tmp;
		/* Do not reconnect the switcher to an elevated supply. */
		break;
	case BP_CHARGE:
		ret = bp_switch_release(pmu, path);
		if (ret)
			bp_switch_off(pmu, path);
		break;
	default:
		break;
	}
	if (ret)
		bp_block(ret);
	if (session.owner == BP_CHARGE && !path->off_unknown)
		bp_finish("complete");
	return ret;
}

int bl8000_power_idle(void)
{
	struct mt6360_bc12 *bc;
	int ret;

	mutex_lock(&power_lock);
	ret = bp_available();
	if (!ret) {
		bc = power_bc;
		mutex_lock(&bc->lock);
		if (!bp_cable_idle_locked(bc) || READ_ONCE(bc->detected))
			ret = -EBUSY;
		else
			ret = bp_no_input(bc->pmu);
		mutex_unlock(&bc->lock);
	}
	mutex_unlock(&power_lock);
	return ret;
}

static int bp_unpowered(const struct bp_reading *r)
{
	int ret = bp_thermal(r, session.zone);

	if (!ret && (r->in.online || r->in.vbus_uv > BP_SAFE0_UV ||
		     (r->div_ctrl & BP_DIV_CHARGE) ||
		     (r->div_stat & BP_DIV_SWITCHING)))
		ret = -EBUSY;
	return ret;
}

int bl8000_vbus_prepare(u32 id)
{
	int ret;

	mutex_lock(&power_lock);
	ret = bp_reserve(BP_OTG, id);
	if (ret)
		goto out;
	ret = bp_boost_preflight(power_bc->pmu);
	if (!ret)
		ret = bp_capture(false);
	if (!bp_owner(BP_OTG, id)) {
		ret = -ECANCELED;
		goto out;
	}
	if (!ret)
		ret = bp_unpowered(&session.last);
	if (!ret && (session.stopped || blocked))
		ret = -ECANCELED;
	if (ret) {
		bp_error("otg-prepare", ret);
		bp_finish("refused");
		goto out;
	}
	session.prepared = true;
	session.stage = "otg-wait-rd";
	session.deadline = ktime_get_boot_ns() + BP_PREPARE_NS;
	bp_schedule();
	/* Refresh thermal and battery gates during the cable swap. The
	 * first preflight alone can be almost 30 seconds old at attach.
	 */
	mod_delayed_work(system_wq, &bp_monitor,
			 msecs_to_jiffies(BP_SAMPLE_MS));
out:
	mutex_unlock(&power_lock);
	return ret;
}

int bl8000_vbus_enable(u32 id)
{
	struct mt6360_bc12 *bc;
	u64 now;
	int ret;

	mutex_lock(&power_lock);
	ret = bp_live(BP_OTG, id);
	if (ret)
		goto out;
	if (!session.prepared || session.active || session.path.boost_attempt) {
		ret = -EBUSY;
		goto out;
	}
	bc = power_bc;
	now = ktime_get_boot_ns();
	mutex_lock(&bc->lock);
	if (!session.valid || now - session.last.at_ns >= BP_FRESH_NS ||
	    now - session.last.bat.time_ns >= BP_FRESH_NS ||
	    bc->generation != session.generation || !bc->claimed ||
	    bc->removing || bc->attach || bc->online || bc->usbchgen ||
	    READ_ONCE(bc->detected) ||
	    (u32)bl8000_input_epoch(bc->pmu) != session.last.in.epoch) {
		ret = -ESTALE;
	} else {
		/* Invalidate any ongoing no-load sample without waiting on
		 * the TCPC alert path. The TCPC must still verify actual VBUS
		 * and obtain a new ADC check before starting a host.
		 */
		cookie++;
		/* Publish possible sourcing before the first PMU write. */
		smp_store_release(&source_gate, (unsigned int)BP_GATE_ACTIVE);
		ret = bp_boost_on(bc->pmu, &session.path);
	}
	mutex_unlock(&bc->lock);
	if (ret) {
		bp_lease_stop("otg-enable", ret);
		goto out;
	}
	session.active = true;
	session.stage = "otg-confirm";
	session.contact_ns = ktime_get_boot_ns();
	session.deadline = session.contact_ns + BP_ACTIVE_NS;
	bp_schedule();
out:
	mutex_unlock(&power_lock);
	return ret;
}

static int bp_live_source(const struct bp_reading *r)
{
	int ret = bp_thermal(r, session.zone);

	if (ret)
		return ret;
	if (!bp_input_5v(r->in.vbus_uv) ||
	    (r->div_ctrl & BP_DIV_CHARGE) ||
	    (r->div_stat & BP_DIV_SWITCHING))
		return -ERANGE;
	return 0;
}

int bl8000_vbus_check(u32 id)
{
	u64 now;
	int ret;

	mutex_lock(&power_lock);
	ret = bp_live(BP_OTG, id);
	if (ret)
		goto out;
	if (!session.active) {
		ret = -ENOLINK;
		goto out;
	}
	now = ktime_get_boot_ns();
	if (now - session.contact_ns > BP_OTG_TIMEOUT_NS) {
		ret = -ETIMEDOUT;
		goto abort;
	}
	if (!bl8000_vbus_ready()) {
		if (sampling) {
			u32 ticket = cookie;
			unsigned long done;

			/* An old standby measurement may be releasing the ADC.
			 * This call is in the slow worker, not the IRQ thread.
			 */
			mutex_unlock(&power_lock);
			done = wait_for_completion_timeout(&sample_done,
						msecs_to_jiffies(500));
			mutex_lock(&power_lock);
			if (ticket != cookie || !bp_owner(BP_OTG, id) ||
			    !session.active) {
				ret = -ECANCELED;
				goto out;
			}
			if (!done || sampling) {
				ret = -ETIMEDOUT;
				goto abort;
			}
		}
		ret = bp_capture(false);
		if (!bp_owner(BP_OTG, id) || session.stopped) {
			ret = -ECANCELED;
			goto out;
		}
		if (!ret)
			ret = bp_live_source(&session.last);
		if (ret)
			goto abort;
		mod_delayed_work(system_wq, &bp_monitor,
				 msecs_to_jiffies(BP_SAMPLE_MS));
	}
	ret = bp_boost_check(power_bc->pmu);
	if (ret)
		goto abort;
	now = ktime_get_boot_ns();
	if (now - session.contact_ns >= BP_OTG_TIMEOUT_NS ||
	    now >= session.deadline) {
		ret = -ETIMEDOUT;
		goto abort;
	}
	session.contact_ns = now;
	session.stage = "otg-on";
	WRITE_ONCE(source_valid_until, min_t(u64, session.deadline,
					    now + BP_OTG_TIMEOUT_NS));
	/* Commit the verified source and the check deadline together. */
	smp_store_release(&source_gate,
			  (unsigned int)(BP_GATE_ACTIVE | BP_GATE_READY));
	goto out;
abort:
	bp_lease_stop("otg-check", ret);
out:
	mutex_unlock(&power_lock);
	return ret;
}

int bl8000_vbus_disable(void)
{
	int ret = 0;

	mutex_lock(&power_lock);
	if (power_bc && session.owner == BP_OTG)
		ret = bp_lease_stop("otg-stop", 0);
	else if (bl8000_vbus_active())
		ret = -EIO;
	mutex_unlock(&power_lock);
	return ret;
}

int bl8000_vbus_release(u32 id)
{
	int ret = 0;

	mutex_lock(&power_lock);
	if (!bp_owner(BP_OTG, id))
		ret = session.owner == BP_NONE && !bl8000_vbus_active() ?
			0 : -ESTALE;
	else if (session.active || session.path.source_maybe ||
		 (session.path.boost_attempt && !session.path.boost_off))
		ret = -EBUSY;
	else if (session.path.boost_attempt) {
		/* Preserve a positive CHRDET separately from I2C failures. */
		ret = bp_chrdet(power_bc->pmu);
		if (!ret)
			bp_finish("otg-done");
	} else {
		bp_finish("otg-done");
	}
	mutex_unlock(&power_lock);
	return ret;
}

/* Recheck ownership after every wait and before programming either path. */
static int bp_check_input(struct mt6360_bc12 *bc)
{
	int ret;

	mutex_lock(&bc->lock);
	if (bc->removing || bc->generation != session.generation ||
	    (u32)bl8000_input_epoch(bc->pmu) != session.last.in.epoch ||
	    (session.owner == BP_CHARGE && !bp_dcp_locked(bc)) ||
	    (session.owner == BP_PD && (!bc->claimed || bc->attach ||
					bc->online || bc->usbchgen)))
		ret = -ESTALE;
	else
		ret = bp_match(bc->pmu, BP_CHRDET, BIT(4), BIT(4));
	mutex_unlock(&bc->lock);
	return ret;
}

static int bp_switch_start(u32 ma)
{
	struct mt6360_bc12 *bc = power_bc;
	struct bp_reading *r = &session.last;
	int ret;

	ret = bp_switch_check(r, session.zone);
	if (!ret)
		ret = bp_check_input(bc);
	if (ret)
		return ret;

	/* No stale result can cross a BC1.2 reclassification. */
	mutex_lock(&bc->lock);
	if (bc->generation != session.generation ||
	    (u32)bl8000_input_epoch(bc->pmu) != r->in.epoch)
		ret = -ESTALE;
	else
		ret = bp_switch_cap(bc->pmu, &session.path, r, ma);
	mutex_unlock(&bc->lock);
	return ret;
}

static int bp_start_dcp(u32 generation)
{
	int ret;

	mutex_lock(&power_lock);
	ret = bp_reserve(BP_CHARGE, generation);
	if (ret)
		goto out;
	ret = bp_capture(false);
	if (!bp_owner(BP_CHARGE, generation)) {
		ret = -ECANCELED;
		goto out;
	}
	if (!ret)
		ret = bp_switch_start(BP_SW_MAX_MA);
	if (ret) {
		bp_lease_stop("charge-start", ret);
		goto out;
	}
	session.active = true;
	session.stage = "charge-on";
	session.contact_ns = ktime_get_boot_ns();
	session.deadline = session.contact_ns + BP_DCP_NS;
	bp_schedule();
	mod_delayed_work(system_wq, &bp_monitor,
			 msecs_to_jiffies(BP_SAMPLE_MS));
out:
	mutex_unlock(&power_lock);
	return ret;
}

static int bp_stop_dcp(void)
{
	int ret = 0;

	mutex_lock(&power_lock);
	if (session.owner == BP_CHARGE)
		ret = bp_lease_stop("charge-stop", 0);
	else if (session.owner != BP_NONE)
		ret = -EBUSY;
	mutex_unlock(&power_lock);
	return ret;
}

/* PD may need to listen before BC1.2 classification. Reservation makes
 * that decision exclusive. Do not alter any current control until the
 * first explicit fixed 5 V contract, or send a request from this driver.
 */
int bl8000_sink_prepare(u32 id)
{
	struct mt6360_pmu *pmu;
	u8 aicr;
	int ret;

	mutex_lock(&power_lock);
	ret = bp_reserve(BP_PD, id);
	if (ret)
		goto out;
	pmu = power_bc->pmu;
	ret = bp_match(pmu, BP_DEV_ID, 0xff, 0x53);
	if (!ret)
		ret = bp_match(pmu, BP_OP, BP_OPA | BP_HZ, 0);
	if (!ret)
		ret = bp_match(pmu, BP_BC12, BIT(7), 0);
	if (!ret)
		ret = bp_match(pmu, BP_CHRDET, BIT(4), BIT(4));
	if (!ret)
		ret = bp_reg(pmu, BP_AICR, &aicr);
	if (!ret) {
		/* Preserve even a refused limit without reprogramming it. */
		session.pd_entry_aicr = 100 + (aicr >> 2) * 50;
		if (session.pd_entry_aicr > BP_SW_MAX_MA)
			ret = -ERANGE;
	}
	if (ret) {
		bp_error("pd-prepare", ret);
		bp_finish("refused");
		goto out;
	}
	session.prepared = true;
	session.stage = "pd-wait-5v";
	session.last.in.epoch = (u32)bl8000_input_epoch(pmu);
	bp_schedule();
out:
	mutex_unlock(&power_lock);
	return ret;
}

int bl8000_sink_status(u32 id, u32 mv, u32 ma, u8 flags)
{
	int ret;

	mutex_lock(&power_lock);
	ret = bp_live(BP_PD, id);
	if (!ret && (!session.pd.preparing || !session.active))
		ret = -EPERM;
	if (!ret) {
		ret = bp_report_adapter(&session.pd, mv, ma, flags,
					ktime_get_boot_ns());
		if (ret)
			bp_lease_stop("pps-status", ret);
	}
	mutex_unlock(&power_lock);
	return ret;
}

/* Handle a missing or uncertain SOC as an admission failure. A refused
 * offer leaves the previous fixed contract under TCPC control unless it
 * had already begun transitioning to the isolated divider path.
 */
int bl8000_sink_offer(u32 id, u32 min_mv, u32 max_mv, u32 max_ma,
		      u32 *mv, u32 *ma)
{
	struct bp_pps *p = &session.pd;
	struct bp_reading *r = &session.last;
	struct mt6360_pmu *pmu;
	u64 now;
	int ret;

	if (!mv || !ma)
		return -EINVAL;
	*mv = 0;
	*ma = 0;
	mutex_lock(&power_lock);
	ret = bp_live(BP_PD, id);
	if (ret)
		goto out;
	if (!session.active || p->preparing || !pe_board_ok || sampling ||
	    !session.probe_attempted || !session.probe_returned) {
		ret = !pe_board_ok ? -ENODEV :
		      !session.probe_returned ? -EPERM : -EBUSY;
		goto out;
	}
	ret = bp_capture(true);
	if (!bp_owner(BP_PD, id) || session.stopped) {
		ret = -ECANCELED;
		goto out;
	}
	if (!ret)
		ret = bp_check_input(power_bc);
	if (!ret)
		ret = bp_switch_held(&session.path, r, session.zone);
	if (!ret)
		ret = bp_pe_temperature(r, session.zone, ktime_get_boot_ns(),
					true);
	if (!ret)
		ret = bp_plan_offer(p, r, min_mv, max_mv, max_ma);
	if (ret) {
		bp_lease_stop("pps-preflight", ret);
		goto out;
	}

	pmu = power_bc->pmu;
	ret = bp_switch_hz(pmu, &session.path, true);
	if (!ret)
		ret = bp_div_protect(&session.pump, r, p->cap_mv, p->cap_ma);
	if (!ret)
		ret = bp_check_input(power_bc);
	now = ktime_get_boot_ns();
	if (!ret && (now >= session.deadline ||
		     now - session.contact_ns > BP_PD_TIMEOUT_NS))
		ret = -ETIMEDOUT;
	if (ret) {
		bp_lease_stop("pps-protect", ret);
		goto out;
	}
	p->preparing = true;
	p->pending = true;
	p->request_ns = now;
	session.stage = "pps-request";
	session.contact_ns = now;
	*mv = p->target_mv;
	*ma = p->target_ma;
out:
	mutex_unlock(&power_lock);
	return ret;
}

static int bp_pps_contract(struct bp_pps *p, u32 mv, u32 ma)
{
	struct bp_reading *r = &session.last;
	bool loaded = p->accepted;
	u32 id = session.id;
	u64 now = ktime_get_boot_ns();
	int ret;

	if (!p->preparing || !p->authorized || !session.active ||
	    (p->pending && now - p->request_ns > BP_REQUEST_NS) ||
	    mv != p->target_mv || ma != p->target_ma || !p->status_ok)
		return -EPROTO;
	p->authorized = false;

	ret = bp_capture(true);
	if (!bp_owner(BP_PD, id) || session.stopped)
		return -ECANCELED;
	now = ktime_get_boot_ns();
	if (!ret)
		ret = bp_check_input(power_bc);
	if (!ret)
		ret = bp_pe_temperature(r, session.zone, now, !loaded);
	if (!ret)
		ret = bp_pe_measurement(&session.pump, p, r, mv, ma,
					loaded, now);
	if (!ret)
		ret = bp_match(power_bc->pmu, BP_OP, BP_OPA | BP_HZ, BP_HZ);
	if (!ret && (now >= session.deadline ||
		     now - session.contact_ns > BP_PD_TIMEOUT_NS))
		ret = -ETIMEDOUT;
	if (ret)
		return ret;
	if (loaded) {
		ret = bp_div_check(&session.pump, true);
	} else {
		ret = bp_div_switch(&session.pump, true);
		p->enabled_ns = ktime_get_boot_ns();
	}
	if (ret)
		return ret;
	p->accepted = true;
	p->pending = false;
	p->requested_mv = mv;
	p->requested_ma = ma;
	session.stage = "pps-on";
	return 0;
}

int bl8000_sink_contract(u32 id, u32 mv, u32 ma, bool pps)
{
	struct bp_pps *p = &session.pd;
	int ret;

	mutex_lock(&power_lock);
	ret = bp_live(BP_PD, id);
	if (ret)
		goto out;
	if (!session.prepared || sampling) {
		ret = -EBUSY;
		goto out;
	}
	if (pps) {
		ret = bp_pps_contract(p, mv, ma);
	} else if (p->preparing || mv != 5000 || ma != BP_SW_MAX_MA) {
		ret = -EPROTO;
	} else {
		ret = bp_capture(false);
		if (!bp_owner(BP_PD, id) || session.stopped) {
			ret = -ECANCELED;
			goto out;
		}
		if (!ret && session.active) {
			if (!session.probe_attempted || session.probe_returned)
				ret = -EPROTO;
			if (!ret)
				ret = bp_check_input(power_bc);
			if (!ret)
				ret = bp_match(power_bc->pmu, BP_OP,
					       BP_OPA | BP_HZ, 0);
			if (!ret)
				ret = bp_switch_held(&session.path,
						     &session.last,
						     session.zone);
		} else if (!ret) {
			ret = bp_switch_start(ma);
		}
		if (!ret) {
			if (!session.active)
				session.deadline = ktime_get_boot_ns() +
						   BP_ACTIVE_NS;
			p->requested_mv = mv;
			p->requested_ma = ma;
			if (session.probe_attempted)
				session.probe_returned = true;
			session.active = true;
			session.stage = "pd-5v";
		}
	}
	if (!bp_owner(BP_PD, id) || session.stopped) {
		ret = -ECANCELED;
		goto out;
	}
	if (ret) {
		bp_lease_stop(pps ? "pps-contract" : "pd-contract", ret);
		goto out;
	}
	session.contact_ns = ktime_get_boot_ns();
	bp_schedule();
out:
	mutex_unlock(&power_lock);
	return ret;
}

int bl8000_sink_tick(u32 id, u32 *mv, u32 *ma)
{
	struct bp_pps *p = &session.pd;
	struct bp_reading *r = &session.last;
	u64 now;
	int ret;

	if (!mv || !ma)
		return -EINVAL;
	*mv = 0;
	*ma = 0;
	mutex_lock(&power_lock);
	ret = bp_live(BP_PD, id);
	if (ret)
		goto out;
	if (!session.active || p->pending || p->authorized || sampling ||
	    (session.probe_attempted && !session.probe_returned)) {
		ret = -EBUSY;
		goto out;
	}
	ret = bp_capture(p->accepted);
	if (!bp_owner(BP_PD, id) || session.stopped) {
		ret = -ECANCELED;
		goto out;
	}
	now = ktime_get_boot_ns();
	if (!ret && now - session.contact_ns > BP_PD_TIMEOUT_NS)
		ret = -ETIMEDOUT;
	if (!ret)
		ret = bp_check_input(power_bc);
	if (ret)
		goto abort;
	if (!p->accepted) {
		ret = bp_switch_held(&session.path, r, session.zone);
		if (ret)
			goto abort;
		*mv = 5000;
		*ma = BP_SW_MAX_MA;
	} else {
		ret = bp_pe_temperature(r, session.zone, now, false);
		if (!ret)
			ret = bp_pe_measurement(&session.pump, p, r,
						p->requested_mv,
						p->requested_ma,
						true, now);
		if (!ret)
			ret = bp_div_check(&session.pump, true);
		if (!ret && now - p->enabled_ns >= 400 * NSEC_PER_MSEC)
			ret = bp_pe_next(p, &session.pump, r);
		if (ret)
			goto abort;
		p->pending = p->target_mv != p->requested_mv ||
			     p->target_ma != p->requested_ma;
		p->request_ns = now;
		*mv = p->target_mv;
		*ma = p->target_ma;
	}
	session.contact_ns = now;
	goto out;
abort:
	bp_lease_stop("pd-tick", ret);
out:
	mutex_unlock(&power_lock);
	return ret;
}

/*
 * +afa28..afa94 checks a PPS supply at 5 V before measuring it. Unlike
 * stock, only allow one request for 5 V / 1 A, with the local switch
 * charger capped at 500 mA. This check cannot authorize the divider or
 * any higher-voltage transition. The port must return to fixed 5 V.
 */
bool bl8000_sink_pps_probe_ready(u32 id)
{
	struct bp_reading *r = &session.last;
	struct bp_reading fresh = {};
	struct bp_pps *p = &session.pd;
	struct mt6360_pmu *pmu;
	bool ok = false;
	u64 now;
	int ret;

	if (!mutex_trylock(&power_lock))
		return false;
	now = ktime_get_boot_ns();
	if (bp_live(BP_PD, id) || !board_ok || !pe_board_ok ||
	    !session.active || session.probe_attempted || !session.valid ||
	    p->preparing || p->accepted || p->pending || sampling ||
	    p->requested_mv != 5000 || p->requested_ma != BP_SW_MAX_MA ||
	    session.path.hz_attempt || session.pump.may_run ||
	    now < r->at_ns || now - r->at_ns > BP_FRESH_NS ||
	    now < r->bat.time_ns || now - r->bat.time_ns > BP_FRESH_NS ||
	    bp_switch_check(r, session.zone))
		goto out;
	pmu = power_bc->pmu;
	fresh.in = r->in;
	fresh.bat = r->bat;
	ret = bp_match(pmu, BP_OP, BP_HZ | BP_OPA, 0);
	if (!ret)
		ret = bp_read_pmu(pmu, &fresh);
	if (!ret)
		ret = bp_div_snapshot(&fresh);
	if (!ret)
		ret = bp_check_input(power_bc);
	if (ret || bp_switch_held(&session.path, &fresh, session.zone) ||
	    ktime_get_boot_ns() - r->at_ns > BP_FRESH_NS)
		goto out;
	session.probe_attempted = true;
	session.contact_ns = ktime_get_boot_ns();
	ok = true;
out:
	mutex_unlock(&power_lock);
	return ok;
}

/* Final authorization immediately before each high-voltage request, including
 * a refresh of an unchanged operating point. Do not wait behind an ADC,
 * a power-off operation or a fault. No current or retained SOC estimate
 * can stand in for a fresh sample from the validated gauge.
 */
bool bl8000_sink_pps_ready(u32 id, u32 mv, u32 ma)
{
	struct bp_pps *p = &session.pd;
	struct bp_reading *r = &session.last;
	struct bp_reading fresh = {};
	struct mt6360_bc12 *bc;
	bool ok = false;
	u64 now;
	int ret;

	/* A concurrent gauge invalidation must not survive in our cache.
	 * Take its lock outside the emergency-off critical section.
	 */
	if (bp_soc(&fresh) || fresh.soc <= 0 || fresh.soc >= 80)
		return false;
	if (!mutex_trylock(&power_lock))
		return false;
	now = ktime_get_boot_ns();
	bc = power_bc;
	if (bp_live(BP_PD, id) || !board_ok || !pe_board_ok ||
	    !session.active || !session.valid || !session.probe_returned ||
	    !session.path.hz_attempt ||
	    sampling || !p->preparing || !session.pump.armed || p->authorized ||
	    (!p->pending && !p->accepted) ||
	    session.pump.may_run != p->accepted ||
	    mv != p->target_mv || ma != p->target_ma ||
	    mv < BP_TA_MIN_MV || mv > p->cap_mv ||
	    ma < BP_TA_MIN_MA || ma > p->cap_ma ||
	    mv % BP_TA_STEP_MV || ma % BP_TA_STEP_MA ||
	    (int)mv >= session.pump.ov_bus_mv ||
	    now < p->request_ns || now - p->request_ns > BP_REQUEST_NS ||
	    now < r->at_ns || now - r->at_ns > BP_FRESH_NS ||
	    now < r->bat.time_ns || now - r->bat.time_ns > BP_FRESH_NS ||
	    bp_pe_temperature(r, session.zone, now, !p->accepted))
		goto out;
	if (!mutex_trylock(&bc->lock))
		goto out;
	ok = bc->claimed && !bc->removing && !bc->reset_failed &&
	     !bc->attach && !bc->online && !bc->usbchgen &&
	     READ_ONCE(bc->detected) == 1 &&
	     bc->generation == session.generation &&
	     (u32)bl8000_input_epoch(bc->pmu) == r->in.epoch;
	mutex_unlock(&bc->lock);
	if (!ok)
		goto out;
	/* Require all *live* isolation, safety and standby indications.
	 * A changed bit, pending fault or incomplete read invalidates the
	 * whole transition. No retry or partial authorization is possible.
	 */
	ret = bp_faults(bc->pmu);
	if (!ret)
		ret = bp_match(bc->pmu, BP_CHRDET, BIT(4), BIT(4));
	if (!ret)
		ret = bp_match(bc->pmu, BP_OP, BP_HZ | BP_OPA, BP_HZ);
	if (!ret)
		ret = bp_match(bc->pmu, BP_CHG_REG, BP_EN | BIT(4), BIT(4));
	if (!ret)
		ret = bp_match(bc->pmu, BP_TIMER, BIT(1), BIT(1));
	if (!ret)
		ret = bp_match(bc->pmu, BP_WDT, BP_WDT_EN, BP_WDT_EN);
	if (!ret)
		ret = bp_div_check(&session.pump, p->accepted);
	now = ktime_get_boot_ns();
	ok = !ret && now < session.deadline &&
	     now - p->request_ns <= BP_REQUEST_NS &&
	     now - fresh.soc_ns <= BP_FRESH_NS &&
	     now - r->bat.time_ns <= BP_FRESH_NS &&
	     now - r->at_ns <= BP_FRESH_NS &&
	     (u32)bl8000_input_epoch(bc->pmu) == r->in.epoch;
	if (ok)
		p->authorized = true;
	else
		bp_lease_stop("pps-gate", ret ?: -ESTALE);
out:
	mutex_unlock(&power_lock);
	return ok;
}

int bl8000_sink_stop(void)
{
	int ret = 0;

	mutex_lock(&power_lock);
	if (power_bc && session.owner == BP_PD)
		ret = bp_lease_stop("pd-stop", 0);
	mutex_unlock(&power_lock);
	return ret;
}

/* Caller has already requested the fixed 5 V PDO, or observed a detach.
 * Do not reconnect the switch path while a high supply can be present.
 */
int bl8000_sink_release(u32 id)
{
	struct bl8000_input_reading in = {};
	struct mt6360_pmu *pmu;
	u32 ticket;
	int ret = 0;

	mutex_lock(&power_lock);
	if (!bp_owner(BP_PD, id)) {
		ret = session.owner == BP_NONE ? 0 : -ESTALE;
		goto out;
	}
	if (session.active || session.pump.may_run || sampling) {
		ret = -EBUSY;
		goto out;
	}
	pmu = power_bc->pmu;
	if (session.path.hz_attempt) {
		if (!down_read_trylock(&power_lifetime)) {
			ret = -EBUSY;
			goto out;
		}
		ticket = cookie;
		sampling = true;
		mutex_unlock(&power_lock);
		ret = bl8000_input_snapshot(pmu, &in);
		mutex_lock(&power_lock);
		sampling = false;
		up_read(&power_lifetime);
		if (!bp_owner(BP_PD, id) || ticket != cookie) {
			ret = -ECANCELED;
			goto out;
		}
		if (!ret && in.epoch != (u32)bl8000_input_epoch(pmu))
			ret = -ESTALE;
		if (!ret && !(in.online ? bp_input_5v(in.vbus_uv) :
			      in.vbus_uv <= BP_SAFE0_UV))
			ret = -ERANGE;
		if (ret) {
			bp_error("pd-return", ret);
			goto out;
		}
	}
	ret = bp_switch_release(pmu, &session.path);
	if (ret) {
		bp_block(ret);
		goto out;
	}
	bp_finish("pd-done");
out:
	mutex_unlock(&power_lock);
	return ret;
}

/* This independent high-priority work is not queued behind ADC waits,
 * connection notifications or the TCPC state machine.
 */
static void bp_guard_fn(struct work_struct *work)
{
	struct mt6360_pmu *pmu;
	u64 now;
	int ret = 0;

	mutex_lock(&power_lock);
	if (!power_bc || removing || session.stopped ||
	    (!session.prepared && !session.active))
		goto out;
	pmu = power_bc->pmu;
	now = ktime_get_boot_ns();
	if (now >= session.deadline) {
		bp_lease_stop("deadline", session.owner == BP_CHARGE ? 0 :
			      -ETIMEDOUT);
		goto out;
	}
	if (session.owner == BP_OTG) {
		if (!session.active)
			ret = bp_no_input(pmu);
		else if (now - session.contact_ns >= BP_OTG_TIMEOUT_NS)
			ret = -ETIMEDOUT;
		else
			ret = bp_boost_check(pmu);
	} else if (session.owner == BP_PD || session.owner == BP_CHARGE) {
		ret = bp_check_input(power_bc);
		if (!ret)
			ret = bp_faults(pmu);
		if (!ret && session.owner == BP_PD && session.active &&
		    now - session.contact_ns >= BP_PD_TIMEOUT_NS)
			ret = -ETIMEDOUT;
		if (!ret && session.pump.may_run &&
		    now - session.pd.enabled_ns >= 400 * NSEC_PER_MSEC)
			ret = bp_div_check(&session.pump, true);
	}
	if (ret)
		bp_lease_stop("supervision", ret);
	else
		bp_schedule();
out:
	mutex_unlock(&power_lock);
}

static void bp_monitor_fn(struct work_struct *work)
{
	struct bp_reading *r = &session.last;
	enum bp_owner owner;
	bool standby;
	u32 id;
	int ret;

	mutex_lock(&power_lock);
	owner = session.owner;
	id = session.id;
	standby = owner == BP_OTG && session.prepared && !session.active;
	if (!power_bc || removing || (!standby && !session.active) ||
	    session.stopped ||
	    (owner != BP_OTG && owner != BP_CHARGE) ||
	    (owner == BP_OTG && !standby && !bl8000_vbus_ready()))
		goto out;
	ret = bp_capture(false);
	if (!bp_owner(owner, id) || session.stopped ||
	    (standby && session.active) || (!standby && !session.active))
		goto out;
	if (!ret && owner == BP_OTG)
		ret = standby ? bp_unpowered(r) : bp_live_source(r);
	if (!ret && owner == BP_CHARGE) {
		ret = bp_check_input(power_bc);
		if (!ret)
			ret = bp_switch_held(&session.path, r, session.zone);
	}
	if (ret)
		bp_lease_stop("measurement", ret);
	else
		mod_delayed_work(system_wq, &bp_monitor,
				 msecs_to_jiffies(BP_SAMPLE_MS));
out:
	mutex_unlock(&power_lock);
}
#endif

static ssize_t state_show(struct kobject *kobj, struct kobj_attribute *attr,
			  char *buf)
{
	static const char * const owners[] = {
		"none", "assess", "otg", "pd", "charge",
	};
	static const char * const temperatures[] = {
		"cold", "frost", "cool", "normal", "warm", "hot", "unknown",
	};
	struct bp_reading *r = &session.last;
	struct mt6360_bc12 *bc;
	u32 gen = 0, mv = 0, ma = 0;
	int type = -1, detected = -1, attach = -1, online = -1;
	unsigned int elapsed = 0, age = 0;
	bool ready = false, source = false, pps = false, wdt_inhibit = false;
	u64 now;
	ssize_t n;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	mutex_lock(&power_lock);
	bc = power_bc;
	if (bc && !removing) {
		mutex_lock(&bc->lock);
		gen = bc->generation;
		type = bc->type;
		detected = READ_ONCE(bc->detected);
		attach = bc->attach;
		online = bc->online;
		mutex_unlock(&bc->lock);
	}
	now = ktime_get_boot_ns();
	if (session.begin_ns)
		elapsed = div_u64((session.end_ns ?: now) - session.begin_ns,
				  NSEC_PER_MSEC);
	if (r->at_ns)
		age = min_t(u64, U32_MAX, div_u64(now - r->at_ns,
						  NSEC_PER_MSEC));
#ifdef CONFIG_BL8000_POWER_LAB
	ready = bl8000_vbus_ready();
	source = bl8000_vbus_active();
	pps = session.pd.accepted && session.active;
	wdt_inhibit = !bp_wdt_allowed();
	mv = session.pd.requested_mv;
	ma = session.pd.requested_ma;
#endif
	n = scnprintf(buf, PAGE_SIZE,
		      "lab=%u owner=%s stage=%s session=%u generation=%u ",
		      BP_LAB, owners[session.owner], session.stage,
		      session.id, gen);
	n += scnprintf(buf + n, PAGE_SIZE - n,
		       "source=%d detected=%d attach=%d online=%d active=%u ",
		       type, detected, attach, online, session.active);
	n += scnprintf(buf + n, PAGE_SIZE - n,
		       "blocked=%u error=%d cleanup=%d elapsed_ms=%u ",
		       blocked, session.error, session.cleanup, elapsed);
	n += scnprintf(buf + n, PAGE_SIZE - n,
		       "board=%u pe_board=%u busy=%u valid=%u age_ms=%u sample_gen=%u ",
		       board_ok, pe_board_ok, sampling, session.valid, age,
		       session.generation);
	n += scnprintf(buf + n, PAGE_SIZE - n,
		       "input_error=%d battery_error=%d divider_error=%d soc_error=%d pmu_error=%d ",
		       r->input_error, r->battery_error, r->divider_error,
		       r->soc_error, session.pmu_error);
	n += scnprintf(buf + n, PAGE_SIZE - n,
		       "vbus_uv=%d ibus_ua=%d die_c=%d battery_uv=%d battery_ua=%d temp_decic=%d soc=%d ",
		       r->in.vbus_uv, r->in.ibus_ua, r->in.die_c, r->bat.uv,
		       r->bat.ua, r->bat.decic, r->soc);
	n += scnprintf(buf + n, PAGE_SIZE - n,
		       "jeita=%s jeita_uv=%d budget_ma=%d dmivr_uv=%d ichg_ma=%d aicr_ma=%d cv_uv=%d ",
		       temperatures[session.zone], bp_jeita_limit(session.zone),
		       bp_input_budget_ma(type),
		       r->battery_error ? -1 : bp_mivr_uv(r->bat.uv),
		       session.pmu_error ? -1 : bp_ichg_ma(r),
		       session.pmu_error ? -1 : bp_aicr_ma(r),
		       session.pmu_error ? -1 : bp_cv_uv(r));
	n += scnprintf(buf + n, PAGE_SIZE - n,
		       "sc_dis=%x sc_ctrl=%02x sc_status=%02x sc_temp=%02x sc_timer=%02x sc_irq=%08x,%02x ",
		       r->divider_error ? U32_MAX : bp_missing_protections(r),
		       r->div_ctrl, r->div_stat, r->div_temp, r->div_timer,
		       session.pump.irq, session.pump.irq5);
	n += scnprintf(buf + n, PAGE_SIZE - n,
		       "ctrl2=%02x sdi=%02x wdt=%02x vboost_sel=%u boost_oc=%x probe5=%u fixed_again=%u ",
		       r->sw, r->sdi, r->watchdog, r->vboost >> 2, r->oc & 0xf,
		       session.probe_attempted, session.probe_returned);
	n += scnprintf(buf + n, PAGE_SIZE - n,
		       "entry_aicr_ma=%d aicr=%02x timer=%02x status=%02x stat1=%02x stat2=%02x stat4=%02x mivr=%02x ",
		       session.pd_entry_aicr, r->aicr, r->timer, r->status,
		       r->stat1, r->stat2, r->stat4, r->mivr);
	n += scnprintf(buf + n, PAGE_SIZE - n,
		       "off_unknown=%u wdt_inhibit=%u ready=%u sourcing=%u pps=%u request_mv=%u request_ma=%u\n",
		       session.path.off_unknown, wdt_inhibit, ready, source,
		       pps, mv, ma);
	mutex_unlock(&power_lock);
	return n;
}

static ssize_t command_store(struct kobject *kobj, struct kobj_attribute *attr,
			     const char *buf, size_t count)
{
#ifdef CONFIG_BL8000_POWER_LAB
	u32 gen;
#endif
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!count || count > 17 || memchr(buf, 0, count))
		return -EINVAL;
	if (sysfs_streq(buf, "assess"))
		ret = bp_assess();
#ifdef CONFIG_BL8000_POWER_LAB
	else if (sysfs_streq(buf, "stop"))
		ret = bp_stop_dcp();
	else if (count > 6 && !memcmp(buf, "start ", 6)) {
		if (buf[6] < '1' || buf[6] > '9' ||
		    kstrtou32(buf + 6, 10, &gen))
			return -EINVAL;
		ret = bp_start_dcp(gen);
	}
#endif
	else
		return -EINVAL;
	return ret ? ret : (ssize_t)count;
}

static struct kobj_attribute state_attr = __ATTR(state, 0400, state_show, NULL);
static struct kobj_attribute cmd_attr =
	__ATTR(command, 0200, NULL, command_store);
static struct attribute *power_attrs[] = {
	&state_attr.attr, &cmd_attr.attr, NULL,
};
static const struct attribute_group power_group = {
	.name = "bl8000_power",
	.attrs = power_attrs,
};

void bl8000_power_register(struct mt6360_bc12 *bc)
{
	int ret;

	mutex_lock(&power_lock);
	if (power_bc || removing) {
		mutex_unlock(&power_lock);
		return;
	}
	board_ok = bp_profile(bc);
	pe_board_ok = board_ok && bp_pe_profile();
	mutex_lock(&bc->lock);
	if (!bc->generation)
		bc->generation = 1;
	WRITE_ONCE(power_bc, bc);
	mutex_unlock(&bc->lock);
	if (!session.begin_ns) {
		session.last.soc = -1;
		session.last.input_error = -ENODATA;
		session.last.battery_error = -ENODATA;
		session.last.divider_error = -ENODATA;
		session.last.soc_error = -ENODATA;
		session.pmu_error = -ENODATA;
	}
	suspended = false;
	ret = sysfs_create_group(kernel_kobj, &power_group);
	sysfs_ready = !ret;
	if (ret) {
		board_ok = false;
		dev_warn(bc->dev, "power sessions unavailable (%d)\n", ret);
	}
	mutex_unlock(&power_lock);
}

void bl8000_power_unregister(struct mt6360_bc12 *bc)
{
	mutex_lock(&power_lock);
	if (!bc || bc != power_bc || removing) {
		mutex_unlock(&power_lock);
		return;
	}
	mutex_lock(&bc->lock);
	WRITE_ONCE(removing, true);
	mutex_unlock(&bc->lock);
#ifdef CONFIG_BL8000_POWER_LAB
	if (session.owner != BP_NONE && session.owner != BP_ASSESS)
		bp_lease_stop("shutdown", -ESHUTDOWN);
#endif
	if (session.owner != BP_NONE)
		bp_finish("shutdown");
	mutex_unlock(&power_lock);
#ifdef CONFIG_BL8000_POWER_LAB
	cancel_delayed_work_sync(&bp_guard);
	cancel_delayed_work_sync(&bp_monitor);
#endif
	if (sysfs_ready)
		sysfs_remove_group(kernel_kobj, &power_group);
	down_write(&power_lifetime);
	mutex_lock(&power_lock);
	WRITE_ONCE(power_bc, NULL);
	WRITE_ONCE(removing, false);
	board_ok = false;
	pe_board_ok = false;
	sysfs_ready = false;
	mutex_unlock(&power_lock);
	up_write(&power_lifetime);
}

/*
 * The platform check is advisory. The charger's DPM callback takes the
 * same locks again and closes both admission paths in one transaction.
 * A previous assessment is not a fresh temperature or cable reading.
 */
static int bp_sleep_check(struct mt6360_bc12 *bc, bool entering)
{
	int ret = 0;

	if (!mutex_trylock(&power_lock))
		return -EBUSY;
	/* Sleep does not require the optional lab controls or a fresh ADC. */
	if (!bc || bc != power_bc || removing) {
		ret = -ENODEV;
		goto out;
	}
	if (suspended || sampling || session.owner != BP_NONE) {
		ret = -EBUSY;
		goto out;
	}
	if (entering && !IS_ENABLED(CONFIG_BL8000_SYSTEM_SLEEP)) {
		suspended = true;
		goto out;
	}
	if (blocked || session.path.off_unknown || session.path.source_maybe ||
	    session.pump.may_run || session.cleanup) {
		ret = -EIO;
		goto out;
	}
	if (!mutex_trylock(&bc->lock)) {
		ret = -EBUSY;
		goto out;
	}
	if (bc->reset_failed || bc->detected < 0)
		ret = -EIO;
	else if (bc->sleeping || !bp_cable_idle_locked(bc) || bc->detected)
		ret = -EBUSY;
	else if (bc->last_treg_ns &&
		 ktime_get_boot_ns() - bc->last_treg_ns < BP_FRESH_NS)
		ret = -EBUSY;
	else if (session.valid && session.generation == bc->generation &&
		 ktime_get_boot_ns() - session.last.at_ns < BP_FRESH_NS &&
		 (session.last.in.die_c >= 65 || (session.last.stat1 & BIT(4))))
		ret = -EBUSY;
	else if (entering) {
		bc->sleeping = true;
		suspended = true;
	}
	mutex_unlock(&bc->lock);
out:
	mutex_unlock(&power_lock);
	return ret;
}

int bl8000_power_suspend_ready(struct mt6360_bc12 *bc)
{
	return bp_sleep_check(bc, false);
}

int bl8000_power_suspend_event(struct mt6360_bc12 *bc)
{
	return bp_sleep_check(bc, true);
}

void bl8000_power_resume_event(struct mt6360_bc12 *bc)
{
	mutex_lock(&power_lock);
	if (bc && bc == power_bc) {
		mutex_lock(&bc->lock);
		bc->sleeping = false;
		suspended = false;
		mutex_unlock(&bc->lock);
	}
	mutex_unlock(&power_lock);
}

MODULE_DESCRIPTION("BL8000 supervised USB power sessions");
MODULE_LICENSE("GPL v2");
