// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000 system sleep. Image +1bef258, +9ed21c, +9ecff8, +9ed144.
 * The DT selects suspend-to-idle. Ordinary idle must never power down
 * the machine. IRQs remain disabled throughout the cpuidle callback.
 */
#include <linux/cpu.h>
#include <linux/cpu_pm.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mfd/mt6359p-rtc.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/rcupdate.h>
#include <linux/soc/mediatek/bl8000-display.h>
#include <linux/soc/mediatek/mt6877-lpm.h>
#include <linux/soc/mediatek/mt6877-mcupm.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <linux/syscore_ops.h>
#include <linux/sysfs.h>
#include <linux/usb/bl8000-host.h>
#include <asm/cpuidle.h>

struct bl_sleep {
	const char *step;
	unsigned int sequence, wake_irq, enters, cycles, exits;
	int error, restore;
	u64 start, elapsed;
	cpumask_t online, inside, returned;
	bool display, hotplug, installed, armed;
	bool collapse, core, prepared, synced, cluster;
};

static bool cluster_blocked;
static DEFINE_RAW_SPINLOCK(board_lock);
static struct bl_sleep sleep_ctx = { .step = "boot" };

static void note_error(const char *stage, int err)
{
	lockdep_assert_held(&board_lock);
	if (!sleep_ctx.error) {
		sleep_ctx.error = err;
		sleep_ctx.step = stage;
	}
}

/* Clock notification and CPU_PM are already paired outside syscore.
 * On the system state only, the last participant suspends the remaining
 * shared components and the first one back resumes them exactly once.
 * Image +9ed058 and +9ed1a0. There is no busy wait for a missing CPU.
 */
static int join_sleep(unsigned int cpu)
{
	struct bl_sleep *s = &sleep_ctx;
	int ret = 0;

	lockdep_assert_held(&board_lock);
	if (!s->armed || s->error || !cpumask_test_cpu(cpu, &s->online) ||
	    cpumask_test_cpu(cpu, &s->inside))
		return -ECANCELED;
	cpumask_set_cpu(cpu, &s->inside);
	if (cpumask_equal(&s->inside, &s->online)) {
		if (s->collapse) {
			RCU_NONIDLE(ret = syscore_suspend());
			if (ret) {
				cpumask_clear_cpu(cpu, &s->inside);
				return ret;
			}
			s->core = true;
		}
		s->cycles++;
	}
	s->enters++;
	return 0;
}

static void leave_sleep(unsigned int cpu, int result)
{
	struct bl_sleep *s = &sleep_ctx;

	lockdep_assert_held(&board_lock);
	if (s->core) {
		RCU_NONIDLE(syscore_resume());
		s->core = false;
	}
	cpumask_clear_cpu(cpu, &s->inside);
	if (result)
		note_error("psci", result);
	else
		cpumask_set_cpu(cpu, &s->returned);
	s->exits++;
}

void mt6877_s2idle_enter(unsigned int cpu, u32 retention, u32 system, u32 cluster)
{
	struct bl_sleep *s = &sleep_ctx;
	u32 param;
	int ret, err;

	/* No console output, sleeping locks or device transfers here.
	 * CPU context, private timer and GIC CPU interface are per-CPU.
	 */
	if (!smp_load_acquire(&s->armed) || !mt6359p_wake_ready()) {
		ret = -ENODEV;
		goto abort;
	}
	/* All participants use the same decision. If latency limits
	 * changed, abort instead of mixing CPU and cluster states.
	 */
	if (s->cluster && !cluster) {
		ret = -EAGAIN;
		raw_spin_lock(&board_lock);
		note_error("cluster-guard", ret);
		raw_spin_unlock(&board_lock);
		goto abort;
	}
	ret = cpu_pm_enter();
	if (ret)
		goto abort;
	raw_spin_lock(&board_lock);
	ret = join_sleep(cpu);
	param = s->collapse ? system : (s->cluster ? cluster : retention);
	if (ret)
		note_error("syscore", ret);
	raw_spin_unlock(&board_lock);
	if (!ret) {
		/* Android Common takes the encoded DT parameter. The vendor
		 * PSCI wrapper instead uses state index minus one.
		 */
		ret = arm_cpuidle_suspend(param);
		raw_spin_lock(&board_lock);
		leave_sleep(cpu, ret);
		raw_spin_unlock(&board_lock);
	}
	err = cpu_pm_exit();
	if (!ret)
		ret = err;
	if (!ret)
		return;
abort:
	raw_spin_lock(&board_lock);
	note_error("cpu-pm", ret);
	raw_spin_unlock(&board_lock);
	RCU_NONIDLE(pm_system_wakeup());
}

