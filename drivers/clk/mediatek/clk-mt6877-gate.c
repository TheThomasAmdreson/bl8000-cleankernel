// SPDX-License-Identifier: GPL-2.0-only
/* MT6877 INFRACFG_AO and peripheral clocks, BL8000 Image +63fba0..640220. */
#include <linux/mfd/syscon.h>
#include <linux/soc/mediatek/mt6877-ufs-reset.h>
#include <linux/of_platform.h>

#include "clk-mt6877.h"

struct mt6877_gate_desc {
	const char *name;
	const char *parent;
	u16 status;
	u16 clear;
	u16 set;
	u8 bit;
};

struct mt6877_gate_bank {
	const struct mt6877_gate_desc *desc;
	unsigned int num;
	bool inverted;
	bool explicit_mfg;
	struct mt6877_power_status power;
};

struct mt6877_gate {
	struct clk_hw hw;
	const struct mt6877_gate_desc *desc;
	const struct mt6877_gate_bank *bank;
	struct regmap *map;
	struct regmap *spm;
};

#define to_mt6877_gate(_hw) container_of(_hw, struct mt6877_gate, hw)

static bool mt6877_gate_accessible(const struct mt6877_gate *gate)
{
	if (gate->bank->explicit_mfg)
		return mt6877_mfg_accessible(gate->spm, &gate->bank->power);
	return mt6877_clk_powered(gate->spm, &gate->bank->power);
}

static int mt6877_gate_update(struct clk_hw *hw, bool on)
{
	struct mt6877_gate *gate = to_mt6877_gate(hw);
	const struct mt6877_gate_desc *d = gate->desc;
	bool set = on == gate->bank->inverted;
	u32 mask = BIT(d->bit);

	if (gate->bank->explicit_mfg && !mt6877_gate_accessible(gate))
		return -EHOSTDOWN;

	/* Audio and a few singleton gates have only one R/W register. */
	if (d->clear == d->set)
		return regmap_update_bits(gate->map, d->status, mask,
					  set ? mask : 0);

	return regmap_write(gate->map, set ? d->set : d->clear, mask);
}

static int mt6877_gate_enable(struct clk_hw *hw)
{
	return mt6877_gate_update(hw, true);
}

static void mt6877_gate_disable(struct clk_hw *hw)
{
	mt6877_gate_update(hw, false);
}

static int mt6877_gate_is_enabled(struct clk_hw *hw)
{
	struct mt6877_gate *gate = to_mt6877_gate(hw);
	unsigned int status;

	if (!mt6877_gate_accessible(gate))
		return 0;

	if (regmap_read(gate->map, gate->desc->status, &status))
		return 0;

	return !!(status & BIT(gate->desc->bit)) == gate->bank->inverted;
}

static void mt6877_gate_disable_unused(struct clk_hw *hw)
{
	struct mt6877_gate *gate = to_mt6877_gate(hw);
	struct clk_hw *parent = clk_hw_get_parent(hw);

	if (mt6877_gate_accessible(gate) &&
	    parent && clk_hw_is_enabled(parent))
		mt6877_gate_disable(hw);
}

static const struct clk_ops mt6877_gate_ops = {
	.enable = mt6877_gate_enable,
	.disable = mt6877_gate_disable,
	.is_enabled = mt6877_gate_is_enabled,
	.disable_unused = mt6877_gate_disable_unused,
};

static int mt6877_register_bank(struct platform_device *pdev,
				const struct mt6877_gate_bank *bank)
{
	struct device *dev = &pdev->dev;
	struct clk_hw_onecell_data *data;
	struct mt6877_gate *gates;
	struct regmap *map, *spm = NULL;
	unsigned int i;
	int ret;

	if (!bank)
		return -EINVAL;
	map = syscon_node_to_regmap(dev->of_node);
	if (IS_ERR(map))
		return PTR_ERR(map);

	if (bank->power.mask) {
		spm = syscon_regmap_lookup_by_phandle(dev->of_node, "pwr-regmap");
		if (IS_ERR(spm))
			return PTR_ERR(spm);
	}

	data = mt6877_alloc_clks(dev, bank->num);
	gates = devm_kcalloc(dev, bank->num, sizeof(*gates), GFP_KERNEL);
	if (!data || !gates)
		return -ENOMEM;

	for (i = 0; i < bank->num; i++) {
		const struct mt6877_gate_desc *d = &bank->desc[i];
		struct clk_init_data init = {
			.name = d->name,
			.ops = &mt6877_gate_ops,
			.parent_names = &d->parent,
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
		};

		/* In 4.19 orphan attachment and disable_unused both prepare
		 * the parent unconditionally with CLK_OPS_PARENT_ENABLE, then
		 * drop a reference even when a cold PLL rejected preparation.
		 * BG3D needs no parent for a status read. The owner brings
		 * up the MFG domains before the normal prepare/enable path.
		 */
		if (!bank->explicit_mfg)
			init.flags |= CLK_OPS_PARENT_ENABLE;
		gates[i].desc = d;
		gates[i].bank = bank;
		gates[i].map = map;
		gates[i].spm = spm;
		ret = mt6877_add_clk(dev, data, i, &gates[i].hw, &init);
		if (ret)
			return ret;
	}

	return devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get, data);
}

