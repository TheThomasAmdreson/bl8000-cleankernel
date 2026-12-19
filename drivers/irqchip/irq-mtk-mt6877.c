// SPDX-License-Identifier: GPL-2.0
/*
 * MT6877 GICv3 interrupt scheduler. Image +0xb679a4..+0xb67cb0.
 * MCUCFG[0xaa88] holds one preference bit per logical CPU.
 */
#include <linux/cpu.h>
#include <linux/cpu_pm.h>
#include <linux/cpuhotplug.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/of_address.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>

#include "irq-mtk-mt6877.h"

#define MT6877_IRQ_PREFERENCE	0xaa88
#define MT6877_CPUS		8

static void __iomem *mt6877_preference __ro_after_init;
static DEFINE_RAW_SPINLOCK(mt6877_domain_lock);

static int mt6877_gic_cpu_update(unsigned int cpu, bool add)
{
	unsigned long flags;
	u32 value;

	if (cpu >= MT6877_CPUS)
		return -EINVAL;

	raw_spin_lock_irqsave(&mt6877_domain_lock, flags);
	value = readl(mt6877_preference);
	if (add)
		value |= BIT(cpu);
	else
		value &= ~BIT(cpu);
	writel(value, mt6877_preference);
	raw_spin_unlock_irqrestore(&mt6877_domain_lock, flags);
	return 0;
}

static int mt6877_gic_cpu_online(unsigned int cpu)
{
	return mt6877_gic_cpu_update(cpu, true);
}

static int mt6877_gic_cpu_offline(unsigned int cpu)
{
	return mt6877_gic_cpu_update(cpu, false);
}

static int mt6877_gic_cpu_pm(struct notifier_block *nb, unsigned long event,
			      void *unused)
{
	switch (event) {
	case CPU_PM_ENTER:
		mt6877_gic_cpu_offline(smp_processor_id());
		break;
	case CPU_PM_ENTER_FAILED:
	case CPU_PM_EXIT:
		mt6877_gic_cpu_online(smp_processor_id());
		break;
	default:
		return NOTIFY_DONE;
	}
	return NOTIFY_OK;
}

static struct notifier_block mt6877_gic_pm_notifier = {
	.notifier_call = mt6877_gic_cpu_pm,
};

bool __init mt6877_gic_prepare(struct device_node *node)
{
	struct device_node *mcucfg;
	struct resource res;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877") ||
	    !of_device_is_compatible(node, "arm,gic-v3"))
		return false;

	/* Verify both GIC frames and the eight-bit MCUCFG layout before
	 * selecting the MT6877 policy. Other machines keep generic routing.
	 */
	if (nr_cpu_ids > MT6877_CPUS ||
	    of_address_to_resource(node, 0, &res) ||
	    resource_size(&res) < SZ_64K ||
	    of_address_to_resource(node, 1, &res) ||
	    resource_size(&res) < SZ_128K * num_possible_cpus())
		goto unavailable;

	mcucfg = of_find_compatible_node(NULL, NULL, "mediatek,mcucfg");
	if (!mcucfg)
		goto unavailable;
	ret = of_device_is_available(mcucfg) ?
	      of_address_to_resource(mcucfg, 0, &res) : -ENODEV;
	of_node_put(mcucfg);
	if (ret || resource_size(&res) < MT6877_IRQ_PREFERENCE + sizeof(u32))
		goto unavailable;

	mt6877_preference = ioremap(res.start + MT6877_IRQ_PREFERENCE,
				     sizeof(u32));
	if (mt6877_preference)
		return true;
unavailable:
	pr_warn("MT6877: no usable GIC preference register, using direct SPI routing\n");
	return false;
}

void __init mt6877_gic_cancel(void)
{
	if (mt6877_preference)
		iounmap(mt6877_preference);
	mt6877_preference = NULL;
}

int __init mt6877_gic_register(void)
{
	int ret;

	ret = cpu_pm_register_notifier(&mt6877_gic_pm_notifier);
	if (ret)
		return ret;

	/* Factory __cpuhp_setup_state has invoke=false. In particular the
	 * boot CPU's firmware preference is not rewritten on registration.
	 */
	ret = cpuhp_setup_state_nocalls(CPUHP_AP_ONLINE_DYN,
					"irq_sw_mode:online",
					mt6877_gic_cpu_online,
					mt6877_gic_cpu_offline);
	if (ret < 0) {
		cpu_pm_unregister_notifier(&mt6877_gic_pm_notifier);
		return ret;
	}

	return 0;
}