static int board_begin(void)
{
	struct bl_sleep *s = &sleep_ctx;
	int ret;

	/* system_transition_mutex serializes the sleepable callbacks.
	 * .end also runs after .begin fails. Each acquired resource has a
	 * separate bit for the partial unwind.
	 */
	*s = (struct bl_sleep){
		.sequence = s->sequence + 1, .start = ktime_get_boot_ns(),
		.step = "usb",
	};
	ret = bl8000_usb_suspend_ready();
	if (ret)
		goto out;
	s->step = "mcupm";
	if (!mtk_mcupm_is_ready()) {
		ret = -EAGAIN;
		goto out;
	}
	cpu_hotplug_disable();
	s->hotplug = true;
	cpumask_copy(&s->online, cpu_online_mask);
	s->step = "idle";
	ret = mt6877_cpuidle_arm_sleep(true);
	if (ret)
		goto out;
	s->installed = true;
	s->step = "display";
	ret = bl8000_display_suspend(&s->restore);
	if (ret)
		goto out;
	s->display = true;
	s->step = "devices";
	return 0;
out:
	s->error = ret;
	return ret;
}

static int board_prepare(void)
{
	struct bl_sleep *s = &sleep_ctx;

	/* After device suspend, before noirq. The parent PMIC wake line
	 * must already be armed. A discharge or USB role change can abort
	 * later during the device noirq phase too.
	 */
	if (!mt6359p_wake_ready()) {
		s->step = "wake-source";
		s->error = -ENODEV;
	} else if (!mt6877_lvts_sleep_ready()) {
		s->step = "thermal";
		s->error = -EAGAIN;
	} else if (!mtk_mcupm_is_ready() ||
		   !cpumask_equal(&s->online, cpu_online_mask)) {
		s->step = "cpu-mask";
		s->error = -EAGAIN;
	} else if (pm_wakeup_pending()) {
		s->step = "pending";
		s->error = -EBUSY;
	} else {
		s->collapse = bl8000_display_power_collapse_ready();
		s->cluster = !s->collapse && !cluster_blocked &&
			     mt6877_s2idle_cluster_candidate();
		s->step = "noirq";
		s->prepared = true;
		/* Publish the online mask and selected PSCI path to idle CPUs. */
		smp_store_release(&s->armed, true);
	}
	return s->error;
}

static void board_wake(void)
{
	/* dpm_noirq_resume_devices has not yet cleared hardware latches. */
	if (READ_ONCE(pm_wakeup_irq))
		sleep_ctx.wake_irq = READ_ONCE(pm_wakeup_irq);
}

static void board_sync(void)
{
	sleep_ctx.synced = true;
}

/* DPM has paused cpuidle on exit. There can be no new participants. */
static void board_restore(void)
{
	struct bl_sleep *s = &sleep_ctx;

	/* Pair with the acquire on every new entry. */
	smp_store_release(&s->armed, false);
	if (!s->error && (!cpumask_empty(&s->inside) ||
			  s->core || s->enters != s->exits)) {
		s->step = "incomplete";
		s->error = -EIO;
	}
}

