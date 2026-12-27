// SPDX-License-Identifier: GPL-2.0
/* MT6315 SPMI buck regulators and interrupt controllers on MT6877. */
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/module.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/spmi.h>
#include <linux/soc/mediatek/mt6877-md-power.h>

#include "mt6877-regulator.h"

#define MT6315_CHIP_ID			0x00b
#define MT6315_PWR_OFF			0x139
#define MT6315_IRQ_ENABLE		0x187
#define MT6315_IRQ_STATUS		0x18d
#define MT6315_IRQ_COUNT		8
#define MT6315_VDIG18			0x196
#define MT6315_PWR_KEY			0x39f
#define MT6315_VDIG_KEY			0x3a8
#define MT6315_BUCK_ENABLE		0x1440
#define MT6315_BUCK_LP			0x1443
#define MT6315_BUCK_PWM			0x16b1

struct mt6315_variant {
	u8 usid;
	struct mt6877_regulator regs[3];
};

struct mt6315 {
	struct device *dev;
	struct regmap *map;
	struct irq_domain *domain;
	struct mutex irq_lock;
	int irq;
	u8 enabled;
	u8 last;
	unsigned int boot_vmodem;
	unsigned int boot_vsram_md;
#ifdef CONFIG_MTK_ECCCI_DRIVER
	struct regulator_dev *md1_vbuck1;
	struct regulator_dev *md1_vbuck4;
#endif
};

static const struct regulator_linear_range mt6315_range[] = {
	REGULATOR_LINEAR_RANGE(300000, 48, 191, 6250),
};

static const struct regulator_ops mt6315_ops = {
	.list_voltage = regulator_list_voltage_linear_range,
	.map_voltage = regulator_map_voltage_linear_range,
	.set_voltage_sel = regulator_set_voltage_sel_regmap,
	.get_voltage_sel = mt6877_get_voltage_sel,
	.set_voltage_time_sel = regulator_set_voltage_time_sel,
	.enable = regulator_enable_regmap,
	.disable = mt6877_reg_disable,
	.is_enabled = regulator_is_enabled_regmap,
	.get_status = mt6877_reg_status,
	.get_mode = mt6877_reg_get_mode,
	.set_mode = mt6877_reg_set_mode,
};

/* Image +0x1d0ecb8 and +0x1d0f578, stride 0x1c0. BUCK1 uses both PWM bits. */
#define MT6315_BUCK(_sid, _n, _id, _sel, _da, _en, _pwm, _ops)		\
	{ .desc = {							\
		.name = #_sid "_VBUCK" #_n, .of_match = #_sid "_vbuck" #_n, \
		.disable_requires_use_count = 1,			\
		.ops = &mt6315_ops, .type = REGULATOR_VOLTAGE,		\
		.owner = THIS_MODULE, .id = _id,				\
		.n_voltages = 192, .min_uV = 300000, .uV_step = 6250,	\
		.linear_min_sel = 48, .linear_ranges = mt6315_range,	\
		.n_linear_ranges = ARRAY_SIZE(mt6315_range),		\
		.vsel_reg = _sel, .vsel_mask = 0xff,			\
		.enable_reg = MT6315_BUCK_ENABLE, .enable_mask = _en,	\
	  },								\
	  .status = (_da) + 4, .da_vsel = _da,				\
	  .pwm = MT6315_BUCK_PWM, .pwm_mask = _pwm,			\
	  .lp = MT6315_BUCK_LP, .lp_mask = _en,				\
	  .valid_modes = 7, .valid_ops = _ops }

static const struct mt6315_variant mt6315_6 = {
	.usid = 6,
	.regs = {
		MT6315_BUCK(6, 1, 0, 0x1449, 0x1499, 1, 3, 0xd),
		MT6315_BUCK(6, 3, 1, 0x144d, 0x1599, 4, 4, 0xd),
		MT6315_BUCK(6, 4, 2, 0x144f, 0x1619, 8, 8, 0xd),
	},
};

