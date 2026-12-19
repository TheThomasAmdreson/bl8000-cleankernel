// SPDX-License-Identifier: GPL-2.0
/*
 * MT6359P AUXADC battery comparators in the mt-pmic child.
 * Image +0x84d634 (service), +0x84d7e0/+0x84db20 (bat_h/bat_l),
 * +0x8675fc (the two users registered on BL8000).
 */
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/limits.h>
#include <linux/mfd/mt6359p-lbat.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/regmap.h>

#include "mt6359p.h"

#define LBAT_ENABLE		0x1214
#define LBAT_CONFIG		0x1216
#define LBAT_HIGH		0x1218
#define LBAT_LOW		0x121a
#define LBAT_CODE_MASK		GENMASK(11, 0)

static BLOCKING_NOTIFIER_HEAD(lbat_primary);
static BLOCKING_NOTIFIER_HEAD(lbat_extended);

struct mt6359p_lbat_profile {
	unsigned int high;
	unsigned int low[2];
	struct blocking_notifier_head *notifiers;
};

static const struct mt6359p_lbat_profile mt6359p_lbat_profiles[] = {
	{ 3400, { 3250, 3100 }, &lbat_primary },
	{ 3550, { 3400, 1000 }, &lbat_extended },
};

struct mt6359p_lbat {
	struct device *dev;
	struct mt6359p_auxadc_bus *bus;
	enum mt6359p_lbat_level level[ARRAY_SIZE(mt6359p_lbat_profiles)];
	unsigned int fullscale;
	int high_irq;
	bool running;
	bool suspended;
};

struct mt6359p_lbat_target {
	int profile;
	unsigned int mv;
};

int mt6359p_lbat_register_notifier(struct notifier_block *nb, bool extended)
{
	return blocking_notifier_chain_register(extended ? &lbat_extended :
						&lbat_primary, nb);
}
EXPORT_SYMBOL_GPL(mt6359p_lbat_register_notifier);

int mt6359p_lbat_unregister_notifier(struct notifier_block *nb, bool extended)
{
	return blocking_notifier_chain_unregister(extended ? &lbat_extended :
						  &lbat_primary, nb);
}
EXPORT_SYMBOL_GPL(mt6359p_lbat_unregister_notifier);

/*
 * Equivalent to taking the first elements of the two sorted lists at
 * +0x84e104. Each user has a rising threshold after hitting either low
 * threshold. Reaching the second low leaves only the rising threshold.
 */
static struct mt6359p_lbat_target mt6359p_lbat_next(struct mt6359p_lbat *bat,
						    bool rising)
{
	struct mt6359p_lbat_target target = { .profile = -1 };
	const struct mt6359p_lbat_profile *profile;
	unsigned int i, mv;

	for (i = 0; i < ARRAY_SIZE(mt6359p_lbat_profiles); i++) {
		profile = &mt6359p_lbat_profiles[i];
		if (rising) {
			if (bat->level[i] == MT6359P_LBAT_NORMAL)
				continue;
			mv = profile->high;
		} else {
			if (bat->level[i] == MT6359P_LBAT_LOW2)
				continue;
			mv = profile->low[bat->level[i]];
		}
		if (!target.mv || (rising ? mv < target.mv : mv > target.mv)) {
			target.profile = i;
			target.mv = mv;
		}
	}
	return target;
}

static int mt6359p_lbat_threshold(struct mt6359p_lbat *bat, bool rising,
				   unsigned int mv)
{
	unsigned int code;

	if (!mv)
		return 0;
	code = (mv << 12) / bat->fullscale;
	if (code > LBAT_CODE_MASK)
		return -ERANGE;
	return regmap_update_bits(bat->bus->map, rising ? LBAT_HIGH : LBAT_LOW,
				  LBAT_CODE_MASK, code);
}

static int mt6359p_lbat_gate(struct mt6359p_lbat *bat, bool rising, bool on)
{
	unsigned int reg = rising ? LBAT_HIGH : LBAT_LOW;
	int ret, second;

	ret = regmap_update_bits(bat->bus->map, reg, BIT(13), on ? BIT(13) : 0);
	if (ret && on)
		return ret;
	second = regmap_update_bits(bat->bus->map, reg, BIT(12),
				     on ? BIT(12) : 0);
	return ret ?: second;
}

static int mt6359p_lbat_disable(struct mt6359p_lbat *bat)
{
	int ret, high, low;

	ret = regmap_update_bits(bat->bus->map, LBAT_ENABLE, BIT(0), 0);
	high = mt6359p_lbat_gate(bat, true, false);
	low = mt6359p_lbat_gate(bat, false, false);
	bat->running = false;
	return ret ?: high ?: low;
}

