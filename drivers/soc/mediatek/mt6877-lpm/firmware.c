// SPDX-License-Identifier: GPL-2.0
/* SPM firmware configuration, BL8000 Image +0x1bedfb0..+0x1bee6a8. */
#include <linux/arm-smccc.h>
#include <linux/device.h>
#include <linux/irq.h>
#include <linux/list.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/slab.h>

#include "lpm.h"

#define MT6877_SIP_LPM		0xc2000507U
#define SPM_IRQ_COUNT		0xda000002U
#define SPM_IRQ_ENTRY		0xda000003U
#define SPM_IRQ_DONE		0xda000004U
#define SPM_RESOURCE		0xda010011U
#define SPM_CONSTRAINT		0xda010012U
#define LPM_IRQ_COUNT		0xda030001U
#define LPM_IRQ_COMMIT		0xda030002U
#define LPM_IRQ_NUMBER		0xda030003U
#define LPM_IRQ_CATEGORY	0xda030004U
#define LPM_IRQ_WAKE		0xda030005U

struct mt6877_wake_irq {
	struct list_head list;
	u32 hwirq;
	u32 category;
	u32 wake;
};

static bool mt6877_lpm_call(u32 command, u32 x2, u32 x3, u32 x4)
{
	struct arm_smccc_res res;

	arm_smccc_smc(MT6877_SIP_LPM, command, x2, x3, x4, 0, 0, 0, &res);
	return (s32)res.a0 >= 0;
}

/* Each tuple is (reapply trigger, interrupt index, category, wake mask).
 * Keep the GIC's existing Linux mapping. Only the hardware IRQ number
 * goes to the secure firmware.
 */
static int mt6877_collect_irqs(struct device *dev, struct device_node *node,
			       struct list_head *list)
{
	struct device_node *target;
	struct mt6877_wake_irq *entry;
	const __be32 *cells;
	struct irq_data *data;
	int len, irq, count = 0, ret = 0;
	u32 index;

	cells = of_get_property(node, "value", &len);
	if (!cells || len <= 0 || len % (4 * sizeof(*cells)))
		return -EINVAL;
	target = of_parse_phandle(node, "target", 0);
	if (!target)
		return -EINVAL;
	while (len) {
		index = be32_to_cpu(cells[1]);
		irq = of_irq_get(target, index);
		if (irq == -EPROBE_DEFER) {
			ret = irq;
			break;
		}
		if (irq <= 0) {
			/* In factory.dts level_cam2 names index 1, but the
			 * target has a single interrupt. +0x1bee16c skips it.
			 */
			dev_warn(dev, "skip %pOF IRQ index %u (%d)\n",
				 target, index, irq);
			goto next;
		}
		data = irq_get_irq_data(irq);
		if (!data || irqd_to_hwirq(data) > U32_MAX) {
			ret = -EINVAL;
			break;
		}
		if (be32_to_cpu(cells[0])) {
			ret = irq_set_irq_type(irq, irqd_get_trigger_type(data));
			if (ret)
				break;
		}
		entry = kzalloc(sizeof(*entry), GFP_KERNEL);
		if (!entry) {
			ret = -ENOMEM;
			break;
		}
		entry->hwirq = irqd_to_hwirq(data);
		entry->category = be32_to_cpu(cells[2]);
		entry->wake = be32_to_cpu(cells[3]);
		/* list_add at +0x1bee1a4 reverses the DT order. */
		list_add(&entry->list, list);
		count++;
next:
		cells += 4;
		len -= 4 * sizeof(*cells);
	}
	of_node_put(target);
	return ret ? ret : count;
}

static int mt6877_lpm_irqs(struct device *dev)
{
	struct device_node *node;
	struct mt6877_wake_irq *entry, *next;
	LIST_HEAD(list);
	bool spm, lpm;
	int ret = 0, i, count = 0;

	for (i = 0; ; i++) {
		node = of_parse_phandle(dev->of_node, "irq-remain", i);
		if (!node)
			break;
		ret = mt6877_collect_irqs(dev, node, &list);
		of_node_put(node);
		if (ret < 0)
			goto out;
		count += ret;
	}
	if (!count) {
		ret = -ENODEV;
		goto out;
	}

	/* Both encodings are sent by the Image. Complete the sequence even
	 * if the firmware does not implement one of the two command sets.
	 */
	spm = mt6877_lpm_call(SPM_IRQ_COUNT, count, 0, 0);
	lpm = mt6877_lpm_call(LPM_IRQ_COUNT, 1, count, 0);
	list_for_each_entry(entry, &list, list) {
		spm &= mt6877_lpm_call(SPM_IRQ_ENTRY, entry->hwirq,
					entry->category, entry->wake);
		lpm &= mt6877_lpm_call(LPM_IRQ_NUMBER, 1, entry->hwirq, 0);
		lpm &= mt6877_lpm_call(LPM_IRQ_CATEGORY, 1, entry->category, 0);
		lpm &= mt6877_lpm_call(LPM_IRQ_WAKE, 1, entry->wake, 0);
		lpm &= mt6877_lpm_call(LPM_IRQ_COMMIT, 8, 0, 0);
	}
	spm &= mt6877_lpm_call(SPM_IRQ_DONE, 0, 0, 0);
	lpm &= mt6877_lpm_call(LPM_IRQ_COMMIT, 32, 0, 0);
	ret = spm || lpm ? 0 : -EIO;
out:
	list_for_each_entry_safe(entry, next, &list, list) {
		list_del(&entry->list);
		kfree(entry);
	}
	return ret;
}

static int mt6877_lpm_resources(struct device *dev, const char *name,
				bool constraint)
{
	struct device_node *np;
	int i, ret;
	u32 id, value;
	bool ok = true;

	for (i = 0; ; i++) {
		np = of_parse_phandle(dev->of_node, name, i);
		if (!np)
			break;
		ret = of_property_read_u32(np, "id", &id);
		if (!ret)
			ret = of_property_read_u32(np, "value", &value);
		of_node_put(np);
		if (ret)
			return ret;
		if (constraint)
			ok &= mt6877_lpm_call(SPM_CONSTRAINT, value ? 1 : 2,
					      id, 0);
		else
			ok &= mt6877_lpm_call(SPM_RESOURCE, 1, id, value);
	}
	if (!i)
		return -EINVAL;
	return ok ? 0 : -EIO;
}

int mt6877_lpm_configure_firmware(struct device *dev)
{
	int ret;

	ret = mt6877_lpm_irqs(dev);
	if (ret)
		return ret;
	ret = mt6877_lpm_resources(dev, "resource-ctrl", false);
	if (ret)
		return ret;
	return mt6877_lpm_resources(dev, "constraints", true);
}
