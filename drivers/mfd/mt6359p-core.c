// SPDX-License-Identifier: GPL-2.0
/*
 * MT6359P on MT6877. The factory mt6358_probe selects its MT6359 branch
 * by HWCID. Initial interrupt masking uses PWRAP directly. The second
 * register map delegates writes and masked updates to the SSPM.
 */
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/mfd/core.h>
#include <linux/mfd/mt6359p-lbat.h>
#include <linux/mfd/mt6359p-rtc.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/pm_wakeup.h>
#include <linux/regmap.h>
#include <linux/soc/mediatek/mt6877-sspm.h>
#include <linux/wakeup_reason.h>
#include <asm/unaligned.h>

#include "mt6359p.h"

#define MT6359P_IRQ_TOP			0x019e
#define MT6359P_IRQ_LDO_EN1		0x1b1a
#define MT6359P_IRQ_COUNT		145
#define MT6359P_IPI_CHAN		2
#define MT6359P_IPI_CONFIG		0x201
#define MT6359P_IPI_TIMEOUT_MS		2000

struct mt6359p_irq_group {
	u8 first;
	u8 banks;
	u8 top_bit;
	u16 enable;
	u16 status;
};

/*
 * Image +0x1e0a930. The first interrupt and number of 16-bit banks are
 * resolved from the ordered mediatek,pmic-irqs pairs in the factory DT.
 */
static const struct mt6359p_irq_group mt6359p_groups[] = {
	{   0, 1, 0, 0x1418, 0x1424 },	/* BUCK */
	{  16, 2, 1, 0x1b14, 0x1b28 },	/* LDO */
	{  48, 1, 2, 0x0910, 0x091c },	/* PSC */
	{  64, 1, 3, 0x0528, 0x0534 },	/* RTC */
	{  80, 2, 4, 0x0c32, 0x0c4a },	/* BM */
	{ 112, 1, 5, 0x0f92, 0x0f9e },	/* HK */
	{ 128, 1, 7, 0x2328, 0x2334 },	/* AUD */
	{ 144, 1, 8, 0x0188, 0x0194 },	/* MISC */
};

struct mt6359p_irq_line {
	const struct mt6359p_irq_group *group;
	const char *name;
};

struct mt6359p {
	struct device *dev;
	struct regmap *map;
	struct irq_domain *domain;
	struct mutex irq_lock;
	struct mt6359p_rtc_bus rtc;
#ifdef CONFIG_MT635X_AUXADC
	struct mt6359p_auxadc_bus auxadc;
#endif
	void (*previous_power_off)(void);
	struct mt6359p_irq_line lines[MT6359P_IRQ_COUNT];
	int irq;
};

struct mt6359p_rtc_bus *mt6359p_rtc_get_bus(struct device *pmic)
{
	struct mt6359p *chip;

	if (!pmic || !of_device_is_compatible(pmic->of_node,
					      "mediatek,mt6359-pmic"))
		return NULL;
	chip = dev_get_drvdata(pmic);
	return chip ? &chip->rtc : NULL;
}

#ifdef CONFIG_MT635X_AUXADC
struct mt6359p_auxadc_bus *mt6359p_auxadc_get_bus(struct device *pmic)
{
	struct mt6359p *chip;

	if (!pmic || !of_device_is_compatible(pmic->of_node,
					      "mediatek,mt6359-pmic"))
		return NULL;
	chip = dev_get_drvdata(pmic);
	return chip ? &chip->auxadc : NULL;
}
#endif

static const struct mfd_cell mt6359p_cells[] = {
	{ .name = "mt-pmic", .of_compatible = "mediatek,mt-pmic" },
	{ .name = "mt635x-auxadc", .of_compatible = "mediatek,mt6359-auxadc" },
	{ .name = "mt6359p-regulator",
	  .of_compatible = "mediatek,mt6359p-regulator" },
	{ .name = "mt6359-rtc", .of_compatible = "mediatek,mt6359-rtc" },
	{ .name = "mt6359p-misc", .of_compatible = "mediatek,mt6359p-misc" },
	{ .name = "mt635x-ot-debug",
	  .of_compatible = "mediatek,mt635x-ot-debug" },
	{ .name = "pmic-oc-debug", .of_compatible = "mediatek,pmic-oc-debug" },
	{ .name = "mtk_ts_pmic", .of_compatible = "mediatek,mtk_ts_pmic" },
};

