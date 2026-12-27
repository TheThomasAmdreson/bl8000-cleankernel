// SPDX-License-Identifier: GPL-2.0
/*
 * MT6359P regulators. 41 factory descriptors at Image +0x1d0fce8,
 * stride 0x258. The regulator_desc starts at offset 0x90 in each entry.
 */
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/soc/mediatek/mt6877-md-power.h>
#include <linux/workqueue.h>

#include "mt6877-regulator.h"

#define MT6359P_SWCID		0x000a
#define MT6359P_VEMC_TRAP	0x0050
#define MT6359P_TMA_KEY		0x03a8
#define MT6359P_TMA_UNLOCK	0x9ca6

struct mt6359p_oc {
	struct delayed_work work;
	struct regulator_dev *rdev;
	u32 delay_ms;
	int irq;
};

static int mt6359p_vemc_get_sel(struct regulator_dev *rdev)
{
	unsigned int trap, val;
	int ret;

	ret = regmap_read(rdev->regmap, MT6359P_VEMC_TRAP, &trap);
	if (ret)
		return ret;
	if (trap > 1)
		return -EINVAL;
	ret = regmap_read(rdev->regmap, rdev->desc->vsel_reg + trap * 2, &val);
	if (ret)
		return ret;
	return val & rdev->desc->vsel_mask;
}

static int mt6359p_vemc_set_sel(struct regulator_dev *rdev, unsigned int sel)
{
	unsigned int trap;
	int ret, lock_ret;

	ret = regmap_write(rdev->regmap, MT6359P_TMA_KEY, MT6359P_TMA_UNLOCK);
	if (!ret)
		ret = regmap_read(rdev->regmap, MT6359P_VEMC_TRAP, &trap);
	if (!ret) {
		if (trap > 1)
			ret = -EINVAL;
		else
			ret = regmap_update_bits(rdev->regmap,
						 rdev->desc->vsel_reg + trap * 2,
						 rdev->desc->vsel_mask, sel);
	}
	lock_ret = regmap_write(rdev->regmap, MT6359P_TMA_KEY, 0);
	return ret ? ret : lock_ret;
}

#define MT6359P_COMMON_OPS						\
	.enable = regulator_enable_regmap,				\
	.disable = mt6877_reg_disable,					\
	.is_enabled = regulator_is_enabled_regmap,			\
	.get_status = mt6877_reg_status

static const struct regulator_ops mt6359p_range_ops = {
	MT6359P_COMMON_OPS,
	.list_voltage = regulator_list_voltage_linear_range,
	.map_voltage = regulator_map_voltage_linear_range,
	.set_voltage_sel = regulator_set_voltage_sel_regmap,
	.get_voltage_sel = mt6877_get_voltage_sel,
	.set_voltage_time_sel = regulator_set_voltage_time_sel,
	.get_mode = mt6877_reg_get_mode,
	.set_mode = mt6877_reg_set_mode,
};

static const struct regulator_ops mt6359p_fixed_ops = {
	MT6359P_COMMON_OPS,
};

static const struct regulator_ops mt6359p_table_ops = {
	MT6359P_COMMON_OPS,
	.list_voltage = regulator_list_voltage_table,
	.map_voltage = regulator_map_voltage_iterate,
	.set_voltage_sel = regulator_set_voltage_sel_regmap,
	.get_voltage_sel = regulator_get_voltage_sel_regmap,
	.set_voltage_time_sel = regulator_set_voltage_time_sel,
};

static const struct regulator_ops mt6359p_vemc_ops = {
	MT6359P_COMMON_OPS,
	.list_voltage = regulator_list_voltage_table,
	.map_voltage = regulator_map_voltage_iterate,
	.set_voltage_sel = mt6359p_vemc_set_sel,
	.get_voltage_sel = mt6359p_vemc_get_sel,
	.set_voltage_time_sel = regulator_set_voltage_time_sel,
};

static int mt6359p_parse_oc(struct device_node *node,
			     const struct regulator_desc *desc,
			     struct regulator_config *config)
{
	struct mt6359p_oc *oc = config->driver_data;

	if (of_property_read_u32(node, "mediatek,oc-irq-enable-delay-ms",
				 &oc->delay_ms) || !oc->delay_ms)
		oc->delay_ms = 10;
	return 0;
}