static void board_end(void)
{
	struct bl_sleep *s = &sleep_ctx;

	if (s->installed)
		mt6877_cpuidle_arm_sleep(false);
	if (s->display)
		s->restore = bl8000_display_resume();
	if (s->hotplug)
		cpu_hotplug_enable();
	if (!s->wake_irq)
		s->wake_irq = READ_ONCE(pm_wakeup_irq);
	if (s->restore) {
		if (!s->error)
			s->step = "display-restore";
	} else if (!s->error) {
		if (!s->prepared) {
			s->error = -ECANCELED;
		} else if (!s->cycles) {
			s->step = "early-wake";
		} else {
			s->step = "resumed";
		}
	}
	s->elapsed = ktime_get_boot_ns() - s->start;
}

static const struct platform_s2idle_ops board_ops = {
	.begin = board_begin,
	.prepare = board_prepare,
	.wake = board_wake,
	.sync = board_sync,
	.restore = board_restore,
	.end = board_end,
};

/* Called after .end, still under system_transition_mutex. Retain the
 * actual DPM errno instead of inventing an incomplete CPU transaction
 * when the noirq callbacks refused to suspend. Keep rollback separate.
 */
int mt6877_s2idle_result(const struct platform_s2idle_ops *ops, int error)
{
	struct bl_sleep *s = &sleep_ctx;

	if (ops != &board_ops)
		return error;
	if (error) {
		if (!s->error || s->error == -ECANCELED) {
			s->step = s->prepared ? "noirq" : "devices";
			s->error = error;
		}
	} else if (s->prepared && !s->synced && !s->error) {
		s->step = "incomplete";
		s->error = -EIO;
	}
	if (s->cluster && (error || s->error || s->restore))
		cluster_blocked = true;
	pr_info("BL8000 sleep #%u %s: entries=%u cycles=%u wake_irq=%u error=%d restore=%d\n",
		s->sequence, s->step, s->enters, s->cycles, s->wake_irq,
		s->error, s->restore);
	return error ?: s->error ?: s->restore;
}

/* Protect reads against a second process entering the freezer. Only
 * this last completed transaction is available, no physical addresses.
 */
static ssize_t status_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	struct bl_sleep snap;
	bool blocked;
	int ret;

	if (!mutex_trylock(&system_transition_mutex))
		return -EBUSY;
	snap = sleep_ctx;
	blocked = cluster_blocked;
	mutex_unlock(&system_transition_mutex);
	ret = bl8000_usb_suspend_ready();
	return scnprintf(buf, PAGE_SIZE,
			 "sequence=%u stage=%s error=%d restore=%d mode=%s cpu_ready=%u usb=%d prepared=%u entries=%u exits=%u cycles=%u cpus=%u returns=%u wake_irq=%u elapsed_ms=%llu cluster=%u cluster_blocked=%u\n",
			 snap.sequence, snap.step, snap.error, snap.restore,
			 !snap.prepared ? "none" :
			 snap.collapse ? "system" : "retained",
			 mtk_mcupm_is_ready(), ret, snap.prepared,
			 snap.enters, snap.exits, snap.cycles,
			 cpumask_weight(&snap.online),
			 cpumask_weight(&snap.returned),
			 snap.wake_irq,
			 (unsigned long long)div_u64(snap.elapsed, NSEC_PER_MSEC),
			 snap.cluster, blocked);
}

static struct kobj_attribute sleep_status =
	__ATTR(status, 0400, status_show, NULL);

static int __init board_sleep_init(void)
{
	struct kobject *dir;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return 0;
	/* A generic PSCI SYSTEM_SUSPEND registration can prefer "deep".
	 * The board explicitly selected suspend-method = "s2idle".
	 */
	mem_sleep_current = PM_SUSPEND_TO_IDLE;
	s2idle_set_ops(&board_ops);
	dir = kobject_create_and_add("bl8000_sleep", kernel_kobj);
	if (!dir)
		return -ENOMEM;
	ret = sysfs_create_file(dir, &sleep_status.attr);
	if (ret) {
		kobject_put(dir);
		return ret;
	}
	return 0;
}
late_initcall_sync(board_sleep_init);