static int mt6359p_lbat_enable(struct mt6359p_lbat *bat, bool high, bool low)
{
	int ret;

	if (high) {
		ret = mt6359p_lbat_gate(bat, true, true);
		if (ret)
			return ret;
	}
	if (low) {
		ret = mt6359p_lbat_gate(bat, false, true);
		if (ret)
			return ret;
	}
	ret = regmap_update_bits(bat->bus->map, LBAT_ENABLE, BIT(0), BIT(0));
	if (!ret)
		bat->running = true;
	return ret;
}

static int mt6359p_lbat_rearm(struct mt6359p_lbat *bat, bool rising,
			       unsigned int previous_opposite)
{
	unsigned int opposite = mt6359p_lbat_next(bat, !rising).mv;
	unsigned int next = mt6359p_lbat_next(bat, rising).mv;
	int ret;

	/* On recovery the same profile can move from low[1] to low[0]. */
	if (opposite != previous_opposite) {
		ret = mt6359p_lbat_threshold(bat, !rising, opposite);
		if (ret)
			return ret;
	}
	ret = mt6359p_lbat_threshold(bat, rising, next);
	if (ret)
		return ret;
	ret = mt6359p_lbat_disable(bat);
	if (ret)
		return ret;
	udelay(200);
	return mt6359p_lbat_enable(bat, rising ? next : opposite,
				   rising ? opposite : next);
}

static int mt6359p_lbat_restore(struct mt6359p_lbat *bat)
{
	bool high = mt6359p_lbat_next(bat, true).mv;
	bool low = mt6359p_lbat_next(bat, false).mv;
	int ret;

	ret = mt6359p_lbat_enable(bat, high, low);
	if (ret)
		mt6359p_lbat_disable(bat);
	return ret;
}

static irqreturn_t mt6359p_lbat_irq(int irq, void *data)
{
	struct mt6359p_lbat *bat = data;
	bool rising = irq == bat->high_irq;
	enum mt6359p_lbat_level level;
	unsigned int previous_opposite;
	int selected, ret;

	mutex_lock(&bat->bus->lock);
	if (!bat->running) {
		mutex_unlock(&bat->bus->lock);
		return IRQ_NONE;
	}
	selected = mt6359p_lbat_next(bat, rising).profile;
	if (selected < 0) {
		ret = mt6359p_lbat_gate(bat, rising, false);
		if (ret)
			dev_err_ratelimited(bat->dev, "LBAT gate failed: %d\n", ret);
		mutex_unlock(&bat->bus->lock);
		return IRQ_NONE;
	}

	previous_opposite = mt6359p_lbat_next(bat, !rising).mv;
	level = rising ? MT6359P_LBAT_NORMAL : bat->level[selected] + 1;
	bat->level[selected] = level;
	ret = mt6359p_lbat_rearm(bat, rising, previous_opposite);
	if (ret) {
		mt6359p_lbat_disable(bat);
		dev_err_ratelimited(bat->dev, "LBAT rearm failed: %d\n", ret);
	}
	mutex_unlock(&bat->bus->lock);

	dev_notice_ratelimited(bat->dev, "LBAT profile %d level %d\n",
			       selected, level);
	blocking_notifier_call_chain(mt6359p_lbat_profiles[selected].notifiers,
				     level, NULL);
	return IRQ_HANDLED;
}

/*
 * pmic_mt_suspend/resume (+0x84b980/+0x84b9c4) handle LBAT first
 * in both directions. AUXADC sleep also works if IRQ setup failed.
 */
static int __maybe_unused mt6359p_sensors_suspend(struct device *dev)
{
	struct mt6359p_auxadc_bus *bus = mt6359p_auxadc_get_bus(dev->parent);
	struct mt6359p_lbat *bat = dev_get_drvdata(dev);
	int ret;

	if (!bus)
		return -ENODEV;
	mutex_lock(&bus->lock);
	if (bat && bat->running) {
		ret = mt6359p_lbat_disable(bat);
		bat->suspended = true;
		if (ret)
			goto restore;
	}
	ret = regmap_update_bits(bus->map, MT6359P_AUXADC_CTRL,
				 MT6359P_AUXADC_SLEEP, MT6359P_AUXADC_SLEEP);
	if (!ret) {
		bus->suspended = true;
		bus->bat_temp_mv = 0;
		goto out;
	}
	/* A failed IPI acknowledgement does not prove the write was lost. */
	bus->suspended = !!regmap_update_bits(bus->map, MT6359P_AUXADC_CTRL,
					      MT6359P_AUXADC_SLEEP, 0);
	if (bus->suspended)
		dev_err(dev, "cannot restore AUXADC after suspend error\n");
restore:
	if (bat && bat->suspended) {
		bat->suspended = false;
		if (mt6359p_lbat_restore(bat))
			dev_err(dev, "cannot restore LBAT after suspend error\n");
	}
out:
	mutex_unlock(&bus->lock);
	return ret;
}