#define MT6359P_DESC(_id, _name, _match, _en, _mask, _type)		\
	.id = _id, .name = _name, .of_match = _match,			\
	.disable_requires_use_count = 1,				\
	.ops = &mt6359p_##_type##_ops, .type = REGULATOR_VOLTAGE,	\
	.owner = THIS_MODULE, .of_parse_cb = mt6359p_parse_oc,		\
	.enable_reg = _en, .enable_mask = _mask

#define MT6359P_RANGE(_id, _name, _match, _en, _status, _vreg, _mask,	\
		      _da, _shift, _min, _step, _n, _pwm, _pm, _opsmask) \
	{ .desc = {							\
		MT6359P_DESC(_id, _name, _match, _en, 1, range),	\
		.n_voltages = _n, .min_uV = _min, .uV_step = _step,	\
		.linear_ranges = (const struct regulator_linear_range[]) { \
			REGULATOR_LINEAR_RANGE(_min, 0, (_n) - 1, _step), \
		}, .n_linear_ranges = 1,				\
		.vsel_reg = _vreg, .vsel_mask = _mask,			\
	  },								\
	  .status = _status, .da_vsel = _da, .da_shift = _shift,	\
	  .pwm = _pwm, .pwm_mask = _pm, .lp = (_pm) ? (_en) : 0,	\
	  .lp_mask = (_pm) ? 2 : 0, .valid_modes = (_pm) ? 7 : 0,	\
	  .valid_ops = _opsmask }

#define MT6359P_FIXED(_id, _name, _match, _en, _status, _uv)		\
	{ .desc = {							\
		MT6359P_DESC(_id, _name, _match, _en, 1, fixed),	\
		.n_voltages = 1, .fixed_uV = _uv,			\
	  }, .status = _status, .valid_ops = REGULATOR_CHANGE_STATUS }

#define MT6359P_TABLE(_id, _name, _match, _en, _emask, _status,		\
		      _vreg, _vmask, _table, _kind)			\
	{ .desc = {							\
		MT6359P_DESC(_id, _name, _match, _en, _emask, _kind),	\
		.n_voltages = ARRAY_SIZE(_table), .volt_table = _table,	\
		.vsel_reg = _vreg, .vsel_mask = _vmask,			\
	  }, .status = _status,						\
	  .valid_ops = REGULATOR_CHANGE_VOLTAGE | REGULATOR_CHANGE_STATUS }

/* Sparse selector positions are significant. */
static const unsigned int vsim1_voltages[] = {
	[3] = 1700000, [4] = 1800000, [8] = 2700000, [11] = 3000000,
	[12] = 3100000,
};
static const unsigned int vibr_voltages[] = {
	[0] = 1200000, [1] = 1300000, [2] = 1500000, [4] = 1800000,
	[5] = 2000000, [8] = 2700000, [9] = 2800000, [11] = 3000000,
	[13] = 3300000,
};
static const unsigned int vrf12_voltages[] = {
	[2] = 1100000, [3] = 1200000, [4] = 1300000,
};
static const unsigned int vio18_voltages[] = {
	[11] = 1700000, [12] = 1800000, [13] = 1900000,
};
static const unsigned int vcn13_voltages[] = {
	[0] = 900000, [1] = 1000000, [3] = 1200000, [4] = 1300000,
};
static const unsigned int vcn33_1_bt_voltages[] = {
	[9] = 2800000, [13] = 3300000, [14] = 3400000, [15] = 3500000,
};
static const unsigned int vefuse_voltages[] = {
	[11] = 1700000, [12] = 1800000, [13] = 1900000, [14] = 2000000,
};
static const unsigned int vxo22_voltages[] = {
	[0] = 1800000, [4] = 2200000,
};
static const unsigned int vrfck_voltages[] = {
	[0] = 1240000, [1] = 1600000,
};
static const unsigned int vio28_voltages[] = {
	[9] = 2800000, [10] = 2900000, [11] = 3000000, [12] = 3100000,
	[13] = 3300000,
};
static const unsigned int vemc_voltages[] = {
	[8] = 2500000, [9] = 2800000, [10] = 2900000, [11] = 3000000,
	[12] = 3100000, [13] = 3300000,
};
static const unsigned int va12_voltages[] = {
	[6] = 1200000, [7] = 1300000,
};
static const unsigned int va09_voltages[] = {
	[2] = 800000, [3] = 900000, [6] = 1200000,
};
static const unsigned int vrf18_voltages[] = {
	[5] = 1700000, [6] = 1800000, [7] = 1810000,
};
static const unsigned int vbbck_voltages[] = {
	[4] = 1100000, [8] = 1150000, [12] = 1200000,
};

