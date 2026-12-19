// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek MT6877 CPU idle, BL8000 Image +0x1bff2c0 and +0xdaf6dc.
 * Each CPU has its own driver because the two clusters have different
 * minimum residencies for CPU-off and cluster-off.
 */
#include <linux/cpu.h>
#include <linux/cpu_pm.h>
#include <linux/cpuidle.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/soc/mediatek/mt6877-lpm.h>
#include <linux/suspend.h>

#include <asm/cpuidle.h>

#include "dt_idle_states.h"

#define MT6877_S2IDLE	4

struct mt6877_idle {
	struct cpuidle_driver driver;
	cpumask_t mask;
	u32 param[MT6877_S2IDLE + 1];
};

static bool (*mt6877_idle_allowed)(unsigned int cpu);

static int mt6877_idle_pm_probe(struct platform_device *pdev)
{
	const struct mt6877_cpuidle_pm *pm = dev_get_platdata(&pdev->dev);

	if (!pm || !pm->idle_allowed)
		return -ENODATA;
	WRITE_ONCE(mt6877_idle_allowed, pm->idle_allowed);
	return 0;
}

static int mt6877_idle_pm_remove(struct platform_device *pdev)
{
	WRITE_ONCE(mt6877_idle_allowed, NULL);
	return 0;
}

static struct platform_driver mt6877_idle_pm_driver = {
	.probe = mt6877_idle_pm_probe,
	.remove = mt6877_idle_pm_remove,
	.driver = {
		.name = "mtk_cpuidle_pm",
		.suppress_bind_attrs = true,
	},
};

static int mt6877_wfi(struct cpuidle_device *dev, struct cpuidle_driver *drv,
		      int index)
{
	cpu_do_idle();
	return 0;
}

static int mt6877_idle_enter(struct cpuidle_device *dev,
			     struct cpuidle_driver *drv, int index)
{
	struct mt6877_idle *idle = container_of(drv, struct mt6877_idle, driver);
	bool (*allowed)(unsigned int) = READ_ONCE(mt6877_idle_allowed);
	int ret;

	if (!allowed || index < 1 || index >= MT6877_S2IDLE ||
	    idle_should_enter_s2idle() || !allowed(dev->cpu))
		return mt6877_wfi(dev, drv, 0);

	ret = cpu_pm_enter();
	if (!ret) {
		/* Image +0xddaa50 translates index-1 in the PSCI backend.
		 * Android Common 4.19.191 expects the raw power state here.
		 */
		ret = arm_cpuidle_suspend(idle->param[index]);
		cpu_pm_exit();
	}
	return ret ? -1 : index;
}

static const struct cpuidle_driver mt6877_idle_template __initconst = {
	.name = "mtk_cpuidle",
	.owner = THIS_MODULE,
	.state_count = 1,
	.safe_state_index = 0,
	.states[0] = {
		.name = "wfi",
		.desc = "wfi",
		.exit_latency = 1,
		.target_residency = 1,
		.power_usage = -1,
		.enter = mt6877_wfi,
	},
};

static const struct of_device_id mt6877_idle_match[] __initconst = {
	{ .compatible = "mediatek,idle-state", .data = mt6877_idle_enter },
	{}
};

static int __init mt6877_idle_params(struct mt6877_idle *idle, int cpu)
{
	static const u32 power_state[] = {
		0, 0x00010001, 0x01010001, 0x01010002, 0x01010100,
	};
	struct cpuidle_driver *drv = &idle->driver;
	struct device_node *np, *state;
	int i, ret = 0;

	if (drv->state_count != ARRAY_SIZE(power_state))
		return -EINVAL;
	np = of_cpu_device_node_get(cpu);
	if (!np)
		return -ENODEV;

	for (i = 1; i < drv->state_count; i++) {
		/* dt_init_idle_driver assigns the int-returning enter callback
		 * to enter_s2idle as well. That signature is not valid for CFI.
		 * Only normal idle is supported here.
		 */
		drv->states[i].enter_s2idle = NULL;
		state = of_parse_phandle(np, "cpu-idle-states", i - 1);
		if (!state) {
			ret = -EINVAL;
			break;
		}
		ret = of_property_read_u32(state, "arm,psci-suspend-param",
					   &idle->param[i]);
		of_node_put(state);
		if (ret || idle->param[i] != power_state[i] ||
		    !(drv->states[i].flags & CPUIDLE_FLAG_TIMER_STOP)) {
			ret = -EINVAL;
			break;
		}
	}
	of_node_put(np);

	/* +0x1bef2dc disables the suspend model after registering it.
	 * The full system-suspend path is separate from runtime idle.
	 */
	if (strcmp(drv->states[MT6877_S2IDLE].name, "s2idle"))
		return -EINVAL;
	drv->states[MT6877_S2IDLE].disabled = true;
	return ret;
}

static int __init mt6877_idle_init(void)
{
	static struct mt6877_idle *registered[NR_CPUS] __initdata;
	struct mt6877_idle *idle;
	unsigned int cpu;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return 0;
	ret = platform_driver_register(&mt6877_idle_pm_driver);
	if (ret)
		return ret;

	for_each_possible_cpu(cpu) {
		idle = kzalloc(sizeof(*idle), GFP_KERNEL);
		if (!idle) {
			ret = -ENOMEM;
			goto fail;
		}
		idle->driver = mt6877_idle_template;
		cpumask_set_cpu(cpu, &idle->mask);
		idle->driver.cpumask = &idle->mask;
		ret = dt_init_idle_driver(&idle->driver, mt6877_idle_match, 1);
		if (ret <= 0) {
			ret = ret ? ret : -ENODEV;
			goto fail;
		}
		ret = mt6877_idle_params(idle, cpu);
		if (ret)
			goto fail;
		ret = arm_cpuidle_init(cpu);
		if (ret)
			goto fail;
		ret = cpuidle_register(&idle->driver, NULL);
		if (ret)
			goto fail;
		registered[cpu] = idle;
	}
	return 0;

fail:
	pr_err("mtk_cpuidle: CPU%u setup failed (%d), using WFI\n", cpu, ret);
	kfree(idle);
	while (cpu) {
		idle = registered[--cpu];
		if (idle) {
			cpuidle_unregister(&idle->driver);
			kfree(idle);
		}
	}
	platform_driver_unregister(&mt6877_idle_pm_driver);
	return ret;
}
device_initcall_sync(mt6877_idle_init);

MODULE_DESCRIPTION("MediaTek MT6877 PSCI CPU idle");
MODULE_LICENSE("GPL v2");