static const struct mt6315_variant mt6315_3 = {
	.usid = 3,
	.regs = {
		MT6315_BUCK(3, 1, 0, 0x1449, 0x1499, 1, 3, 0x9),
		MT6315_BUCK(3, 3, 1, 0x144d, 0x1599, 4, 4, 0x9),
		MT6315_BUCK(3, 4, 2, 0x144f, 0x1619, 8, 8, 0x9),
	},
};

static void mt6315_irq_lock(struct irq_data *d)
{
	struct mt6315 *chip = irq_data_get_irq_chip_data(d);

	mutex_lock(&chip->irq_lock);
}

static void mt6315_irq_enable(struct irq_data *d)
{
	struct mt6315 *chip = irq_data_get_irq_chip_data(d);

	chip->enabled |= BIT(irqd_to_hwirq(d));
}

static void mt6315_irq_disable(struct irq_data *d)
{
	struct mt6315 *chip = irq_data_get_irq_chip_data(d);

	chip->enabled &= ~BIT(irqd_to_hwirq(d));
}

static int mt6315_irq_set_type(struct irq_data *d, unsigned int type)
{
	return IRQ_SET_MASK_OK;
}

static void mt6315_irq_sync_unlock(struct irq_data *d)
{
	struct mt6315 *chip = irq_data_get_irq_chip_data(d);
	unsigned int i, bit;
	int ret;

	for (i = 0; i < MT6315_IRQ_COUNT; i++) {
		bit = BIT(i);
		if (!((chip->enabled ^ chip->last) & bit))
			continue;

		ret = regmap_update_bits(chip->map, MT6315_IRQ_ENABLE,
					 bit, chip->enabled & bit);
		if (!ret)
			chip->last ^= bit;
		else
			dev_err_ratelimited(chip->dev, "IRQ mask bit %u: %d\n",
					    i, ret);
	}

	mutex_unlock(&chip->irq_lock);
}

static struct irq_chip mt6315_irq_chip = {
	.name = "mt6315-irq",
	.irq_bus_lock = mt6315_irq_lock,
	.irq_bus_sync_unlock = mt6315_irq_sync_unlock,
	.irq_enable = mt6315_irq_enable,
	.irq_disable = mt6315_irq_disable,
	.irq_set_type = mt6315_irq_set_type,
};

static int mt6315_irq_map(struct irq_domain *domain, unsigned int virq,
			   irq_hw_number_t id)
{
	if (id >= MT6315_IRQ_COUNT)
		return -EINVAL;
	irq_set_chip_data(virq, domain->host_data);
	irq_set_chip_and_handler(virq, &mt6315_irq_chip, handle_level_irq);
	irq_set_nested_thread(virq, true);
	irq_set_noprobe(virq);
	return 0;
}

static const struct irq_domain_ops mt6315_irq_ops = {
	.map = mt6315_irq_map,
	.xlate = irq_domain_xlate_twocell,
};

static irqreturn_t mt6315_irq_thread(int irq, void *data)
{
	struct mt6315 *chip = data;
	unsigned int status, i, virq;
	int ret;

	ret = regmap_read(chip->map, MT6315_IRQ_STATUS, &status);
	if (ret)
		return IRQ_NONE;
	for (i = 0; i < MT6315_IRQ_COUNT; i++) {
		if (!(status & BIT(i)))
			continue;
		virq = irq_find_mapping(chip->domain, i);
		if (virq)
			handle_nested_irq(virq);
	}

	ret = regmap_write(chip->map, MT6315_IRQ_STATUS, status);
	if (ret)
		dev_err_ratelimited(chip->dev, "IRQ status clear failed: %d\n",
				    ret);
	return IRQ_HANDLED;
}

static void mt6315_domain_remove(void *data)
{
	struct mt6315 *chip = data;
	unsigned int i, virq;

	for (i = 0; i < MT6315_IRQ_COUNT; i++) {
		virq = irq_find_mapping(chip->domain, i);
		if (virq)
			irq_dispose_mapping(virq);
	}
	irq_domain_remove(chip->domain);
}

