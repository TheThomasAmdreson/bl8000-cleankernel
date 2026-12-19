// SPDX-License-Identifier: GPL-2.0
/*
 * BL8000 PPM client 1. Image +0x1ba4850, +0x89d06c..+0x89d5a0.
 * The controller publishes a mask. Only the worker changes CPU devices.
 */
#include <linux/arm-smccc.h>
#include <linux/cpu.h>
#include <linux/cpuhotplug.h>
#include <linux/device.h>
#include <linux/freezer.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/of.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <linux/topology.h>
#include <linux/wait.h>

#include "mt6877-power.h"

#define HPS_CPUS		8
#define HPS_BIG_FIRST		6
#define HPS_ATTEMPTS		12
#define HPS_CPU_OFF		0xc2000212U
#define HPS_CLUSTER_OFF		0xc2000210U

static DECLARE_WAIT_QUEUE_HEAD(hps_wait);
static DEFINE_SPINLOCK(hps_lock);
static struct wakeup_source *hps_wake;
static cpumask_t seen_online;
static cpumask_t removed;
static unsigned int requested;
static bool pending;
static bool paused;
static bool firmware_rejected;

/* +0x60dd8. The argument is a logical CPU number or a cluster number,
 * not an MPIDR. The CPU has already left the online set at this point.
 */
static void mt6877_hps_notify(unsigned int function, unsigned int id)
{
	struct arm_smccc_res res;

	arm_smccc_smc(function, id, 0, 0, 0, 0, 0, 0, &res);
	if ((s32)res.a0 == SMCCC_RET_NOT_SUPPORTED) {
		WRITE_ONCE(firmware_rejected, true);
		pr_err_ratelimited("cpuhp-ppm: unsupported CPU power call %#x\n",
				   function);
	}
}

/* A failed CPU bring-up can unwind the BP callbacks without ever
 * reaching the online stage. Do not send duplicate CPU-off SMCs then.
 * A core restored by any other owner is no longer ours to bring up.
 */
static int mt6877_hps_cpu_online(unsigned int cpu)
{
	cpumask_set_cpu(cpu, &seen_online);
	cpumask_clear_cpu(cpu, &removed);
	return 0;
}

static int mt6877_hps_cpu_dead(unsigned int cpu)
{
	int cluster = topology_physical_package_id(cpu);
	unsigned int other;

	if (cpu_online(cpu) || !cpumask_test_and_clear_cpu(cpu, &seen_online))
		return 0;
	mt6877_hps_notify(HPS_CPU_OFF, cpu);
	for_each_online_cpu(other)
		if (topology_physical_package_id(other) == cluster)
			return 0;
	mt6877_hps_notify(HPS_CLUSTER_OFF, cluster);
	return 0;
}

/* +0x89d554 only copies the target under the client lock and wakes the
 * thread. A replacement target also invalidates the current pass.
 */
static void mt6877_hps_request(unsigned int mask)
{
	if (!(mask & BIT(0)) || mask >= BIT(HPS_CPUS))
		return;
	spin_lock(&hps_lock);
	requested = mask;
	WRITE_ONCE(pending, true);
	spin_unlock(&hps_lock);
	wake_up(&hps_wait);
}

static bool mt6877_hps_interrupted(void)
{
	return READ_ONCE(pending) || READ_ONCE(paused) ||
	       READ_ONCE(system_state) != SYSTEM_RUNNING || kthread_should_stop();
}

/* The device core requires device_hotplug_lock. No PPM lock or CPU
 * read lock can be held by the thread entering cpu_up()/cpu_down().
 * Do not start a CPU which another client left offline, including a
 * failed secondary at boot.
 */
static int mt6877_hps_change(unsigned int cpu, bool online)
{
	struct device *dev;
	unsigned int attempt;
	int ret;

	for (attempt = 0; attempt < HPS_ATTEMPTS; attempt++) {
		lock_device_hotplug();
		ret = -ECANCELED;
		if (mt6877_hps_interrupted())
			goto unlock;
		ret = 0;
		if (cpu_online(cpu) == online)
			goto unlock;
		if (online && !cpumask_test_cpu(cpu, &removed))
			goto unlock;
		ret = -ENODEV;
		dev = get_cpu_device(cpu);
		if (!dev || !cpu_present(cpu) || !cpu_is_hotpluggable(cpu))
			goto unlock;
		ret = -EPERM;
		if (!cpu || (!online && (num_online_cpus() <= 1 || !cpu_online(0) ||
					READ_ONCE(firmware_rejected))))
			goto unlock;

		ret = online ? device_online(dev) : device_offline(dev);
		/* Preserve ownership across a failed return, including an
		 * AP callback followed by a later CPUHP rollback.
		 */
		if ((!ret && !online) || (ret && online && !cpu_online(cpu)))
			cpumask_set_cpu(cpu, &removed);
unlock:
		unlock_device_hotplug();
		if (ret != -EBUSY && ret != -EAGAIN)
			break;
		cond_resched();
	}
	return ret;
}

/* +0x89d2d4 and +0x89d3e8. Bring CPUs back before taking any away.
 * If one cannot return, finish the other returns and skip removals.
 */