static int __maybe_unused mt6877_gate_probe(struct platform_device *pdev)
{
	return mt6877_register_bank(pdev, of_device_get_match_data(&pdev->dev));
}

/*
 * The peripheral drivers precede the core providers (initcall 3 vs. 3s).
 * CCF attaches each orphan when its named parent is registered.
 */
#define MT6877_GATE_DRIVER(_id)						\
	static struct platform_driver _id##_driver = {			\
		.probe = mt6877_gate_probe,				\
		.driver = {						\
			.name = "clk-mt6877-" #_id,			\
			.of_match_table = _id##_match,			\
			.suppress_bind_attrs = true,			\
		},							\
	};								\
	static int __init clk_mt6877_##_id##_init(void)			\
	{								\
		return platform_driver_register(&_id##_driver);		\
	}								\
	arch_initcall(clk_mt6877_##_id##_init)

#include "clk-mt6877-banks.h"

/* INFRACFG_AO is a syscon, not a simple-bus. The normal OF walk stops
 * here, leaving all three UFS reset consumers deferred indefinitely.
 * Register only the checked child. Registering it performs no pulse.
 */
static void mt6877_ifrao_reset_child(struct platform_device *pdev)
{
	struct device_node *child;

	if (!IS_ENABLED(CONFIG_RESET_TI_SYSCON))
		return;
	child = of_get_child_by_name(pdev->dev.of_node, "reset-controller");
	if (!child || !of_device_is_available(child) ||
	    of_node_check_flag(child, OF_POPULATED))
		goto out;
	if (!mt6877_ufs_reset_bank(child)) {
		dev_warn(&pdev->dev, "unexpected reset provider layout\n");
		goto out;
	}
	if (!of_platform_device_create(child, NULL, &pdev->dev) &&
	    !of_node_check_flag(child, OF_POPULATED))
		dev_err(&pdev->dev, "UFS reset provider creation failed\n");
out:
	of_node_put(child);
}

int mt6877_ifrao_probe(struct platform_device *pdev)
{
	int ret = mt6877_register_bank(pdev, &ifrao_bank);

	if (!ret)
		mt6877_ifrao_reset_child(pdev);
	return ret;
}

/*
 * +1d87ad8 maps internal syss indices to the same gates as these banks.
 * Use DT power-clock IDs here instead. DISP has two separate banks.
 */
static const struct {
	u8 pg;
	const struct mt6877_gate_bank *bank;
} mt6877_monitors[] = {
#ifdef CONFIG_COMMON_CLK_MT6877_AUDIOSYS
	{ CLK_PG_AUDIO, &audsys_bank },
#endif
#ifdef CONFIG_COMMON_CLK_MT6877_CAM
	{ CLK_PG_CAM, &cam_m_bank },
	{ CLK_PG_CAM_RAWA, &cam_ra_bank },
	{ CLK_PG_CAM_RAWB, &cam_rb_bank },
#endif
#ifdef CONFIG_COMMON_CLK_MT6877_IMG
	{ CLK_PG_ISP0, &imgsys1_bank },
	{ CLK_PG_ISP1, &imgsys2_bank },
#endif
#ifdef CONFIG_COMMON_CLK_MT6877_IPESYS
	{ CLK_PG_IPE, &ipe_bank },
#endif
#ifdef CONFIG_COMMON_CLK_MT6877_MDPSYS
	{ CLK_PG_DISP, &mdp_bank },
#endif
#ifdef CONFIG_COMMON_CLK_MT6877_MFGCFG
	{ CLK_PG_MFG0, &mfgcfg_bank },
#endif
#ifdef CONFIG_COMMON_CLK_MT6877_DISPSYS
	{ CLK_PG_DISP, &mm_bank },
#endif
#ifdef CONFIG_COMMON_CLK_MT6877_VDE
	{ CLK_PG_VDEC, &vde2_bank },
#endif
#ifdef CONFIG_COMMON_CLK_MT6877_VEN
	{ CLK_PG_VENC, &ven1_bank },
#endif
	{ }
};

int mt6877_check_swcg(struct device *dev, u8 id)
{
	const struct mt6877_gate_bank *bank;
	unsigned int i, j;
	struct clk *clk;
	int ret = 0;

	for (i = 0; mt6877_monitors[i].bank; i++) {
		if (mt6877_monitors[i].pg != id)
			continue;

		bank = mt6877_monitors[i].bank;
		for (j = 0; j < bank->num; j++) {
			clk = __clk_lookup(bank->desc[j].name);
			if (clk && __clk_get_enable_count(clk)) {
				dev_err(dev, "%s still enabled for PG %u\n",
					bank->desc[j].name, id);
				ret = -EBUSY;
			}
		}
	}
	return ret;
}
