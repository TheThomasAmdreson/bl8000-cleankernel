// SPDX-License-Identifier: GPL-2.0
/*
 * CPU rendezvous and hang detection for MT6877.
 * Image +0x9cdfe8..+0x9cf25c and +0x1bed56c..+0x1bed8a8.
 */
#include <linux/cpu.h>
#include <linux/cpuhotplug.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kthread.h>
#include <linux/kobject.h>
#include <linux/sysfs.h>
#include <linux/ktime.h>
#include <linux/of_address.h>
#include <linux/sched/clock.h>
#include <linux/soc/mediatek/mt6877-syst.h>
#include <linux/sched/debug.h>
#include <linux/sched/signal.h>
#include <linux/suspend.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#include <uapi/linux/sched/types.h>

#include "internal.h"
#include "mrdump.h"

#define WDK_INTERVAL_US		15000000ULL
#define WDK_TOLERANCE_US	100000UL
#define WDK_DEFER		(8 * HZ)
#define WDK_KICK_TAG		0x44000000
#define WDK_CHECK_TAG		0x42000000
#define WDK_CPU_LIMIT		16
#define RGU_MODE		0x000
#define RGU_LENGTH		0x004
#define RGU_RESTART		0x008
#define RGU_STATUS		0x00c
#define RGU_NONRST2		0x024
#define RGU_LEFT		0x514
#define RGU_RELOAD		0x1971
#define SYST_CNT_LO		0x008
#define SYST_CNT_HI		0x00c
#define SYST_CON		0x040
#define SYST_VAL		0x044

struct wdk_cpu {
	struct task_struct *task;
	unsigned int id;
	u64 hotplug_ns;
	u64 kick_ns;
};

static struct {
	void __iomem *rgu;
	void __iomem *timer;
	struct timer_list dump;
	struct wdk_cpu cpu[WDK_CPU_LIMIT];
	struct workqueue_struct *wq;
	u32 plug;
	u32 check;
	u32 kick;
	u32 skip;
	u64 next_us;
	u64 last_full;
	u64 armed;
	u64 suspend_ns;
	u64 resume_ns;
	bool hung;
	bool fatal;
	bool suspending;
} wdk;
static DEFINE_SPINLOCK(wdk_lock);

enum wdk_action {
	WDK_OK,
	WDK_MISSING,
	WDK_LOW,
};

static void wdk_record_time(void)
{
	u32 lo, hi;

	lo = readl(wdk.timer + SYST_CNT_LO);
	hi = readl(wdk.timer + SYST_CNT_HI);
	aee_rr_rec_wdk_systimer_cnt(((u64)hi << 32) | lo);
	aee_rr_rec_wdk_ktime(sched_clock());
}

/* No calls into scheduler diagnostics with wdk_lock held. */
static void kwdt_dump_func(u32 missing)
{
	struct task_struct *group, *p;
	unsigned int cpu;

	pr_emerg("wdk: HWT, absent CPUs %04x, suspend %llu resume %llu\n",
		 missing, READ_ONCE(wdk.suspend_ns), READ_ONCE(wdk.resume_ns));
	mt6877_syst_dump();
	for_each_possible_cpu(cpu) {
		struct wdk_cpu *wc = &wdk.cpu[cpu];

		pr_emerg("wdk: CPU%u last kick %llu hotplug %llu\n", cpu,
			 READ_ONCE(wc->kick_ns), READ_ONCE(wc->hotplug_ns));
	}

	rcu_read_lock();
	for_each_process_thread(group, p) {
		/* Do not dereference a runqueue's curr while other CPUs run. */
		if (READ_ONCE(p->on_cpu) || !strncmp(p->comm, "watchdogd", TASK_COMM_LEN))
			sched_show_task(p);
	}
	rcu_read_unlock();

	writel(RGU_RELOAD, wdk.rgu + RGU_RESTART);
	aee_rr_rec_exp_type(1);
	mt6877_mrdump_fault(MRDUMP_WATCHDOG, NULL);
	panic("HWT: MT6877 watchdog quorum missing %#x", missing);
}

