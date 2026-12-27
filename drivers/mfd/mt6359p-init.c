// SPDX-License-Identifier: GPL-2.0
/* MT6359P startup, PMIC_INIT_SETTING_V1 and PMIC_EINT_SETTING. */
#include <linux/delay.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/mfd/mt6359p-rtc.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/soc/mediatek/mt6877-md-power.h>

#include "mt6359p.h"

#define MT6359P_WDT_STATUS	0x014a
#define MT6359P_WDT_SET		0x014c
#define MT6359P_WDT_CLR		0x014e
#define MT6359P_BATON_EN	0x0e08
#define MT6359P_BATON_STATUS	0x0e0a
#define MT6359P_VOSEL_SNAPSHOT	0x14ac
#define MT6359P_VIO18_CTRL	0x1cae
#define MT6359P_LPRST		0x0a12
#define MT6359P_LPRST_KEY	0x0a3a

struct mt6359p_lp {
	u16 mode;
	u16 enable;
	u8 mode_shift;
	u8 repeat;
	u8 first;
	u8 second;
	u8 mode_val;
	u8 config;
};

/*
 * Two ordered passes in PMIC_LP_INIT_SETTING. VPA's handler only checks
 * the arguments. Source 15 skips mode and config. VBBCK has no second
 * pass. The BT/Wi-Fi and USB wrappers issue the operation twice.
 */
static const struct mt6359p_lp mt6359p_lp_program[] = {
	{ 0x1520, 0x1514,  0, 1,  1,   1, 0, 0 },	/* VCORE */
	{ 0x14a0, 0x1494,  0, 1,  1,   1, 1, 1 },	/* VPU */
	{ 0x16a0, 0x1694,  0, 1,  1,   1, 0, 0 },	/* VMODEM */
	{ 0x1720, 0x1714,  0, 1,  0,   2, 1, 1 },	/* VPROC1 */
	{ 0x17a0, 0x1794,  0, 1, 15,  15, 1, 0 },	/* VPROC2 */
	{ 0x15a0, 0x1594,  0, 1,  0,   2, 1, 1 },	/* VGPU11 */
	{ 0x1620, 0x1614,  0, 1, 15,  15, 1, 0 },	/* VGPU12 */
	{ 0x1820, 0x1814,  0, 1,  0,   2, 1, 1 },	/* VS1 */
	{ 0x18a0, 0x1894,  0, 1,  0,   2, 1, 1 },	/* VS2 */
	{ 0x1e8a, 0x1e96, 10, 1, 15,  15, 1, 0 },	/* VSRAM_PROC1 */
	{ 0x1eaa, 0x1eb6, 10, 1, 15,  15, 1, 0 },	/* VSRAM_PROC2 */
	{ 0x1f0a, 0x1f16, 10, 1,  0,   2, 1, 1 },	/* VSRAM_OTHERS */
	{ 0x1f30, 0x1f3c, 10, 1, 15,  15, 1, 0 },	/* VSRAM_MD */
	{ 0x1c54, 0x1c58, 10, 1, 15,  15, 1, 0 },	/* VCAMIO */
	{ 0x1d8a, 0x1d8e, 10, 1, 15,  15, 1, 1 },	/* VM18 */
	{ 0x1c30, 0x1c34, 10, 1, 15,  15, 1, 0 },	/* VCN18 */
	{ 0x1c1e, 0x1c22, 10, 1, 15,  15, 1, 0 },	/* VCN13 */
	{ 0x1bae, 0x1bb2, 10, 1,  1,   1, 0, 0 },	/* VRF18 */
	{ 0x1cae, 0x1cb2, 10, 1, 15,  15, 1, 1 },	/* VIO18 */
	{ 0x1bd2, 0x1bd6, 10, 1, 15,  15, 1, 0 },	/* VEFUSE */
	{ 0x1bc0, 0x1bc4, 10, 1, 15,  15, 1, 1 },	/* VRF12 */
	{ 0x1d1e, 0x1d22, 10, 1, 14,  14, 1, 0 },	/* VRFCK */
	{ 0x1c66, 0x1c6a, 10, 1,  0,   2, 1, 1 },	/* VA12 */
	{ 0x1c42, 0x1c46, 10, 1,  1,   1, 1, 1 },	/* VA09 */
	{ 0x1d30, 0x1d34, 10, 1, 14, 255, 1, 0 },	/* VBBCK */
	{ 0x1b8a, 0x1b8e, 10, 1,  1,   1, 0, 0 },	/* VFE28 */
	{ 0x1d42, 0x1d46, 10, 1,  0,   2, 1, 0 },	/* VBIF28 */
	{ 0x1c9c, 0x1ca0, 10, 1, 15,  15, 1, 0 },	/* VAUD18 */
	{ 0x1c8a, 0x1c8e, 10, 1,  0,   2, 1, 1 },	/* VAUX18 */
	{ 0x1b9c, 0x1ba0, 10, 1,  0,   2, 1, 1 },	/* VXO22 */
	{ 0x1be4, 0x1be8, 10, 2, 15,  15, 1, 1 },	/* VCN33_1 */
	{ 0x1c0a, 0x1c0e, 10, 2, 15,  15, 1, 0 },	/* VCN33_2 */
	{ 0x1d0a, 0x1d0e, 10, 2,  0,   2, 1, 1 },	/* VUSB */
	{ 0x1cc0, 0x1cc4, 10, 1, 15,  15, 1, 1 },	/* VEMC */
	{ 0x1d66, 0x1d6a, 10, 1, 15,  15, 1, 1 },	/* VIO28 */
	{ 0x1cd2, 0x1cd6, 10, 1, 15,  15, 1, 0 },	/* VSIM1 */
	{ 0x1ce4, 0x1ce8, 10, 1, 15,  15, 1, 0 },	/* VSIM2 */
	{ 0x1d9c, 0x1da0, 10, 1, 15,  15, 1, 1 },	/* VUFS */
	{ 0x1d54, 0x1d58, 10, 1, 15,  15, 1, 0 },	/* VIBR */
};