static void mt6315_drop_wake(void *data)
{
	struct mt6315 *chip = data;

	disable_irq_wake(chip->irq);
}

static int mt6315_irq_init(struct mt6315 *chip)
{
	struct device *dev = chip->dev;
	int ret;

	mutex_init(&chip->irq_lock);
	/* The eight enable bits share one physical byte. */
	ret = regmap_write(chip->map, MT6315_IRQ_ENABLE, 0);
	if (ret)
		return ret;
	chip->domain = irq_domain_add_linear(dev->of_node, MT6315_IRQ_COUNT,
					     &mt6315_irq_ops, chip);
	if (!chip->domain)
		return -ENOMEM;
	ret = devm_add_action_or_reset(dev, mt6315_domain_remove, chip);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, chip->irq, NULL,
					mt6315_irq_thread, IRQF_ONESHOT,
					dev_name(dev), chip);
	if (ret)
		return ret;

	ret = enable_irq_wake(chip->irq);
	if (ret)
		return ret;
	return devm_add_action_or_reset(dev, mt6315_drop_wake, chip);
}

/* Protected registers use two one-byte keys, high byte first on unlock. */
static int mt6315_write_locked(struct mt6315 *chip, u16 key_reg, u16 key,
			       u16 reg, u8 mask)
{
	int ret, lo, hi;

	ret = regmap_write(chip->map, key_reg + 1, key >> 8);
	if (!ret)
		ret = regmap_write(chip->map, key_reg, key & 0xff);
	if (!ret)
		ret = regmap_update_bits(chip->map, reg, mask, mask);
	/* Always attempt to relock both bytes, including on an I/O error. */
	lo = regmap_write(chip->map, key_reg, 0);
	hi = regmap_write(chip->map, key_reg + 1, 0);
	if (ret)
		return ret;
	return lo ? lo : hi;
}

static int mt6315_lp_set(struct mt6315 *chip, u16 mode, bool lp)
{
	int ret;

	ret = regmap_update_bits(chip->map, mode, BIT(0), BIT(0));
	if (ret)
		return ret;
	ret = regmap_update_bits(chip->map, mode - 9, BIT(0), BIT(0));
	if (ret)
		return ret;
	return regmap_update_bits(chip->map, mode - 3, BIT(0), lp);
}

static int mt6315_misc_init(struct mt6315 *chip, unsigned int usid)
{
	int ret;

	ret = mt6315_write_locked(chip, MT6315_VDIG_KEY, 0x6315,
				  MT6315_VDIG18, BIT(2));
	if (ret)
		return ret;
	if (usid == 6)
		return mt6315_lp_set(chip, 0x1616, false);

	ret = mt6315_lp_set(chip, 0x1496, true);
	if (ret)
		return ret;
	ret = mt6315_lp_set(chip, 0x1616, true);
	if (ret)
		return ret;

	/* The first invocation of mt6315_S3_default_vosel only snapshots. */
	ret = regmap_read(chip->map, 0x1499, &chip->boot_vmodem);
	if (ret)
		return ret;
	return regmap_read(chip->map, 0x1619, &chip->boot_vsram_md);
}

#ifdef CONFIG_MTK_ECCCI_DRIVER
/* +67955c..+679660 selects the USID 3 device, never the S6 rails. */
int mt6315_md1_rails(struct device *dev, struct mt6877_md_rail *sram,
		     struct mt6877_md_rail *modem)
{
	struct mt6315 *chip;

	if (!dev || !dev->parent || !device_is_bound(dev) ||
	    !of_device_is_compatible(dev->of_node, "mediatek,mt6315_3-regulator") ||
	    of_device_get_match_data(dev) != &mt6315_3 ||
	    !of_device_is_compatible(dev->parent->of_node, "mediatek,mt6315") ||
	    to_spmi_device(dev->parent)->usid != 3)
		return -ENODEV;
	chip = dev_get_drvdata(dev);
	if (!chip || !chip->md1_vbuck1 || !chip->md1_vbuck4)
		return -ENODEV;
	sram->rdev = chip->md1_vbuck4;
	sram->boot = chip->boot_vsram_md;
	modem->rdev = chip->md1_vbuck1;
	modem->boot = chip->boot_vmodem;
	return 0;
}
#endif