static int __maybe_unused mt6359p_sensors_resume(struct device *dev)
{
	struct mt6359p_auxadc_bus *bus = mt6359p_auxadc_get_bus(dev->parent);
	struct mt6359p_lbat *bat = dev_get_drvdata(dev);
	int ret = 0, wake;

	if (!bus)
		return -ENODEV;
	mutex_lock(&bus->lock);
	if (bat && bat->suspended) {
		bat->suspended = false;
		ret = mt6359p_lbat_restore(bat);
	}
	wake = regmap_update_bits(bus->map, MT6359P_AUXADC_CTRL,
				  MT6359P_AUXADC_SLEEP, 0);
	bus->suspended = !!wake;
	mutex_unlock(&bus->lock);
	return wake ?: ret;
}

const struct dev_pm_ops mt6359p_sensors_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(mt6359p_sensors_suspend, mt6359p_sensors_resume)
};

static void mt6359p_lbat_stop(void *data)
{
	struct mt6359p_lbat *bat = data;

	mutex_lock(&bat->bus->lock);
	mt6359p_lbat_disable(bat);
	mutex_unlock(&bat->bus->lock);
}

static int mt6359p_lbat_scale(struct mt6359p_lbat *bat)
{
	struct device_node *adc, *channel;
	u32 ratio[2], id;
	unsigned int i;
	int ret;

	adc = of_get_child_by_name(bat->dev->parent->of_node, "mt635x-auxadc");
	if (!of_device_is_available(adc) ||
	    !of_device_is_compatible(adc, "mediatek,mt6359-auxadc")) {
		of_node_put(adc);
		return -ENODEV;
	}
	channel = of_get_child_by_name(adc, "batadc");
	of_node_put(adc);
	if (!of_device_is_available(channel)) {
		of_node_put(channel);
		return -ENODEV;
	}
	ret = of_property_read_u32(channel, "channel", &id);
	if (!ret)
		ret = of_property_read_u32_array(channel, "resistance-ratio",
						 ratio, 2);
	of_node_put(channel);
	if (ret)
		return ret;
	if (id != MT6359P_ADC_BATADC || !ratio[0] || !ratio[1] ||
	    ratio[0] > U8_MAX || ratio[1] > U8_MAX)
		return -EINVAL;
	bat->fullscale = MT6359P_ADC_REF_MV * ratio[0] / ratio[1];
	for (i = 0; i < ARRAY_SIZE(mt6359p_lbat_profiles); i++)
		if (bat->fullscale <= mt6359p_lbat_profiles[i].high)
			return -ERANGE;
	return 0;
}

static int mt6359p_lbat_setup(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6359p_lbat *bat;
	struct regmap *map;
	int ret, low_irq;

	bat = devm_kzalloc(dev, sizeof(*bat), GFP_KERNEL);
	if (!bat)
		return -ENOMEM;
	bat->dev = dev;
	bat->bus = mt6359p_auxadc_get_bus(dev->parent);
	if (!bat->bus)
		return -ENODEV;
	ret = mt6359p_lbat_scale(bat);
	if (ret)
		return ret;
	bat->high_irq = platform_get_irq_byname(pdev, "bat_h");
	if (bat->high_irq < 0)
		return bat->high_irq;
	low_irq = platform_get_irq_byname(pdev, "bat_l");
	if (low_irq < 0)
		return low_irq;
	if (low_irq == bat->high_irq)
		return -EINVAL;

	map = bat->bus->map;
	mutex_lock(&bat->bus->lock);
	ret = regmap_update_bits(map, LBAT_CONFIG, GENMASK(3, 2), 3 << 2);
	if (!ret)
		ret = regmap_update_bits(map, LBAT_CONFIG, GENMASK(5, 4), 0);
	if (!ret)
		ret = regmap_update_bits(map, LBAT_CONFIG, GENMASK(1, 0), 0);
	mutex_unlock(&bat->bus->lock);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, bat->high_irq, NULL,
					mt6359p_lbat_irq, 0, "bat_h", bat);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, low_irq, NULL, mt6359p_lbat_irq,
					0, "bat_l", bat);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, mt6359p_lbat_stop, bat);
	if (ret)
		return ret;

	/* +0x84d4e4: only the first registration enables the block. */
	mutex_lock(&bat->bus->lock);
	ret = mt6359p_lbat_threshold(bat, false,
				     mt6359p_lbat_profiles[0].low[0]);
	if (!ret)
		ret = mt6359p_lbat_enable(bat, false, true);
	if (!ret)
		ret = mt6359p_lbat_threshold(bat, false,
					    mt6359p_lbat_next(bat, false).mv);
	if (ret)
		bat->running = false;
	mutex_unlock(&bat->bus->lock);
	if (!ret)
		platform_set_drvdata(pdev, bat);
	return ret;
}

int mt6359p_lbat_init(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	void *group;
	int ret;

	/* The power keys on this same device must survive an LBAT failure. */
	group = devres_open_group(dev, NULL, GFP_KERNEL);
	if (!group)
		return -ENOMEM;
	ret = mt6359p_lbat_setup(pdev);
	if (ret)
		devres_release_group(dev, group);
	else
		devres_remove_group(dev, group);
	return ret;
}