static int mt6359p_lp_bit(struct regmap *map, u16 addr, u8 bit, bool set)
{
	unsigned int val;
	int ret;

	ret = regmap_update_bits(map, addr, BIT(bit), set ? BIT(bit) : 0);
	if (ret)
		return ret;
	ret = regmap_read(map, addr, &val);
	if (ret)
		return ret;
	return !!(val & BIT(bit)) == set ? 0 : -EREMOTEIO;
}

static int mt6359p_lp_set(struct regmap *map, const struct mt6359p_lp *lp,
			   unsigned int source)
{
	unsigned int i, mask;
	int ret;

	if (source == 255)
		return 0;
	if (source <= 2) {
		mask = BIT(source + lp->mode_shift);
		ret = regmap_update_bits(map, lp->mode, mask,
					 lp->mode_val ? mask : 0);
		if (ret)
			return ret;
	}

	for (i = 0; i < lp->repeat; i++) {
		ret = mt6359p_lp_bit(map, lp->enable, source, true);
		if (ret)
			return ret;
		if (source != 15) {
			ret = mt6359p_lp_bit(map, lp->enable + 6, source,
					     lp->config);
			if (ret)
				return ret;
		}
	}
	return 0;
}

static int mt6359p_lp_init(struct device *dev, struct regmap *map)
{
	const struct mt6359p_lp *lp;
	unsigned int i, pass, src;
	int ret;

	for (pass = 0; pass < 2; pass++) {
		for (i = 0; i < ARRAY_SIZE(mt6359p_lp_program); i++) {
			lp = &mt6359p_lp_program[i];
			src = pass ? lp->second : lp->first;
			ret = mt6359p_lp_set(map, lp, src);
			if (!ret)
				continue;
			dev_err(dev, "LP register %#x source %u: %d\n",
				lp->enable, src, ret);
			/* A failed readback must not suppress all other rails. */
			if (ret != -EREMOTEIO)
				return ret;
		}
	}
	return 0;
}