/* pmic_ipi_config_interface, 0x84e298. Shift has already been applied. */
static int mt6359p_ipi_update(void *context, unsigned int reg,
			      unsigned int mask, unsigned int value)
{
	u32 msg[] = { MT6359P_IPI_CONFIG, reg, value, mask, 0 };
	u32 ack;
	int ret;

	ret = mt6877_sspm_send_compl(MT6359P_IPI_CHAN, msg,
				     ARRAY_SIZE(msg), &ack,
				     MT6359P_IPI_TIMEOUT_MS);
	if (ret)
		return ret;
	return ack ? -EIO : 0;
}

static int mt6359p_ipi_write(void *context, const void *buf, size_t count)
{
	const u8 *p = buf;

	if (count != 4)
		return -EINVAL;
	return mt6359p_ipi_update(context, get_unaligned_le16(p), 0xffff,
				   get_unaligned_le16(p + 2));
}

static int mt6359p_ipi_read(void *context, const void *reg, size_t reg_size,
			    void *val, size_t val_size)
{
	unsigned int tmp;
	int ret;

	if (reg_size != 2 || val_size != 2)
		return -EINVAL;
	ret = regmap_read(context, get_unaligned_le16(reg), &tmp);
	if (!ret)
		put_unaligned_le16(tmp, val);
	return ret;
}

static const struct regmap_bus mt6359p_ipi_bus = {
	.fast_io = true,
	.write = mt6359p_ipi_write,
	.read = mt6359p_ipi_read,
	.reg_update_bits = mt6359p_ipi_update,
};

static const struct regmap_config mt6359p_regmap = {
	.name = "pmic_ipi",
	.reg_bits = 16,
	.val_bits = 16,
	.reg_stride = 2,
	.max_register = 0xffff,
	.reg_format_endian = REGMAP_ENDIAN_LITTLE,
	.val_format_endian = REGMAP_ENDIAN_LITTLE,
	.use_single_rw = true,
};

static int mt6359p_parse_irqs(struct mt6359p *chip)
{
	struct device_node *np = chip->dev->of_node;
	const struct mt6359p_irq_group *g;
	u32 count, id, group;
	int i, names, ret;

	ret = of_property_read_u32(np, "mediatek,num-pmic-irqs", &count);
	if (ret || count != ARRAY_SIZE(chip->lines))
		return -EINVAL;
	names = of_property_count_strings(np, "interrupt-names");
	if (names <= 0 || names > count ||
	    of_property_count_u32_elems(np, "mediatek,pmic-irqs") != names * 2)
		return -EINVAL;

	for (i = 0; i < names; i++) {
		ret = of_property_read_u32_index(np, "mediatek,pmic-irqs",
						 i * 2, &id);
		if (ret || id >= count || chip->lines[id].group)
			return -EINVAL;
		ret = of_property_read_u32_index(np, "mediatek,pmic-irqs",
						 i * 2 + 1, &group);
		if (ret || group >= ARRAY_SIZE(mt6359p_groups))
			return -EINVAL;

		g = &mt6359p_groups[group];
		if (id < g->first || id >= g->first + g->banks * 16)
			return -EINVAL;
		chip->lines[id].group = g;
		ret = of_property_read_string_index(np, "interrupt-names", i,
						    &chip->lines[id].name);
		if (ret)
			return ret;
	}
	return 0;
}

static void mt6359p_irq_lock(struct irq_data *d)
{
	struct mt6359p *chip = irq_data_get_irq_chip_data(d);

	mutex_lock(&chip->irq_lock);
}

static void mt6359p_irq_unlock(struct irq_data *d)
{
	struct mt6359p *chip = irq_data_get_irq_chip_data(d);

	mutex_unlock(&chip->irq_lock);
}

static void mt6359p_irq_set(struct irq_data *d, bool on)
{
	struct mt6359p *chip = irq_data_get_irq_chip_data(d);
	unsigned int id = irqd_to_hwirq(d);
	const struct mt6359p_irq_group *g = chip->lines[id].group;
	unsigned int reg = g->enable + 6 * ((id - g->first) / 16);
	unsigned int mask = BIT(id % 16);
	int ret;

	/* The second LDO bank has no SET/CLR aliases. */
	if (reg == MT6359P_IRQ_LDO_EN1)
		ret = regmap_update_bits(chip->map, reg, mask, on ? mask : 0);
	else
		ret = regmap_write(chip->map, reg + (on ? 2 : 4), mask);

	if (ret)
		dev_err_ratelimited(chip->dev, "IRQ %u enable=%u failed: %d\n",
				    id, on, ret);
}