/* Timer expiry and the late-timer fallback can race. Only one dumps. */
static void aee_dump_timer_func(struct timer_list *unused)
{
	u32 missing;
	u64 now;
	bool fatal = false, reload = false;

	spin_lock(&wdk_lock);
	now = sched_clock();
	missing = wdk.check & ~wdk.kick;
	if (!wdk.armed || wdk.fatal || wdk.suspending)
		goto out;
	if (now - wdk.armed < 8ULL * NSEC_PER_SEC ||
	    now - wdk.last_full < 9ULL * NSEC_PER_SEC) {
		wdk.armed = 0;
		wdk.hung = false;
	} else if (wdk.hung && missing) {
		wdk.fatal = true;
		fatal = true;
	} else {
		wdk.armed = 0;
		wdk.hung = false;
		reload = true;
	}
out:
	spin_unlock(&wdk_lock);
	if (fatal)
		kwdt_dump_func(missing);
	if (reload) {
		writel(readl(wdk.rgu + RGU_LENGTH) | BIT(3),
		       wdk.rgu + RGU_LENGTH);
		writel(RGU_RELOAD, wdk.rgu + RGU_RESTART);
	}
}

static void wdk_wake(enum wdk_action action, u32 missing, u32 left)
{
	pr_warn("wdk: missing %#x, %us left, SYST0 %08x/%08x\n", missing,
		left, readl(wdk.timer + SYST_CON), readl(wdk.timer + SYST_VAL));
	pm_system_wakeup();
	/* A low remaining count alone does not arm a CPU hang dump. */
	if (action != WDK_MISSING)
		return;
	spin_lock_bh(&wdk_lock);
	if (!wdk.suspending && wdk.hung && !wdk.armed && !wdk.fatal) {
		wdk.armed = sched_clock();
		mod_timer(&wdk.dump, jiffies + WDK_DEFER);
	}
	spin_unlock_bh(&wdk_lock);
}

/* Called with bottom halves disabled. Rates follow the first kick of a
 * sweep, not the creation time of a given CPU's kthread.
 */
static unsigned long wdk_interval(void)
{
	u64 now = ktime_to_us(ktime_get());

	if (!(wdk.kick & wdk.check))
		wdk.next_us = now + WDK_INTERVAL_US;
	return min_t(u64, wdk.next_us - now, WDK_INTERVAL_US);
}

static int kwdt_thread(void *arg)
{
	struct wdk_cpu *wc = arg;
	struct sched_param param = { .sched_priority = 99 };
	unsigned long delay;
	unsigned int cpu;
	u32 left, missing, status;
	enum wdk_action action;
	u64 now;

	if (sched_setscheduler(current, SCHED_FIFO, &param))
		pr_warn("wdk: failed to set CPU%u FIFO priority\n", wc->id);
	while (!kthread_should_stop()) {
		action = WDK_OK;
		spin_lock_bh(&wdk_lock);
		cpu = smp_processor_id();
		if (wdk.fatal || wdk.suspending || !wdk.cpu[cpu].task ||
		    !(wdk.plug & BIT(wc->id))) {
			spin_unlock_bh(&wdk_lock);
			delay = WDK_INTERVAL_US;
			goto sleep;
		}
		delay = wdk_interval();
		left = 15;
		if (readl(wdk.rgu + RGU_MODE) & BIT(0))
			left = readl(wdk.rgu + RGU_LEFT) >> 15;
		status = readl(wdk.rgu + RGU_STATUS);

		now = sched_clock();
		if (wdk.armed && now - wdk.armed > 13ULL * NSEC_PER_SEC) {
			wdk.fatal = true;
			missing = wdk.check & ~wdk.kick;
			spin_unlock_bh(&wdk_lock);
			kwdt_dump_func(missing);
			break;
		}

		if (cpu != wc->id) {
			wdk.kick |= BIT(wc->id);
		} else if (!(wdk.kick & BIT(cpu))) {
			wdk.kick |= BIT(cpu);
		} else if (!wdk.hung && (wdk.check & ~wdk.kick) &&
			   now - wc->hotplug_ns > delay * NSEC_PER_USEC) {
			wdk.hung = true;
			action = WDK_MISSING;
		}
		if (left <= 4 && !wdk.hung) {
			wdk.hung = true;
			action = WDK_LOW;
		}
		wdk.cpu[cpu].kick_ns = now;
		missing = wdk.check & ~wdk.kick;
		if (!missing) {
			wdk.last_full = now;
			del_timer(&wdk.dump);
			wdk.armed = 0;
			wdk.skip = 0;
			wdk.kick = 0;
			wdk.hung = false;
			action = WDK_OK;
		}
		if (action == WDK_OK) {
			aee_rr_rec_kick(WDK_KICK_TAG | wdk.kick);
			aee_rr_rec_check(WDK_CHECK_TAG | wdk.check);
		}

		/* A hotplugged CPU joins subsequent rounds. If migration put
		 * two workers on one CPU, skip the duplicate for this round.
		 */
		wdk.check |= (wdk.plug | BIT(cpu)) & ~wdk.skip;
		if (cpu != wc->id) {
			wdk.check &= ~BIT(cpu);
			wdk.skip |= BIT(cpu);
		}
		spin_unlock_bh(&wdk_lock);
		if (action != WDK_OK)
			wdk_wake(action, missing, left);
		if (status & BIT(29))
			pr_warn_ratelimited("wdk: TOPRGU IRQ pending\n");
sleep:
		usleep_range(delay, delay + WDK_TOLERANCE_US);
	}
	return 0;
}