static const struct mt6877_regulator mt6359p_regs[] = {
	MT6359P_RANGE(0, "VS1", "buck_vs1", 0x1808, 0x1828,
		0x1834, 0x7f, 0x1826, 0, 800000, 12500, 113,
		0x1a2c, 0x8, 0x9),
	MT6359P_RANGE(1, "VGPU11", "buck_vgpu11", 0x1588, 0x15a8,
		0x15b4, 0x7f, 0x15a6, 0, 400000, 6250, 128,
		0x198e, 0x200, 0xd),
	MT6359P_RANGE(2, "VMODEM", "buck_vmodem", 0x1688, 0x16a8,
		0x16ae, 0x7f, 0x16a6, 0, 400000, 6250, 113,
		0x1a1a, 0x2, 0x9),
	MT6359P_RANGE(3, "VPU", "buck_vpu", 0x1488, 0x14a8,
		0x14ac, 0x7f, 0x14a6, 0, 400000, 6250, 128,
		0x1a26, 0x2, 0xd),
	MT6359P_RANGE(4, "VCORE", "buck_vcore", 0x1508, 0x1528,
		0x152c, 0x7f, 0x1526, 0, 506250, 6250, 128,
		0x19a4, 0x20, 0xd),
	MT6359P_RANGE(5, "VS2", "buck_vs2", 0x1888, 0x18a8,
		0x18b4, 0x7f, 0x18a6, 0, 800000, 12500, 65,
		0x1a34, 0x8, 0x9),
	MT6359P_RANGE(6, "VPA", "buck_vpa", 0x1908, 0x1916,
		0x190e, 0x3f, 0x1914, 0, 500000, 50000, 64,
		0x1a3c, 0x2, 0x9),
	MT6359P_RANGE(7, "VPROC2", "buck_vproc2", 0x1788, 0x17a8,
		0x17b2, 0x7f, 0x17a6, 0, 400000, 6250, 128,
		0x1a0e, 0x2, 0xd),
	MT6359P_RANGE(8, "VPROC1", "buck_vproc1", 0x1708, 0x1728,
		0x172e, 0x7f, 0x1726, 0, 400000, 6250, 128,
		0x19b2, 0x2, 0xd),
	MT6359P_FIXED(9, "VAUD18", "ldo_vaud18", 0x1c9a, 0x1c9e, 1800000),
	MT6359P_TABLE(10, "VSIM1", "ldo_vsim1", 0x1cd0, 0x1, 0x1cd4,
		0x1fa2, 0xf00, vsim1_voltages, table),
	MT6359P_TABLE(11, "VIBR", "ldo_vibr", 0x1d52, 0x1, 0x1d56,
		0x1fae, 0xf00, vibr_voltages, table),
	MT6359P_TABLE(12, "VRF12", "ldo_vrf12", 0x1bbe, 0x1, 0x1bc2,
		0x202a, 0xf00, vrf12_voltages, table),
	MT6359P_FIXED(13, "VUSB", "ldo_vusb", 0x1d08, 0x1d0c, 3000000),
	MT6359P_RANGE(14, "VSRAM_PROC2", "ldo_vsram_proc2", 0x1ea8, 0x1eac,
		0x1b46, 0x7f, 0x1eb0, 8, 500000, 6250, 112,
		0x0, 0x0, 0x9),
	MT6359P_TABLE(15, "VIO18", "ldo_vio18", 0x1cac, 0x1, 0x1cb0,
		0x201c, 0xf00, vio18_voltages, table),
	MT6359P_TABLE(16, "VCAMIO", "ldo_vcamio", 0x1c52, 0x1, 0x1c56,
		0x2014, 0xf00, vio18_voltages, table),
	MT6359P_FIXED(17, "VCN18", "ldo_vcn18", 0x1c2e, 0x1c32, 1800000),
	MT6359P_FIXED(18, "VFE28", "ldo_vfe28", 0x1b88, 0x1b8c, 2800000),
	MT6359P_TABLE(19, "VCN13", "ldo_vcn13", 0x1c1c, 0x1, 0x1c20,
		0x202e, 0xf00, vcn13_voltages, table),
	MT6359P_TABLE(20, "VCN33_1_BT", "ldo_vcn33_1_bt", 0x1be2, 0x1, 0x1be6,
		0x1f98, 0xf00, vcn33_1_bt_voltages, table),
	MT6359P_TABLE(21, "VCN33_1_WIFI", "ldo_vcn33_1_wifi", 0x1bf4, 0x8000, 0x1be6,
		0x1f98, 0xf00, vcn33_1_bt_voltages, table),
	MT6359P_FIXED(22, "VAUX18", "ldo_vaux18", 0x1c88, 0x1c8c, 1800000),
	MT6359P_RANGE(23, "VSRAM_OTHERS", "ldo_vsram_others", 0x1f08, 0x1f0c,
		0x1b48, 0x7f, 0x1f10, 8, 500000, 6250, 112,
		0x0, 0x0, 0x9),
	MT6359P_TABLE(24, "VEFUSE", "ldo_vefuse", 0x1bd0, 0x1, 0x1bd4,
		0x200c, 0xf00, vefuse_voltages, table),
	MT6359P_TABLE(25, "VXO22", "ldo_vxo22", 0x1b9a, 0x1, 0x1b9e,
		0x2088, 0xf00, vxo22_voltages, table),
	MT6359P_TABLE(26, "VRFCK", "ldo_vrfck", 0x1d1c, 0x1, 0x1d20,
		0x208c, 0xf00, vrfck_voltages, table),
	MT6359P_FIXED(27, "VBIF28", "ldo_vbif28", 0x1d40, 0x1d44, 2800000),
	MT6359P_TABLE(28, "VIO28", "ldo_vio28", 0x1d64, 0x1, 0x1d68,
		0x1faa, 0xf00, vio28_voltages, table),
	MT6359P_TABLE(29, "VEMC", "ldo_vemc", 0x1cbe, 0x1, 0x1cc2,
		0x1b4c, 0xf, vemc_voltages, vemc),
	MT6359P_TABLE(30, "VCN33_2_BT", "ldo_vcn33_2_bt", 0x1c08, 0x1, 0x1c0c,
		0x1f9c, 0xf00, vcn33_1_bt_voltages, table),
	MT6359P_TABLE(31, "VCN33_2_WIFI", "ldo_vcn33_2_wifi", 0x1c1a, 0x8000, 0x1c0c,
		0x1f9c, 0xf00, vcn33_1_bt_voltages, table),
	MT6359P_TABLE(32, "VA12", "ldo_va12", 0x1c64, 0x1, 0x1c68,
		0x1fc0, 0xf00, va12_voltages, table),
	MT6359P_TABLE(33, "VA09", "ldo_va09", 0x1c40, 0x1, 0x1c44,
		0x204e, 0xf00, va09_voltages, table),
	MT6359P_TABLE(34, "VRF18", "ldo_vrf18", 0x1bac, 0x1, 0x1bb0,
		0x2008, 0xf00, vrf18_voltages, table),
	MT6359P_RANGE(35, "VSRAM_MD", "ldo_vsram_md", 0x1f2e, 0x1f32,
		0x1b4a, 0x7f, 0x1f36, 8, 500000, 6250, 97,
		0x0, 0x0, 0x9),
	MT6359P_TABLE(36, "VUFS", "ldo_vufs", 0x1d9a, 0x1, 0x1d9e,
		0x2024, 0xf00, vio18_voltages, table),
	MT6359P_TABLE(37, "VM18", "ldo_vm18", 0x1d88, 0x1, 0x1d8c,
		0x2020, 0xf00, vio18_voltages, table),
	MT6359P_TABLE(38, "VBBCK", "ldo_vbbck", 0x1d2e, 0x1, 0x1d32,
		0x2096, 0xf0, vbbck_voltages, table),
	MT6359P_RANGE(39, "VSRAM_PROC1", "ldo_vsram_proc1", 0x1e88, 0x1e8c,
		0x1b44, 0x7f, 0x1e90, 8, 500000, 6250, 112,
		0x0, 0x0, 0x9),
	MT6359P_TABLE(40, "VSIM2", "ldo_vsim2", 0x1ce2, 0x1, 0x1ce6,
		0x1fa6, 0xf00, vsim1_voltages, table),
};