static void mt6359p_irq_enable(struct irq_data *d)
{
	mt6359p_irq_set(d, true);
}

static void mt6359p_irq_disable(struct irq_data *d)
{
	mt6359p_irq_set(d, false);
}

static int mt6359p_irq_set_type(struct irq_data *d, unsigned int type)
{
	/* A PMIC status bit has fixed hardware polarity. */
	return IRQ_SET_MASK_OK;
}

static struct irq_chip mt6359p_irq_chip = {
	.name = "mt6358-irq",
	.irq_bus_lock = mt6359p_irq_lock,
	.irq_bus_sync_unlock = mt6359p_irq_unlock,
	.irq_enable = mt6359p_irq_enable,
	.irq_disable = mt6359p_irq_disable,
	.irq_set_type = mt6359p_irq_set_type,
};

static int mt6359p_irq_map(struct irq_domain *domain, unsigned int virq,
			    irq_hw_number_t id)
{
	struct mt6359p *chip = domain->host_data;

	if (id >= ARRAY_SIZE(chip->lines) || !chip->lines[id].group)
		return -EINVAL;
	irq_set_chip_data(virq, chip);
	irq_set_chip_and_handler(virq, &mt6359p_irq_chip, handle_level_irq);
	irq_set_nested_thread(virq, true);
	irq_set_noprobe(virq);
	return 0;
}

static const struct irq_domain_ops mt6359p_irq_ops = {
	.map = mt6359p_irq_map,
	.xlate = irq_domain_xlate_twocell,
};

static int mt6359p_handle_bank(struct mt6359p *chip, unsigned int first,
				unsigned int reg)
{
	unsigned int status, id, bit, virq;
	const char *name;
	int ret;

	ret = regmap_read(chip->map, reg, &status);
	if (ret || !status)
		return ret;

	for (bit = 0; bit < 16; bit++) {
		id = first + bit;
		if (!(status & BIT(bit)) || id >= ARRAY_SIZE(chip->lines))
			continue;

		name = chip->lines[id].name;
		if (!name)
			continue;

		/* Preserve a second cable transition during the nested IRQ. */
		if (!strcmp(name, "chrdet_edge")) {
			ret = regmap_write(chip->map, reg, BIT(bit));
			if (ret)
				return ret;
			status &= ~BIT(bit);
		}
		virq = irq_find_mapping(chip->domain, id);
		if (virq) {
			log_threaded_irq_wakeup_reason(virq, chip->irq);
			handle_nested_irq(virq);
		}
	}
	return regmap_write(chip->map, reg, status);
}

static irqreturn_t mt6359p_irq_thread(int irq, void *data)
{
	struct mt6359p *chip = data;
	const struct mt6359p_irq_group *g;
	unsigned int top, i, bank;
	irqreturn_t handled = IRQ_NONE;
	int ret;

	pm_stay_awake(chip->dev);
	ret = regmap_read(chip->map, MT6359P_IRQ_TOP, &top);
	if (ret)
		goto out;

	handled = IRQ_HANDLED;
	for (i = 0; i < ARRAY_SIZE(mt6359p_groups); i++) {
		g = &mt6359p_groups[i];
		if (!(top & BIT(g->top_bit)))
			continue;

		for (bank = 0; bank < g->banks; bank++) {
			ret = mt6359p_handle_bank(chip, g->first + 16 * bank,
						  g->status + 2 * bank);
			if (ret)
				goto out;
		}
	}
out:
	if (ret)
		dev_err_ratelimited(chip->dev, "IRQ status failed: %d\n", ret);
	pm_relax(chip->dev);
	return handled;
}

static void mt6359p_domain_remove(void *data)
{
	struct mt6359p *chip = data;
	unsigned int i, virq;

	for (i = 0; i < ARRAY_SIZE(chip->lines); i++) {
		virq = irq_find_mapping(chip->domain, i);
		if (virq)
			irq_dispose_mapping(virq);
	}
	irq_domain_remove(chip->domain);
}

static void mt6359p_drop_wake(void *data)
{
	struct mt6359p *chip = data;

	disable_irq_wake(chip->irq);
}

static void mt6359p_wakeup_disable(void *data)
{
	device_init_wakeup(data, false);
}