static void mt6877_hps_update(unsigned int mask)
{
	unsigned int pass, cpu;
	bool failed = false;
	int ret;

	for (pass = 0; pass < 2 && !failed; pass++) {
		bool online = pass == 0;

		for_each_possible_cpu(cpu) {
			bool wanted = mask & BIT(cpu);

			if (!cpu || wanted != online)
				continue;
			ret = mt6877_hps_change(cpu, online);
			if (!ret)
				continue;
			if (ret == -ECANCELED)
				return;
			pr_warn_ratelimited("cpuhp-ppm: CPU%u %s failed (%d)\n",
					    cpu, online ? "online" : "offline", ret);
			if (!online)
				return;
			failed = true;
		}
	}
}

static int mt6877_hps_thread(void *unused)
{
	unsigned int mask;

	set_freezable();
	for (;;) {
		wait_event_freezable(hps_wait, kthread_should_stop() ||
				     (READ_ONCE(pending) && !READ_ONCE(paused)));
		if (kthread_should_stop())
			return 0;
		spin_lock(&hps_lock);
		if (!pending || paused) {
			spin_unlock(&hps_lock);
			continue;
		}
		mask = requested;
		WRITE_ONCE(pending, false);
		spin_unlock(&hps_lock);

		__pm_stay_awake(hps_wake);
		mt6877_hps_update(mask);
		__pm_relax(hps_wake);
	}
}

static int mt6877_hps_pm(struct notifier_block *nb, unsigned long event,
			 void *unused)
{
	switch (event) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
		spin_lock(&hps_lock);
		WRITE_ONCE(paused, true);
		spin_unlock(&hps_lock);
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
		spin_lock(&hps_lock);
		WRITE_ONCE(paused, false);
		WRITE_ONCE(pending, !!requested);
		spin_unlock(&hps_lock);
		wake_up(&hps_wait);
		break;
	default:
		return NOTIFY_DONE;
	}
	return NOTIFY_OK;
}

static struct notifier_block hps_pm_nb = {
	.notifier_call = mt6877_hps_pm,
};

/* get_cpu_topology +0x60c08 and ppm_notifier +0x89d0ec. The two
 * contiguous ranges and their package IDs are specific to this DT.
 */
static bool __init mt6877_hps_topology(void)
{
	struct device_node *np;
	unsigned int cpu;
	const char *method;
	bool disabled;

	if (num_possible_cpus() != HPS_CPUS || num_present_cpus() != HPS_CPUS)
		return false;
	np = of_find_node_by_path("/psci");
	if (!np)
		return false;
	disabled = !of_device_is_compatible(np, "arm,psci-1.0") ||
		   of_property_match_string(np, "method", "smc") < 0;
	of_node_put(np);
	if (disabled)
		return false;
	np = of_find_node_by_path("/cpus/virtual-cpu-map");
	if (np) {
		of_node_put(np);
		return false;
	}
	np = of_find_node_by_path("/cpus/cpu-map");
	if (!np)
		return false;
	of_node_put(np);
	for_each_present_cpu(cpu) {
		if (cpu >= HPS_CPUS || topology_physical_package_id(cpu) !=
		    (cpu >= HPS_BIG_FIRST))
			return false;
		np = of_get_cpu_node(cpu, NULL);
		if (!np)
			return false;
		disabled = of_property_match_string(np, "enable-method", "psci") < 0 ||
			   (!of_property_read_string(np, "smp-method", &method) &&
			    !strcmp(method, "disabled"));
		of_node_put(np);
		if (disabled)
			return false;
	}
	return true;
}

static int __init mt6877_hps_init(void)
{
	struct task_struct *task;
	int bp, ap, ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return 0;
	if (!mt6877_hps_topology()) {
		pr_warn("cpuhp-ppm: unsupported CPU map or hotplug disabled\n");
		return 0;
	}
	/* +0x1ba488c. cpuhp_platform_cpuon (+0x60dd0) sends no command.
	 * Use an AP callback only for the local online and ownership masks.
	 */
	cpus_read_lock();
	cpumask_copy(&seen_online, cpu_online_mask);
	bp = cpuhp_setup_state_nocalls_cpuslocked(CPUHP_BP_PREPARE_DYN,
						   "hps/cpuhotplug", NULL,
						   mt6877_hps_cpu_dead);
	if (bp < 0) {
		cpus_read_unlock();
		ret = bp;
		goto failed;
	}
	ap = cpuhp_setup_state_nocalls_cpuslocked(CPUHP_AP_ONLINE_DYN,
						   "hps/cpuhotplug:online",
						   mt6877_hps_cpu_online, NULL);
	if (ap < 0)
		cpuhp_remove_state_nocalls_cpuslocked(bp);
	cpus_read_unlock();
	if (ap < 0) {
		ret = ap;
		goto failed;
	}
	ret = register_pm_notifier(&hps_pm_nb);
	if (ret)
		goto remove_state;
	hps_wake = wakeup_source_register(NULL, "hps");
	if (!hps_wake) {
		ret = -ENOMEM;
		goto remove_pm;
	}
	task = kthread_run(mt6877_hps_thread, NULL, "cpuhp-ppm");
	if (IS_ERR(task)) {
		ret = PTR_ERR(task);
		goto remove_wake;
	}
	mt6877_ppm_register_hotplug(mt6877_hps_request);
	return 0;

remove_wake:
	wakeup_source_unregister(hps_wake);
remove_pm:
	unregister_pm_notifier(&hps_pm_nb);
remove_state:
	cpuhp_remove_state_nocalls(ap);
	cpuhp_remove_state_nocalls(bp);
failed:
	pr_err("cpuhp-ppm: hotplug unavailable (%d), frequency limits only\n",
	       ret);
	return ret;
}
late_initcall(mt6877_hps_init);