static void mt6359p_oc_reenable(struct work_struct *work)
{
	struct mt6359p_oc *oc = container_of(to_delayed_work(work),
					    struct mt6359p_oc, work);

	enable_irq(oc->irq);
}

static irqreturn_t mt6359p_oc_irq(int irq, void *data)
{
	struct mt6359p_oc *oc = data;

	disable_irq_nosync(irq);
	if (regulator_is_enabled_regmap(oc->rdev) > 0) {
		mutex_lock(&oc->rdev->mutex);
		regulator_notifier_call_chain(oc->rdev,
					      REGULATOR_EVENT_OVER_CURRENT,
					      NULL);
		mutex_unlock(&oc->rdev->mutex);
	}
	schedule_delayed_work(&oc->work, msecs_to_jiffies(oc->delay_ms));
	return IRQ_HANDLED;
}

static void mt6359p_oc_cancel(void *data)
{
	struct mt6359p_oc *oc = data;

	disable_irq(oc->irq);
	cancel_delayed_work_sync(&oc->work);
}

#ifdef CONFIG_MTK_ECCCI_DRIVER
/* Image field 0xaab is the selector also exposed by buck_vpu. Give
 * the modem path the actual regulator owner for conflict detection.
 */
int mt6359p_md1_vrf(struct device *dev, struct mt6877_md_rail *rf)
{
	struct regulator_dev *rdev;

	if (!dev || !dev->parent || !device_is_bound(dev) ||
	    !of_device_is_compatible(dev->of_node, "mediatek,mt6359p-regulator"))
		return -ENODEV;
	rdev = dev_get_drvdata(dev);
	if (!rdev || rdev->desc != &mt6359p_regs[3].desc)
		return -ENODEV;
	rf->rdev = rdev;
	return mt6359p_md1_boot_selector(dev->parent, &rf->boot);
}
#endif