/* Flags 0x1ba, 0x1c3, 0x1c4 and 0x1b8 in pmu_flags_table. */
static int mt6359p_watchdog_init(struct device *dev, struct regmap *map)
{
	unsigned int before, after, status;
	int ret, clr;

	ret = regmap_read(map, MT6359P_WDT_STATUS, &before);
	if (ret)
		return ret;
	ret = regmap_write(map, MT6359P_WDT_SET, BIT(3));
	if (ret)
		return ret;
	udelay(50);
	ret = regmap_read(map, MT6359P_WDT_STATUS, &after);
	clr = regmap_write(map, MT6359P_WDT_CLR, BIT(3));
	if (ret || clr)
		return ret ? ret : clr;

	ret = regmap_write(map, MT6359P_WDT_SET, BIT(0));
	if (ret)
		return ret;
	ret = regmap_read(map, MT6359P_WDT_STATUS, &status);
	if (ret)
		return ret;
	dev_info(dev, "PMIC WDT flag %u -> %u, enabled %u\n",
		 !!(before & BIT(2)), !!(after & BIT(2)), !!(status & BIT(0)));
	return 0;
}

#ifdef CONFIG_MTK_ECCCI_DRIVER
/* record_md_vosel / +853c70. Retain the value already read at probe.
 * Do not issue another transaction or invent a missing initial value.
 */
static struct device *md1_pmic;
static unsigned int md1_boot_sel;

static void mt6359p_drop_md1(void *data)
{
	if (md1_pmic == data)
		md1_pmic = NULL;
}

int mt6359p_md1_boot_selector(struct device *dev, unsigned int *selector)
{
	if (!dev || !selector || dev != md1_pmic || !md1_boot_sel)
		return -ENODATA;
	*selector = md1_boot_sel;
	return 0;
}
#endif

int mt6359p_init_settings(struct device *dev, struct regmap *map)
{
	unsigned int revision, saved, baton, val;
	int ret;

	ret = regmap_read(map, MT6359P_SWCID, &revision);
	if (ret)
		return ret;
	ret = regmap_read(map, MT6359P_VOSEL_SNAPSHOT, &saved);
	if (ret)
		return ret;
#ifdef CONFIG_MTK_ECCCI_DRIVER
	if (!devm_add_action(dev, mt6359p_drop_md1, dev)) {
		md1_boot_sel = saved == 0xffff ? 0 : saved & 0x7f;
		md1_pmic = dev;
	} else {
		dev_warn(dev, "MD1 boot selector unavailable\n");
	}
#endif
	ret = regmap_update_bits(map, MT6359P_BATON_EN, BIT(0), BIT(0));
	if (ret)
		return ret;
	ret = regmap_read(map, MT6359P_BATON_STATUS, &baton);
	if (ret)
		return ret;
	dev_info(dev, "SWCID %#x, boot selector %#x, BATON_UNDET %u\n",
		 revision, saved & 0x7f, !!(baton & BIT(1)));

	ret = mt6359p_watchdog_init(dev, map);
	if (ret)
		return ret;
	ret = regmap_read(map, MT6359P_PWRHOLD, &val);
	if (ret)
		return ret;
	if (!(val & BIT(0))) {
		ret = regmap_update_bits(map, MT6359P_PWRHOLD, BIT(0), BIT(0));
		if (ret)
			return ret;
	}
	ret = mt6359p_lp_init(dev, map);
	if (ret)
		return ret;

	/* PMIC_EINT_SETTING writes flag 0x139c before requesting the keys. */
	return regmap_update_bits(map, MT6359P_VIO18_CTRL, BIT(6), BIT(6));
}

struct mt6359p_key {
	struct input_dev *input;
	u32 code;
	bool pressed;
};

/* long_press_reboot_function_setting, Image +0xc88b9c. The three
 * fields are separate IPI transactions in the original sequence.
 */
