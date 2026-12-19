// SPDX-License-Identifier: GPL-2.0
/* Hardware overtemperature handling and MT6359P oscillator shutdown. */
#include <linux/interrupt.h>
#include <linux/mfd/mt6359p-rtc.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/regmap.h>
#include <linux/sched/clock.h>

#define MT6359P_OT_LATCH		0x0a0e
#define MT6359P_EOSC_CTRL		0x0518
#define MT6359P_RTC_EOSC		0x2c

struct mt6359p_ot {
	struct mutex lock;
	struct regmap *map;
	struct device *dev;
	int irq[2];
};

/* ot_int_handler, Image +0xb85be4. Source order follows interrupts-extended. */
static irqreturn_t mt6359p_ot_irq(int irq, void *data)
{
	struct mt6359p_ot *ot = data;
	unsigned int bit = (irq == ot->irq[0]) ? BIT(0) : BIT(1);
	int ret;

	ret = regmap_update_bits(ot->map, MT6359P_OT_LATCH, bit, bit);
	if (ret)
		dev_err(ot->dev, "failed to latch thermal IRQ %d: %d\n", irq, ret);
	if (mutex_trylock(&ot->lock)) {
		dev_emerg(ot->dev, "PMIC overtemperature on IRQ %d\n", irq);
		kernel_power_off();
		mutex_unlock(&ot->lock);
	}
	return IRQ_HANDLED;
}

static int mt6359p_ot_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6359p_ot *ot;
	unsigned int i;
	int ret;

	ot = devm_kzalloc(dev, sizeof(*ot), GFP_KERNEL);
	if (!ot)
		return -ENOMEM;
	ot->map = dev_get_regmap(dev->parent, NULL);
	if (!ot->map)
		return -EPROBE_DEFER;
	ot->dev = dev;
	mutex_init(&ot->lock);

	ret = platform_irq_count(pdev);
	if (ret < 0)
		return ret;
	if (ret != ARRAY_SIZE(ot->irq))
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(ot->irq); i++) {
		ot->irq[i] = platform_get_irq(pdev, i);
		if (ot->irq[i] < 0)
			return ot->irq[i];
		ret = devm_request_threaded_irq(dev, ot->irq[i], NULL,
						mt6359p_ot_irq, 0,
						"PMIC_OT", ot);
		if (ret)
			return ret;
	}
	return 0;
}

struct mt6359p_rtc_misc {
	struct regmap *map;
	struct mt6359p_rtc_bus *bus;
	u32 base;
};

int mt6359p_rtc_trigger(struct mt6359p_rtc_bus *bus, u32 base)
{
	unsigned int val;
	u64 start;
	int ret;

	lockdep_assert_held(&bus->lock);
	ret = regmap_write(bus->map, base + MT6359P_RTC_WRTGR, 1);
	if (ret)
		return ret;
	start = sched_clock();
	do {
		ret = regmap_read(bus->map, base + MT6359P_RTC_BBPU, &val);
		if (ret)
			return ret;
		if (!(val & BIT(6)))
			return 0;
		cpu_relax();
	} while (sched_clock() - start <= MT6359P_RTC_TIMEOUT_NS);
	return -ETIMEDOUT;
}

static int mt6359p_misc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6359p_rtc_misc *rtc;
	int ret;

	rtc = devm_kzalloc(dev, sizeof(*rtc), GFP_KERNEL);
	if (!rtc)
		return -ENOMEM;
	rtc->map = dev_get_regmap(dev->parent, NULL);
	rtc->bus = mt6359p_rtc_get_bus(dev->parent);
	if (!rtc->map || !rtc->bus)
		return -EPROBE_DEFER;
	ret = of_property_read_u32(dev->of_node, "base", &rtc->base);
	if (ret)
		return ret;
	if (rtc->base != MT6359P_RTC_BASE)
		return -EINVAL;

	platform_set_drvdata(pdev, rtc);
	return 0;
}

/* mt6359p_cdata selects mtk_rtc_enable_k_eosc_revised, Image +0xb873c8. */
static void mt6359p_misc_shutdown(struct platform_device *pdev)
{
	struct mt6359p_rtc_misc *rtc = platform_get_drvdata(pdev);
	int ret;

	ret = regmap_update_bits(rtc->map, MT6359P_EOSC_CTRL, BIT(2), BIT(2));
	if (ret)
		dev_err(&pdev->dev, "EOSC clock update failed: %d\n", ret);
	mutex_lock(&rtc->bus->lock);
	ret = regmap_update_bits(rtc->bus->map, rtc->base + MT6359P_RTC_EOSC,
				 BIT(10), BIT(10));
	if (!ret)
		ret = mt6359p_rtc_trigger(rtc->bus, rtc->base);
	mutex_unlock(&rtc->bus->lock);
	if (ret)
		dev_err(&pdev->dev, "RTC EOSC write failed: %d\n", ret);
}

static const struct of_device_id mt6359p_ot_match[] = {
	{ .compatible = "mediatek,mt635x-ot-debug" },
	{ }
};

static struct platform_driver mt6359p_ot_driver = {
	.driver = {
		.name = "mt635x-ot-debug",
		.of_match_table = mt6359p_ot_match,
		.suppress_bind_attrs = true,
	},
	.probe = mt6359p_ot_probe,
};

static const struct of_device_id mt6359p_misc_match[] = {
	{ .compatible = "mediatek,mt6359p-misc" },
	{ }
};

static struct platform_driver mt6359p_misc_driver = {
	.driver = {
		.name = "mt6359p-misc",
		.of_match_table = mt6359p_misc_match,
		.suppress_bind_attrs = true,
	},
	.probe = mt6359p_misc_probe,
	.shutdown = mt6359p_misc_shutdown,
};

static struct platform_driver * const mt6359p_protection[] = {
	&mt6359p_ot_driver,
	&mt6359p_misc_driver,
};

static int __init mt6359p_protect_init(void)
{
	return platform_register_drivers(mt6359p_protection,
					 ARRAY_SIZE(mt6359p_protection));
}
device_initcall(mt6359p_protect_init);

MODULE_DESCRIPTION("MT6359P and MT6315 overtemperature and shutdown");
MODULE_LICENSE("GPL v2");
