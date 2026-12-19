// SPDX-License-Identifier: GPL-2.0
/*
 * CPU PM boot sequence for the Blackview BL8000.
 * The early latency request keeps the menu governor in WFI until MCUPM
 * has taken ownership of CPU PM and the factory boot interval has elapsed.
 */
#include <linux/cpu.h>
#include <linux/cpuhotplug.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/pm_qos.h>
#include <linux/soc/mediatek/mt6877-lpm.h>
#include <linux/soc/mediatek/mt6877-mcupm.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>

#include "lpm.h"

#define CPU_PM_SRAM		0x11b000
#define CPU_PM_SIZE		0x500
#define CPU_PM_PRESERVE		8
#define BOOT_LATENCY_US		2
#define BOOT_DELAY_SECONDS	60

static struct pm_qos_request cpu_latency;
static DEFINE_RAW_SPINLOCK(lpm_lock);
static DEFINE_MUTEX(start_lock);
static cpumask_t pm_cpus;
static bool idle_enabled;
static bool sram_ready;
static bool late_init_done;
static bool platform_ready;
static bool ap_notified;

static int __init mt6877_lpm_resource(const char *compatible,
				      struct resource *res)
{
	struct device_node *np;
	int ret;

	np = of_find_compatible_node(NULL, NULL, compatible);
	if (!np)
		return -ENODEV;
	ret = of_address_to_resource(np, 0, res);
	of_node_put(np);
	return ret;
}

/* mt6877_early_init +0x1beef64, mtk_lp_plat_apmcu_early_init +0x1bef150. */
static int __init mt6877_lpm_early_init(void)
{
	struct resource ctrl, sram;
	void __iomem *base;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return 0;

	/* MCUSYS_CTRL is within the MCUCFG mapping used by CPUFreq. No
	 * controller register is accessed on this non-debug path.
	 */
	ret = mt6877_lpm_resource("mediatek,mcusys-ctrl", &ctrl);
	if (ret)
		return ret;
	ret = mt6877_lpm_resource("mediatek,cpupm-sysram", &sram);
	if (ret)
		return ret;
	if (!resource_size(&ctrl) || sram.start != CPU_PM_SRAM ||
	    resource_size(&sram) < CPU_PM_SIZE)
		return -EINVAL;
	base = ioremap(sram.start, CPU_PM_SIZE);
	if (!base)
		return -ENOMEM;

	pm_qos_add_request(&cpu_latency, PM_QOS_CPU_DMA_LATENCY,
			   PM_QOS_DEFAULT_VALUE);
	memset_io(base + CPU_PM_PRESERVE, 0, CPU_PM_SIZE - CPU_PM_PRESERVE);
	mb();
	iounmap(base);
	pm_qos_update_request(&cpu_latency, BOOT_LATENCY_US);
	sram_ready = true;
	return 0;
}
subsys_initcall(mt6877_lpm_early_init);

static bool mt6877_lpm_allowed(unsigned int cpu)
{
	unsigned long flags;
	bool allowed;

	raw_spin_lock_irqsave(&lpm_lock, flags);
	allowed = idle_enabled && cpumask_test_cpu(cpu, &pm_cpus);
	raw_spin_unlock_irqrestore(&lpm_lock, flags);
	return allowed && mtk_mcupm_is_ready();
}

static const struct mt6877_cpuidle_pm mt6877_idle_pm = {
	.idle_allowed = mt6877_lpm_allowed,
};

/* Both hotplug directions first inhibit idle, then resynchronise the
 * online set once the CPU has crossed the online/offline boundary.
 */
static int mt6877_hp_prepare(unsigned int cpu)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&lpm_lock, flags);
	idle_enabled = false;
	raw_spin_unlock_irqrestore(&lpm_lock, flags);
	pm_qos_update_request(&cpu_latency, BOOT_LATENCY_US);
	return 0;
}

static int mt6877_hp_complete(unsigned int cpu)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&lpm_lock, flags);
	cpumask_copy(&pm_cpus, cpu_online_mask);
	idle_enabled = true;
	raw_spin_unlock_irqrestore(&lpm_lock, flags);
	pm_qos_update_request(&cpu_latency, PM_QOS_DEFAULT_VALUE);
	return 0;
}