static int wk_cpu_callback_online(unsigned int cpu)
{
	struct wdk_cpu *wc = &wdk.cpu[cpu];
	struct task_struct *task = wc->task;
	int ret;

	if (!task) {
		wc->id = cpu;
		task = kthread_create(kwdt_thread, wc, "wdtk-%u", cpu);
		if (IS_ERR(task)) {
			pr_err("wdk: CPU%u thread unavailable: %ld\n", cpu,
			       PTR_ERR(task));
			return 0;
		}
		kthread_bind(task, cpu);
	} else {
		ret = set_cpus_allowed_ptr(task, cpumask_of(cpu));
		if (ret) {
			pr_err("wdk: CPU%u affinity failed: %d\n", cpu, ret);
			return 0;
		}
	}
	spin_lock_bh(&wdk_lock);
	wc->task = task;
	wc->hotplug_ns = sched_clock();
	wdk.plug |= BIT(cpu);
	spin_unlock_bh(&wdk_lock);
	wake_up_process(task);
	return 0;
}

static int wk_cpu_callback_offline(unsigned int cpu)
{
	spin_lock_bh(&wdk_lock);
	wdk.plug &= ~BIT(cpu);
	wdk.check &= ~BIT(cpu);
	wdk.cpu[cpu].hotplug_ns = sched_clock();
	spin_unlock_bh(&wdk_lock);
	return 0;
}

static void wdk_work_callback(struct work_struct *work)
{
	int online, offline;
	unsigned int cpu;

	cpu_hotplug_disable();
	online = cpuhp_setup_state_nocalls(CPUHP_AP_ONLINE_DYN,
					    "watchdog:wdkctrl:online",
					    wk_cpu_callback_online, NULL);
	if (online < 0)
		goto error;
	offline = cpuhp_setup_state_nocalls(CPUHP_BP_PREPARE_DYN,
					     "watchdog:wdkctrl:offline",
					     NULL, wk_cpu_callback_offline);
	if (offline < 0) {
		cpuhp_remove_state_nocalls(online);
		goto error;
	}

	spin_lock_bh(&wdk_lock);
	for_each_online_cpu(cpu)
		wdk.check |= BIT(cpu);
	spin_unlock_bh(&wdk_lock);
	for_each_online_cpu(cpu)
		wk_cpu_callback_online(cpu);
	spin_lock_bh(&wdk_lock);
	wdk.check &= wdk.plug;
	spin_unlock_bh(&wdk_lock);
	cpu_hotplug_enable();
	return;
error:
	cpu_hotplug_enable();
	pr_err("wdk: CPU hotplug registration failed\n");
}

static DECLARE_WORK(wdk_work, wdk_work_callback);