static int mt6315_regulator_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct mt6315_variant *variant = of_device_get_match_data(dev);
	struct regulator_config cfg = { .dev = dev };
	struct regulator_dev *rdev;
	struct mt6315 *chip;
	unsigned int i, id;
	int ret;

	if (!variant || !dev->parent ||
	    !of_device_is_compatible(dev->parent->of_node, "mediatek,mt6315"))
		return -ENODEV;
	if (to_spmi_device(dev->parent)->usid != variant->usid)
		return -EINVAL;

	chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;
	chip->dev = dev;
	chip->map = dev_get_regmap(dev->parent, NULL);
	if (!chip->map)
		return -EPROBE_DEFER;
	chip->irq = platform_get_irq(pdev, 0);
	if (chip->irq <= 0)
		return chip->irq ?: -ENXIO;
	platform_set_drvdata(pdev, chip);

	ret = regmap_read(chip->map, MT6315_CHIP_ID, &id);
	if (ret)
		return ret;
	/* +0x427ac branches to -EIO at +0x4291c before any PMIC writes. */
	if (!id) {
		dev_err(dev, "MT6315 USID %u returned a zero ID\n", variant->usid);
		return -EIO;
	}
	dev_dbg(dev, "MT6315 USID %u, chip ID %#x\n", variant->usid, id);

	cfg.regmap = chip->map;
	for (i = 0; i < ARRAY_SIZE(variant->regs); i++) {
		rdev = devm_regulator_register(dev, &variant->regs[i].desc,
					       &cfg);
		if (IS_ERR(rdev)) {
			ret = PTR_ERR(rdev);
			if (ret == -EPROBE_DEFER)
				return ret;
			/* Other bucks and the OT interrupt remain independent. */
			dev_err(dev, "%s registration failed: %d\n",
				variant->regs[i].desc.name, ret);
			continue;
		}
		mt6877_apply_ops(rdev);
#ifdef CONFIG_MTK_ECCCI_DRIVER
		if (variant == &mt6315_3) {
			if (rdev->desc->vsel_reg == 0x1449)
				chip->md1_vbuck1 = rdev;
			if (rdev->desc->vsel_reg == 0x144f)
				chip->md1_vbuck4 = rdev;
		}
#endif
	}

	ret = mt6315_irq_init(chip);
	if (ret)
		return ret;
	return mt6315_misc_init(chip, variant->usid);
}

static void mt6315_regulator_shutdown(struct platform_device *pdev)
{
	struct mt6315 *chip = platform_get_drvdata(pdev);
	int ret;

	ret = mt6315_write_locked(chip, MT6315_PWR_KEY, 0x9cea,
				  MT6315_PWR_OFF, BIT(0));
	if (ret)
		dev_err(chip->dev, "power-off sequence failed: %d\n", ret);
}

static const struct of_device_id mt6315_regulator_match[] = {
	{ .compatible = "mediatek,mt6315_6-regulator", .data = &mt6315_6 },
	{ .compatible = "mediatek,mt6315_3-regulator", .data = &mt6315_3 },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6315_regulator_match);

static struct platform_driver mt6315_regulator_driver = {
	.driver = {
		.name = "mt6315-regulator",
		.of_match_table = mt6315_regulator_match,
		.suppress_bind_attrs = true,
	},
	.probe = mt6315_regulator_probe,
	.shutdown = mt6315_regulator_shutdown,
};
module_platform_driver(mt6315_regulator_driver);

MODULE_DESCRIPTION("MediaTek MT6315 regulator and interrupt controller");
MODULE_LICENSE("GPL v2");