static int mt6359p_regulator_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct regulator_config cfg = { .dev = dev };
	const struct regulator_desc *desc;
	struct mt6359p_oc *oc;
	unsigned int i, swcid;
	int ret;

	cfg.regmap = dev_get_regmap(dev->parent, NULL);
	if (!cfg.regmap)
		return -EPROBE_DEFER;
	if (!dev->of_node)
		return -ENODEV;

	ret = regmap_read(cfg.regmap, MT6359P_SWCID, &swcid);
	if (ret)
		return ret;
	dev_dbg(dev, "PMIC revision %#x\n", swcid);

	oc = devm_kcalloc(dev, ARRAY_SIZE(mt6359p_regs), sizeof(*oc),
			  GFP_KERNEL);
	if (!oc)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(mt6359p_regs); i++, oc++) {
		desc = &mt6359p_regs[i].desc;
		cfg.driver_data = oc;
		oc->rdev = devm_regulator_register(dev, desc, &cfg);
		if (IS_ERR(oc->rdev)) {
			dev_err(dev, "%s registration failed: %ld\n",
				desc->name, PTR_ERR(oc->rdev));
			return PTR_ERR(oc->rdev);
		}
		mt6877_apply_ops(oc->rdev);
#ifdef CONFIG_MTK_ECCCI_DRIVER
		if (desc->vsel_reg == 0x14ac)
			platform_set_drvdata(pdev, oc->rdev);
#endif
		if (of_property_match_string(dev->of_node, "interrupt-names",
					     desc->name) < 0)
			continue;

		oc->irq = platform_get_irq_byname(pdev, desc->name);
		if (oc->irq < 0)
			return oc->irq;
		INIT_DELAYED_WORK(&oc->work, mt6359p_oc_reenable);
		ret = devm_request_threaded_irq(dev, oc->irq, NULL,
						mt6359p_oc_irq, IRQF_TRIGGER_HIGH,
						desc->name, oc);
		if (ret)
			return ret;
		ret = devm_add_action_or_reset(dev, mt6359p_oc_cancel, oc);
		if (ret)
			return ret;
	}
	return 0;
}

static const struct of_device_id mt6359p_regulator_match[] = {
	{ .compatible = "mediatek,mt6359p-regulator" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6359p_regulator_match);

static struct platform_driver mt6359p_regulator_driver = {
	.driver = {
		.name = "mt6359p-regulator",
		.of_match_table = mt6359p_regulator_match,
	},
	.probe = mt6359p_regulator_probe,
};
module_platform_driver(mt6359p_regulator_driver);

MODULE_DESCRIPTION("MediaTek MT6359P regulators");
MODULE_LICENSE("GPL v2");