static int mt6359p_irq_init(struct mt6359p *chip)
{
	const struct mt6359p_irq_group *g;
	unsigned int i, bank;
	int ret;

	mutex_init(&chip->irq_lock);
	ret = mt6359p_parse_irqs(chip);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(mt6359p_groups); i++) {
		g = &mt6359p_groups[i];
		for (bank = 0; bank < g->banks; bank++) {
			ret = regmap_write(chip->map, g->enable + 6 * bank, 0);
			if (ret)
				return ret;
		}
	}

	chip->domain = irq_domain_add_linear(chip->dev->of_node,
					     ARRAY_SIZE(chip->lines),
					     &mt6359p_irq_ops, chip);
	if (!chip->domain)
		return -ENOMEM;
	return devm_add_action_or_reset(chip->dev, mt6359p_domain_remove, chip);
}

static struct mt6359p *mt6359p_power_controller;

static void mt6359p_power_off(void)
{
	struct mt6359p *chip = mt6359p_power_controller;

	if (regmap_update_bits(chip->map, MT6359P_PWRHOLD, BIT(0), 0))
		dev_err(chip->dev, "cannot clear PWRHOLD\n");
}

static void mt6359p_drop_power_controller(void *data)
{
	struct mt6359p *chip = data;

	if (pm_power_off == mt6359p_power_off)
		pm_power_off = chip->previous_power_off;
	mt6359p_power_controller = NULL;
}

static int mt6359p_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6359p *chip;
	struct regmap *wrap;
	unsigned int id;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;
	if (!mt6877_sspm_ready())
		return -EPROBE_DEFER;
	wrap = dev_get_regmap(dev->parent, NULL);
	if (!wrap)
		return -EPROBE_DEFER;
	chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;
	chip->dev = dev;
	chip->map = wrap;
	chip->rtc.map = wrap;
	mutex_init(&chip->rtc.lock);
	chip->irq = platform_get_irq(pdev, 0);
	if (chip->irq <= 0)
		return chip->irq ?: -ENXIO;

	ret = regmap_read(wrap, MT6359P_HWCID, &id);
	if (ret)
		return ret;
	if ((id & 0xff00) != 0x5900)
		return -ENODEV;

	platform_set_drvdata(pdev, chip);
	ret = mt6359p_irq_init(chip);
	if (ret)
		return ret;

	chip->map = devm_regmap_init(dev, &mt6359p_ipi_bus, wrap,
				      &mt6359p_regmap);
	if (IS_ERR(chip->map))
		return PTR_ERR(chip->map);
#ifdef CONFIG_MT635X_AUXADC
	chip->auxadc.map = chip->map;
	mutex_init(&chip->auxadc.lock);
#endif
	/* The threaded handler holds this source across all nested IRQs.
	 * enable_irq_wake() only sets up the upstream EINT wake mask.
	 */
	ret = device_init_wakeup(dev, true);
	if (ret) {
		device_init_wakeup(dev, false);
		return ret;
	}
	ret = devm_add_action_or_reset(dev, mt6359p_wakeup_disable, dev);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, chip->irq, NULL,
					mt6359p_irq_thread, IRQF_ONESHOT,
					mt6359p_irq_chip.name, chip);
	if (ret)
		return ret;

	ret = enable_irq_wake(chip->irq);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, mt6359p_drop_wake, chip);
	if (ret)
		return ret;

	ret = mt6359p_init_settings(dev, chip->map);
	if (ret)
		return ret;

	/* Image +0xb85140 installs the PMIC after the earlier PSCI setup.
	 * arm_pm_restart remains owned by the architecture.
	 */
	if (mt6359p_power_controller)
		return -EBUSY;
	chip->previous_power_off = pm_power_off;
	mt6359p_power_controller = chip;
	pm_power_off = mt6359p_power_off;
	ret = devm_add_action_or_reset(dev, mt6359p_drop_power_controller, chip);
	if (ret)
		return ret;
	return devm_mfd_add_devices(dev, PLATFORM_DEVID_NONE, mt6359p_cells,
				    ARRAY_SIZE(mt6359p_cells), NULL, 0, NULL);
}

static const struct of_device_id mt6359p_of_match[] = {
	{ .compatible = "mediatek,mt6359-pmic" },
	{ }
};

static struct platform_driver mt6359p_driver = {
	.driver = {
		.name = "mt6359p-pmic",
		.of_match_table = mt6359p_of_match,
		.suppress_bind_attrs = true,
	},
	.probe = mt6359p_probe,
};

static int __init mt6359p_init(void)
{
	int ret;

	ret = mt6359p_register_keys();
	if (ret)
		return ret;
	return platform_driver_register(&mt6359p_driver);
}
fs_initcall(mt6359p_init);

MODULE_DESCRIPTION("MediaTek MT6359P PMIC core on MT6877");
MODULE_LICENSE("GPL v2");