static int wdt_pm_notify(struct notifier_block *nb, unsigned long event,
			 void *unused)
{
	wdk_record_time();
	switch (event) {
	case PM_HIBERNATION_PREPARE:
	case PM_SUSPEND_PREPARE:
	case PM_RESTORE_PREPARE:
		spin_lock_bh(&wdk_lock);
		wdk.suspending = true;
		wdk.suspend_ns = sched_clock();
		wdk.hung = false;
		wdk.armed = 0;
		spin_unlock_bh(&wdk_lock);
		del_timer_sync(&wdk.dump);
		break;
	case PM_POST_HIBERNATION:
	case PM_POST_SUSPEND:
	case PM_POST_RESTORE:
		spin_lock_bh(&wdk_lock);
		wdk.resume_ns = sched_clock();
		wdk.suspending = false;
		spin_unlock_bh(&wdk_lock);
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block wdt_pm_nb = { .notifier_call = wdt_pm_notify };

static void __iomem *__init wdk_map(const char *compatible, u32 last)
{
	struct device_node *np;
	struct resource res;
	void __iomem *base = NULL;

	np = of_find_compatible_node(NULL, NULL, compatible);
	if (np && of_device_is_available(np) &&
	    !of_address_to_resource(np, 0, &res) &&
	    resource_size(&res) >= last + sizeof(u32))
		base = of_iomap(np, 0);
	of_node_put(np);
	return base;
}

#ifdef CONFIG_BL8000_WDK_STATUS
/* A read-only integration aid. No private device data or raw MMIO. */
static ssize_t status_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	u32 plug, check, kick;
	u64 last;
	bool hung, suspending;

	spin_lock_bh(&wdk_lock);
	plug = wdk.plug;
	check = wdk.check;
	kick = wdk.kick;
	last = wdk.last_full;
	hung = wdk.hung;
	suspending = wdk.suspending;
	spin_unlock_bh(&wdk_lock);
	return scnprintf(buf, PAGE_SIZE,
			 "online=%04x required=%04x seen=%04x last_ns=%llu hung=%u suspend=%u\n",
			 plug, check, kick, last, hung, suspending);
}

static struct kobj_attribute status_attr = __ATTR_RO(status);

/*
 * The watchdog core's "active" flag describes userspace ownership. The
 * bootloader may have armed TOPRGU before anyone opens /dev/watchdog.
 * Sample the same two fields as kwdt_thread without touching RESTART.
 */
static ssize_t toprgu_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	bool enabled = readl(wdk.rgu + RGU_MODE) & BIT(0);
	u32 left = enabled ? readl(wdk.rgu + RGU_LEFT) >> 15 : 0;

	return scnprintf(buf, PAGE_SIZE, "enabled=%u left_s=%u\n",
			 enabled, left);
}

static struct kobj_attribute toprgu_attr = __ATTR_RO(toprgu);

static void __init wdk_publish_status(void)
{
	struct kobject *dir = kobject_create_and_add("mt6877_wdk", kernel_kobj);

	if (!dir)
		return;
	if (sysfs_create_file(dir, &status_attr.attr)) {
		kobject_put(dir);
		return;
	}
	if (sysfs_create_file(dir, &toprgu_attr.attr))
		pr_warn("wdk: TOPRGU readout unavailable\n");
}
#else
static inline void wdk_publish_status(void) {}
#endif

static int __init hangdet_init(void)
{
	u32 boot;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return 0;
	if (nr_cpu_ids > WDK_CPU_LIMIT)
		return -E2BIG;
	wdk.rgu = wdk_map("mediatek,mt6589-wdt", RGU_LEFT);
	if (!wdk.rgu)
		return -ENODEV;
	wdk.timer = wdk_map("mediatek,mt6765-timer", SYST_VAL);
	if (!wdk.timer) {
		ret = -ENODEV;
		goto unmap_rgu;
	}

	/* LK and syscon-reboot-mode own other bits in NONRST_REG2. */
	boot = readl(wdk.rgu + RGU_NONRST2);
	writel((boot & GENMASK(28, 0)) | 0x60000000, wdk.rgu + RGU_NONRST2);
	wdk.wq = create_singlethread_workqueue("mt-wdk");
	if (!wdk.wq) {
		ret = -ENOMEM;
		goto unmap_timer;
	}
	timer_setup(&wdk.dump, aee_dump_timer_func, 0);
	ret = register_pm_notifier(&wdt_pm_nb);
	if (ret) {
		destroy_workqueue(wdk.wq);
		goto unmap_timer;
	}
	wdk_record_time();
	queue_work(wdk.wq, &wdk_work);
	wdk_publish_status();
	return 0;

unmap_timer:
	iounmap(wdk.timer);
unmap_rgu:
	iounmap(wdk.rgu);
	return ret;
}
device_initcall(hangdet_init);