static int mt6877_enable_idle(void)
{
	int bp, ap;

	cpus_read_lock();
	bp = cpuhp_setup_state_nocalls_cpuslocked(CPUHP_BP_PREPARE_DYN,
						  "cpuidle_cb",
						  mt6877_hp_prepare,
						  mt6877_hp_complete);
	if (bp < 0) {
		cpus_read_unlock();
		return bp;
	}
	ap = cpuhp_setup_state_nocalls_cpuslocked(CPUHP_AP_ONLINE_DYN,
						  "cpuidle_cb",
						  mt6877_hp_complete,
						  mt6877_hp_prepare);
	if (ap < 0)
		cpuhp_remove_state_nocalls_cpuslocked(bp);
	else
		mt6877_hp_complete(0);
	cpus_read_unlock();
	return ap < 0 ? ap : 0;
}

/* __mtk_lp_plat_wait_depd_condition +0x9ec508. A delayed worker keeps
 * the one-second polling interval without blocking the initcall thread.
 */
static void mt6877_lpm_wait(struct work_struct *work)
{
	struct timespec64 now;
	int ret;

	if (!ap_notified) {
		ret = mt6877_mcupm_lpm_ready();
		if (ret == -EPROBE_DEFER || ret == -EAGAIN)
			goto wait;
		if (ret) {
			pr_warn("mt6877-lpm: AP-ready handshake failed (%d)\n", ret);
			return;
		}
		ap_notified = true;
		goto wait;
	}

	ktime_get_boottime_ts64(&now);
	if (!mtk_mcupm_is_ready() || now.tv_sec <= BOOT_DELAY_SECONDS)
		goto wait;

	ret = mt6877_enable_idle();
	if (ret)
		pr_warn("mt6877-lpm: hotplug setup failed (%d), WFI only\n", ret);
	else
		pr_info("mt6877-lpm: MCUPM ready, CPU idle limit released\n");
	return;

wait:
	schedule_delayed_work(to_delayed_work(work), msecs_to_jiffies(1000));
}
static DECLARE_DELAYED_WORK(lpm_wait, mt6877_lpm_wait);

static int mt6877_lpm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct platform_device *child;
	int ret;

	if (!sram_ready)
		return -ENODEV;
	if (of_property_match_string(dev->of_node, "cpupm-method", "mcu") < 0 ||
	    of_property_match_string(dev->of_node, "suspend-method", "s2idle") < 0)
		return -EINVAL;

	/* +0x1bedeb0 selects suspend-to-idle for this DT. The separate
	 * system-suspend power state is not enabled for ordinary CPU idle.
	 */
	mem_sleep_current = PM_SUSPEND_TO_IDLE;
	ret = mt6877_lpm_configure_firmware(dev);
	if (ret) {
		if (ret != -EPROBE_DEFER)
			dev_warn(dev, "SPM configuration failed (%d), WFI only\n",
				 ret);
		return ret;
	}

	/* +0x668a84 creates this child. Give it data before device_add so
	 * a deferred probe also works after the idle driver has registered.
	 */
	child = platform_device_register_data(dev, "mtk_cpuidle_pm",
					     PLATFORM_DEVID_NONE,
					     &mt6877_idle_pm,
					     sizeof(mt6877_idle_pm));
	if (IS_ERR(child))
		return PTR_ERR(child);
	ret = device_init_wakeup(&child->dev, true);
	if (ret) {
		platform_device_unregister(child);
		return ret;
	}

	mutex_lock(&start_lock);
	platform_ready = true;
	if (late_init_done)
		schedule_delayed_work(&lpm_wait, 0);
	mutex_unlock(&start_lock);
	return 0;
}

static const struct of_device_id mt6877_lp_match[] = {
	{ .compatible = "mediatek,mtk-lpm" },
	{}
};

static struct platform_driver mt6877_lp_driver = {
	.probe = mt6877_lpm_probe,
	.driver = {
		.name = "mtk_lpm_driver",
		.of_match_table = mt6877_lp_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(mt6877_lp_driver);

static int __init mt6877_lpm_late_init(void)
{
	mutex_lock(&start_lock);
	late_init_done = true;
	if (platform_ready)
		schedule_delayed_work(&lpm_wait, 0);
	mutex_unlock(&start_lock);
	return 0;
}
late_initcall_sync(mt6877_lpm_late_init);

MODULE_DESCRIPTION("MediaTek MT6877 CPU PM and idle readiness");
MODULE_LICENSE("GPL v2");