static int mt6359p_long_press(struct regmap *map)
{
	int ret, relock;

	ret = regmap_write(map, MT6359P_LPRST_KEY, 0x4729);
	if (!ret)
		ret = regmap_update_bits(map, MT6359P_LPRST, BIT(12), 0);
	if (!ret)
		ret = regmap_update_bits(map, MT6359P_LPRST, GENMASK(15, 14), 0);
	if (!ret)
		ret = regmap_update_bits(map, MT6359P_LPRST, BIT(13), BIT(13));
	relock = regmap_write(map, MT6359P_LPRST_KEY, 0);
	return ret ? ret : relock;
}

static irqreturn_t mt6359p_key_irq(int irq, void *data)
{
	struct mt6359p_key *key = data;

	if (key->code) {
		input_report_key(key->input, key->code, key->pressed);
		input_sync(key->input);
	}
	return IRQ_HANDLED;
}

static int mt6359p_keys_probe(struct platform_device *pdev)
{
	static const char * const names[] = {
		"pwrkey", "pwrkey_r", "homekey", "homekey_r"
	};
	/* key_int_handler jump table at Image +0x1a337e0. */
	static const unsigned int line[] = { 48, 50, 49, 51 };
	struct device *dev = &pdev->dev;
	struct mt6359p_key *keys;
	struct input_dev *input;
	struct device_node *kp;
	struct regmap *map;
	u32 code[2];
	int ret, irq;
	unsigned int i;

	map = dev_get_regmap(dev->parent, NULL);
	if (!map)
		return -EPROBE_DEFER;
	kp = of_find_compatible_node(NULL, NULL, "mediatek,kp");
	if (!kp)
		return -ENODEV;
	ret = of_property_read_u32(kp, "mediatek,kpd-sw-pwrkey", &code[0]);
	if (!ret)
		ret = of_property_read_u32(kp, "mediatek,kpd-sw-rstkey",
					   &code[1]);
	of_node_put(kp);
	if (ret)
		return ret;
	/* PMIC wake and the input client depend on this physical key.
	 * Never accept a different Linux code for the Power IRQ pair.
	 */
	if (code[0] != KEY_POWER || code[1] > KEY_MAX)
		return -EINVAL;

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;
	input->name = "mtk-kpd";
	input->id.bustype = BUS_HOST;
	input->id.vendor = 0x2454;
	input->id.product = 0x6500;
	input->id.version = 0x0010;
	input_set_capability(input, EV_KEY, code[0]);
	if (code[1])
		input_set_capability(input, EV_KEY, code[1]);
	ret = input_register_device(input);
	if (ret)
		return ret;

	keys = devm_kcalloc(dev, ARRAY_SIZE(names), sizeof(*keys), GFP_KERNEL);
	if (!keys)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		keys[i].input = input;
		keys[i].code = code[i / 2];
		keys[i].pressed = !(i & 1);
		irq = platform_get_irq_byname(pdev, names[i]);
		if (irq <= 0)
			return irq ?: -ENXIO;
		if (!mt6359p_irq_matches(dev->parent, irq, line[i], names[i]))
			return -EINVAL;
		ret = devm_request_threaded_irq(dev, irq, NULL, mt6359p_key_irq,
						0, names[i], &keys[i]);
		if (ret)
			return ret;
	}
	ret = mt6359p_long_press(map);
	if (ret)
		dev_warn(dev, "cannot configure long-press reset: %d\n", ret);
#ifdef CONFIG_MT635X_AUXADC
	ret = mt6359p_lbat_init(pdev);
	if (ret)
		dev_err(dev, "low battery notifications unavailable: %d\n", ret);
#endif
	return 0;
}

static const struct of_device_id mt6359p_keys_match[] = {
	{ .compatible = "mediatek,mt-pmic" },
	{ }
};

static struct platform_driver mt6359p_keys_driver = {
	.driver = {
		.name = "mt-pmic",
		.of_match_table = mt6359p_keys_match,
#ifdef CONFIG_MT635X_AUXADC
		.pm = &mt6359p_sensors_pm_ops,
#endif
	},
	.probe = mt6359p_keys_probe,
};

int __init mt6359p_register_keys(void)
{
	return platform_driver_register(&mt6359p_keys_driver);
}
