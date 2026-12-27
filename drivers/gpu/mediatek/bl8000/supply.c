// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2021 MediaTek Inc.
 * BL8000 adaptation of drivers/gpu/mediatek/gpufreq/v1/mt6877/
 * mtk_gpufreq_plat.c. Only the two rails, six domains, two PLLs and
 * fixed-purpose gate, timestamp and idle controls of the factory board.
 */

#include <dt-bindings/clock/mt6877-clk.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/of_address.h>
#include <linux/regmap.h>
#include <linux/sizes.h>

#include "bl-gpu.h"

#define MFG_STATUS	0xef8
#define MFG_STATUS_2	0xefc
#define MFG_ALL		GENMASK(5, 0)
#define MFG_SEL		0x120
#define MFG_SET		0x124
#define MFG_CLR		0x128
#define MFG_SEL_MAIN	BIT(18)
#define MFG_SEL_SUB	BIT(19)
#define MFG_SEL_MASK	(MFG_SEL_MAIN | MFG_SEL_SUB)
#define MFG_PLL1	0x0c
#define MFG_PLL4	0x3c
#define PCW_MASK	GENMASK(21, 0)
#define DIV_MASK	GENMASK(26, 24)
#define PLL_CHANGE	BIT(31)
#define POWER_TRIP	BIT(19)
#define POWER_STATUS	0x600

struct bl_clock_spec {
	const char *name;
	const char *compatible;
	u32 id;
};

#define TOP_CLK(n, i)	{ n, "mediatek,mt6877-topckgen", i }
#define PG_CLK(n)	{ "mtcmos_mfg" #n, "mediatek,mt6877-scpsys", n }

static const struct bl_clock_spec clock_specs[] = {
	TOP_CLK("clk_mux", 181),
	TOP_CLK("clk_main_parent", 0),
	TOP_CLK("clk_sub_parent", 119),
	TOP_CLK("clk_pll4", 1),
	{ "subsys_bg3d", "mediatek,mt6877-mfgcfg", 0 },
	PG_CLK(0), PG_CLK(1), PG_CLK(2), PG_CLK(3), PG_CLK(4), PG_CLK(5),
};

static bool bl_supply_node(struct device_node *np, const char *prop,
			   const char *name, const char *path)
{
	struct device_node *rail, *expected;
	const char *label;
	bool valid;

	rail = of_parse_phandle(np, prop, 0);
	expected = of_find_node_by_path(path);
	valid = rail && rail == expected && of_device_is_available(rail) &&
		!of_property_read_string(rail, "regulator-name", &label) &&
		!strcmp(label, name);
	of_node_put(expected);
	of_node_put(rail);
	return valid;
}

static int bl_region(struct device *dev, const char *name,
		     resource_size_t base, void __iomem **dest)
{
	struct device_node *node;
	struct resource res;
	int ret;

	node = of_find_compatible_node(NULL, NULL, name);
	if (!node)
		return -ENODEV;
	ret = of_address_to_resource(node, 0, &res);
	if (!ret && (res.start != base || resource_size(&res) != SZ_4K ||
		     !of_device_is_available(node)))
		ret = -EINVAL;
	of_node_put(node);
	if (ret)
		return ret;
	/* Shared syscons. The bound clock providers own the resources. */
	*dest = devm_ioremap(dev, res.start, SZ_4K);
	return *dest ? 0 : -ENOMEM;
}

static void bl_clock_put(void *clk)
{
	clk_put(clk);
}

/* The secondary mux uses TOPCKGEN factor 67, not the root clock itself.
 * Get a consumer handle from the same verified TOPCKGEN provider as the
 * clk_sub_parent entry. This takes no prepare or enable reference.
 */
static int bl_get_park_clock(struct bl_gpu_hw *hw,
			     const struct of_phandle_args *provider)
{
	struct of_phandle_args ref = *provider;

	ref.args[0] = CLK_TOP_TCK_26M_MX9_CK;
	hw->park_26m = of_clk_get_from_provider(&ref);
	if (IS_ERR(hw->park_26m))
		return PTR_ERR(hw->park_26m);
	return devm_add_action_or_reset(hw->dev, bl_clock_put, hw->park_26m);
}

int bl_gpu_resources(struct bl_gpu_hw *hw, struct device *dev)
{
	struct device_node *np = dev->of_node;
	struct of_phandle_args spec;
	unsigned int i;
	int ret;

	BUILD_BUG_ON(ARRAY_SIZE(clock_specs) != BL_NR_CLK);
	if (!np || of_property_count_strings(np, "clock-names") != BL_NR_CLK ||
	    of_count_phandle_with_args(np, "clocks", "#clock-cells") != BL_NR_CLK)
		return -EINVAL;
	if (!bl_supply_node(np, "_vgpu-supply", "vproc2",
		"/pwrap@10026000/mt6359-pmic/mt6359regulator/buck_vproc2") ||
	    !bl_supply_node(np, "_vsram_gpu-supply", "vsram_md",
		"/pwrap@10026000/mt6359-pmic/mt6359regulator/ldo_vsram_md"))
		return -EINVAL;

	spin_lock_init(&hw->parking);
	hw->dev = dev;
	for (i = 0; i < BL_NR_CLK; i++) {
		const struct bl_clock_spec *c = &clock_specs[i];
		struct device_node *provider;

		if (of_property_match_string(np, "clock-names", c->name) != i)
			return -EINVAL;
		ret = of_parse_phandle_with_args(np, "clocks", "#clock-cells",
						  i, &spec);
		if (ret)
			return ret;
		provider = of_find_compatible_node(NULL, NULL, c->compatible);
		if (spec.np != provider || spec.args_count != 1 ||
		    spec.args[0] != c->id ||
		    !of_device_is_available(spec.np))
			ret = -EINVAL;
		if (!ret && i == BL_SUB)
			ret = bl_get_park_clock(hw, &spec);
		of_node_put(provider);
		of_node_put(spec.np);
		if (ret)
			return ret;
		hw->clk[i] = devm_clk_get(dev, c->name);
		if (IS_ERR(hw->clk[i]))
			return PTR_ERR(hw->clk[i]);
	}
	ret = bl_region(dev, "mediatek,mt6877-topckgen", 0x10000000, &hw->top);
	if (ret)
		return ret;
	ret = bl_region(dev, "mediatek,mt6877-gpu_pll_ctrl", 0x13fa0000, &hw->pll);
	if (ret)
		return ret;
	ret = bl_region(dev, "mediatek,mt6877-mfgcfg", 0x13fbf000, &hw->mfg);
	if (ret)
		return ret;
	ret = bl_region(dev, "mediatek,mt6877-scpsys", 0x10006000, &hw->spm);
	if (ret)
		return ret;
	return bl_region(dev, "mediatek,mt6877-infracfg_ao", 0x10001000, &hw->infra);
}

static int bl_rail_error(struct notifier_block *nb, unsigned long event,
			 void *ignored)
{
	if (event & (REGULATOR_EVENT_OVER_CURRENT | REGULATOR_EVENT_OVER_TEMP |
		     REGULATOR_EVENT_UNDER_VOLTAGE | REGULATOR_EVENT_FAIL |
		     REGULATOR_EVENT_FORCE_DISABLE))
		bl_gpu_fault();
	return NOTIFY_OK;
}

static int bl_uV(struct regulator *reg, int uv)
{
	int actual = regulator_get_voltage(reg);

	if (actual < 0)
		return actual;
	return actual == uv ? 0 : -EIO;
}

static int bl_rails_match(struct bl_gpu_hw *hw, const struct bl_gpu_opp *p)
{
	int ret;

	if (regulator_is_enabled(hw->core) != 1 ||
	    regulator_is_enabled(hw->sram) != 1)
		return -EIO;
	ret = bl_uV(hw->core, p->core_uv);
	if (ret)
		return ret;
	return bl_uV(hw->sram, p->sram_uv);
}

/*
 * MT6359P range regulators report the DA mirror in get_voltage_sel().
 * For an exclusive, disabled output preserve the programmed VSEL instead.
 * Both board rails have a linear, unshifted seven-bit selector. Read only
 * the selector advertised by the provider, never write through regmap.
 */
static int bl_cold_uv(struct regulator *rail)
{
	struct regmap *map;
	unsigned int reg, mask, val;
	int ret;

	ret = regulator_is_enabled(rail);
	if (ret)
		return ret < 0 ? ret : -EBUSY;
	ret = regulator_get_hardware_vsel_register(rail, &reg, &mask);
	if (ret)
		return ret;
	if (mask != GENMASK(6, 0))
		return -EINVAL;
	map = regulator_get_regmap(rail);
	if (IS_ERR(map))
		return PTR_ERR(map);
	ret = regmap_read(map, reg, &val);
	if (ret)
		return ret;
	ret = regulator_list_voltage(rail, val & mask);
	return ret ? ret : -ERANGE;
}

static int bl_set_cold_uv(struct regulator *rail, int uv)
{
	int ret;

	ret = regulator_is_enabled(rail);
	if (ret)
		return ret < 0 ? ret : -EBUSY;
	ret = regulator_set_voltage(rail, uv, uv);
	if (ret)
		return ret;
	ret = bl_cold_uv(rail);
	if (ret < 0 || ret == uv)
		return ret < 0 ? ret : 0;

	/* Repeated set_voltage requests may reuse a cached consumer vote. */
	ret = regulator_sync_voltage(rail);
	if (ret)
		return ret;
	ret = bl_cold_uv(rail);
	if (ret < 0)
		return ret;
	return ret == uv ? 0 : -EIO;
}

static int bl_rails_start(struct bl_gpu_hw *hw, const struct bl_gpu_opp *p)
{
	struct regulator *rail;
	int ret;

	/* No dummy rails or adoption of an already powered external owner. */
	hw->power_step = "core_get";
	rail = regulator_get_exclusive(hw->dev, "_vgpu");
	if (IS_ERR(rail))
		return PTR_ERR(rail);
	hw->core = rail;
	hw->power_step = "sram_get";
	rail = regulator_get_exclusive(hw->dev, "_vsram_gpu");
	if (IS_ERR(rail))
		return PTR_ERR(rail);
	hw->sram = rail;
	hw->power_step = "core_cold";
	ret = bl_cold_uv(hw->core);
	if (ret < 0)
		return ret;
	hw->old_core_uv = ret;
	hw->power_step = "sram_cold";
	ret = bl_cold_uv(hw->sram);
	if (ret < 0)
		return ret;
	hw->old_sram_uv = ret;
	hw->power_step = "rail_notify";
	hw->core_nb.notifier_call = bl_rail_error;
	hw->sram_nb.notifier_call = bl_rail_error;
	ret = regulator_register_notifier(hw->core, &hw->core_nb);
	if (ret)
		return ret;
	hw->core_notify = true;
	ret = regulator_register_notifier(hw->sram, &hw->sram_nb);
	if (ret)
		return ret;
	hw->sram_notify = true;

	/* Program the cold floor while both outputs are still off. */
	hw->power_step = "core_vote";
	hw->vote_core = true;
	ret = bl_set_cold_uv(hw->core, p->core_uv);
	if (ret)
		return ret;
	hw->power_step = "sram_vote";
	hw->vote_sram = true;
	ret = bl_set_cold_uv(hw->sram, p->sram_uv);
	if (ret)
		return ret;
	/* +78f020..+78f034: VGPU first, then VSRAM_GPU. */
	/* Regulator lookup and programming can sleep. A trip or a stale
	 * cooling sample must stop this transition before the next output.
	 */
	hw->power_step = "core_limits";
	ret = bl_gpu_check_raise(BL_GPU_FLOOR_IDX);
	if (ret)
		return ret;
	hw->power_step = "core_enable";
	ret = regulator_enable(hw->core);
	if (ret)
		return ret;
	hw->core_on = true;
	hw->power_step = "sram_limits";
	ret = bl_gpu_check_raise(BL_GPU_FLOOR_IDX);
	if (ret)
		return ret;
	hw->power_step = "sram_enable";
	ret = regulator_enable(hw->sram);
	if (ret)
		return ret;
	hw->sram_on = true;
	hw->power_step = "rail_check";
	return bl_rails_match(hw, p);
}

static int bl_rails_stop(struct bl_gpu_hw *hw)
{
	int ret;

	/* Leave the preceding stage intact when a disable failed. */
	if (hw->sram_on) {
		ret = regulator_disable(hw->sram);
		if (ret)
			return ret;
		hw->sram_on = false;
	}
	if (hw->vote_sram && regulator_is_enabled(hw->sram) != 0)
		return -EIO;
	if (hw->core_on) {
		ret = regulator_disable(hw->core);
		if (ret)
			return ret;
		hw->core_on = false;
	}
	if (hw->vote_core && regulator_is_enabled(hw->core) != 0)
		return -EIO;
	if (hw->vote_sram) {
		ret = bl_set_cold_uv(hw->sram, hw->old_sram_uv);
		if (ret)
			return ret;
		hw->vote_sram = false;
	}
	if (hw->vote_core) {
		ret = bl_set_cold_uv(hw->core, hw->old_core_uv);
		if (ret)
			return ret;
		hw->vote_core = false;
	}
	if (hw->sram_notify) {
		regulator_unregister_notifier(hw->sram, &hw->sram_nb);
		hw->sram_notify = false;
	}
	if (hw->core_notify) {
		regulator_unregister_notifier(hw->core, &hw->core_nb);
		hw->core_notify = false;
	}
	if (hw->sram)
		regulator_put(hw->sram);
	if (hw->core)
		regulator_put(hw->core);
	hw->sram = NULL;
	hw->core = NULL;
	return 0;
}

/* Voltage slopes and rail order from +791660..+791778. */
static int bl_one_voltage(struct regulator *r, int old, int uv, bool core)
{
	unsigned int slope = uv > old ? (core ? 10000 : 12500) : 5000;
	unsigned int settle = abs(uv - old) / slope + (core ? 9 : 8);
	int ret;

	if (old == uv)
		return bl_uV(r, uv);
	ret = regulator_set_voltage(r, uv, uv);
	if (ret)
		return ret;
	usleep_range(settle, settle + 10);
	return bl_uV(r, uv);
}

/* The floor may be 200 mV below VSRAM. Do not jump over intermediate
 * OPPs on rail changes. Adjacent pairs have been checked at table load.
 */
static int bl_voltage_path(struct bl_gpu_hw *hw,
			   const struct bl_gpu_opp *t, int old, int idx)
{
	int step = idx < old ? -1 : 1;
	int ret;

	while (old != idx) {
		const struct bl_gpu_opp *a = &t[old], *b = &t[old + step];

		if (step < 0) {
			ret = bl_gpu_check_raise(old + step);
			if (!ret)
				ret = bl_one_voltage(hw->sram, a->sram_uv, b->sram_uv,
						     false);
			if (!ret)
				ret = bl_gpu_check_raise(old + step);
			if (!ret)
				ret = bl_one_voltage(hw->core, a->core_uv, b->core_uv, true);
		} else {
			ret = bl_one_voltage(hw->core, a->core_uv, b->core_uv, true);
			if (!ret)
				ret = bl_one_voltage(hw->sram, a->sram_uv, b->sram_uv, false);
		}
		if (ret)
			return ret;
		old += step;
	}
	return 0;
}

static bool bl_domains(struct bl_gpu_hw *hw, unsigned int mask)
{
	u32 first = readl(hw->spm + MFG_STATUS);
	u32 second = readl(hw->spm + MFG_STATUS_2);

	return first != U32_MAX && second != U32_MAX &&
	       (first & MFG_ALL) == mask && (second & MFG_ALL) == mask;
}

static int bl_clk_on(struct bl_gpu_hw *hw, unsigned int id)
{
	int ret;

	if (hw->clocks & BIT(id))
		return -EBUSY;
	ret = clk_prepare_enable(hw->clk[id]);

	if (!ret)
		hw->clocks |= BIT(id);
	return ret;
}

static void bl_clk_off(struct bl_gpu_hw *hw, unsigned int id)
{
	if (hw->clocks & BIT(id)) {
		clk_disable_unprepare(hw->clk[id]);
		hw->clocks &= ~BIT(id);
	}
}

/* TOPCKGEN factors and gates can be registered as orphans in 4.19.
 * Check the complete topology before enabling a rail or changing PCW.
 * Query the always-on reference only, never read a cold MFG PLL.
 */
static int bl_clock_tree(struct bl_gpu_hw *hw)
{
	struct clk *main = clk_get_parent(hw->clk[BL_MAIN]);
	struct clk *alt = clk_get_parent(hw->clk[BL_PLL4]);
	struct clk *gate = clk_get_parent(hw->clk[BL_GATE]);
	struct clk *root = clk_get_parent(hw->park_26m);
	u32 sel;

	if (!main || !alt || !gate || !root || clk_is_match(main, alt) ||
	    !clk_is_match(clk_get_parent(main), root) ||
	    !clk_is_match(clk_get_parent(alt), root) ||
	    !clk_is_match(clk_get_parent(gate), hw->clk[BL_MUX]) ||
	    clk_get_rate(root) != 26000000 ||
	    clk_get_rate(hw->park_26m) != 26000000)
		return -ENODEV;
	hw->sub_mux = clk_get_parent(hw->clk[BL_SUB]);
	if (!hw->sub_mux ||
	    !clk_has_parent(hw->sub_mux, hw->park_26m) ||
	    !clk_has_parent(hw->sub_mux, hw->clk[BL_PLL4]))
		return -ENODEV;
	hw->old_sub = clk_get_parent(hw->sub_mux);
	hw->old_parent = clk_get_parent(hw->clk[BL_MUX]);
	sel = readl(hw->top + MFG_SEL);
	if (sel == U32_MAX)
		return -EIO;
	hw->old_sel = sel & MFG_SEL_MASK;
	if (!clk_is_match(hw->old_sub, sel & MFG_SEL_SUB ?
			  hw->clk[BL_PLL4] : hw->park_26m) ||
	    !clk_is_match(hw->old_parent, sel & MFG_SEL_MAIN ?
			  hw->clk[BL_MAIN] : hw->clk[BL_SUB]))
		return -EIO;
	return 0;
}

static int bl_mux(struct bl_gpu_hw *hw, unsigned int next)
{
	u32 expected = next == BL_MAIN ? MFG_SEL_MAIN : 0;
	int ret;

	ret = clk_set_parent(hw->clk[BL_MUX], hw->clk[next]);
	if (ret)
		return ret;
	if (!clk_is_match(clk_get_parent(hw->clk[BL_MUX]), hw->clk[next]))
		return -EIO;
	return (readl(hw->top + MFG_SEL) & MFG_SEL_MAIN) == expected ? 0 : -EIO;
}

void bl_gpu_park_lock(struct bl_gpu_hw *hw, unsigned long *flags)
{
	spin_lock_irqsave(&hw->parking, *flags);
}

void bl_gpu_park_unlock(struct bl_gpu_hw *hw, unsigned long *flags)
{
	spin_unlock_irqrestore(&hw->parking, *flags);
}

/*
 * +78e8c8. Only temporary selections use TOPCKGEN SET/CLR. Both parents
 * are prepared before entering JM. A complete transaction always returns
 * to the main source expected by CCF. No sleeping operation under this lock.
 */
int bl_gpu_park(struct bl_gpu_hw *hw, int source)
{
	u32 wanted;

	lockdep_assert_held(&hw->parking);
	switch (source) {
	case 0:
		writel(MFG_SEL_MAIN, hw->top + MFG_SET);
		writel(MFG_SEL_SUB, hw->top + MFG_CLR);
		wanted = MFG_SEL_MAIN;
		break;
	case 1:
		writel(MFG_SEL_SUB, hw->top + MFG_SET);
		writel(MFG_SEL_MAIN, hw->top + MFG_CLR);
		wanted = MFG_SEL_SUB;
		break;
	case 2:
		writel(MFG_SEL_SUB, hw->top + MFG_CLR);
		writel(MFG_SEL_MAIN, hw->top + MFG_CLR);
		wanted = 0;
		break;
	default:
		return -EINVAL;
	}
	if ((readl(hw->top + MFG_SEL) & MFG_SEL_MASK) != wanted) {
		WRITE_ONCE(hw->fault, true);
		return -EIO;
	}
	return 0;
}

static u32 bl_pcw(const struct bl_gpu_opp *opp)
{
	u32 scaled = ((opp->khz / 100) << opp->divider) << 14;

	return (opp->divider << 24) | ((scaled / 26 + 5) / 10);
}

static u32 bl_khz(u32 pll)
{
	u32 divider = (pll & DIV_MASK) >> 24;
	u32 pcw = pll & PCW_MASK;

	return ((((pcw * 10 + 5) * 26) >> 14) >> divider) * 100;
}

static int bl_program(struct bl_gpu_hw *hw, u32 pcw)
{
	u32 val;

	val = readl(hw->pll + MFG_PLL1);
	val = (val & ~(DIV_MASK | PCW_MASK)) | (pcw & (DIV_MASK | PCW_MASK));
	writel(PLL_CHANGE | val, hw->pll + MFG_PLL1);
	udelay(20);
	val = readl(hw->pll + MFG_PLL1);
	return (val & (DIV_MASK | PCW_MASK)) ==
	       (pcw & (DIV_MASK | PCW_MASK)) ? 0 : -EIO;
}

/* In 4.19 clk_get_rate() recalculates from the requested clock down.
 * Refresh the actual MFGPLL1 provider, not only its 1:1 TOPCKGEN child.
 * This must be done with the domains on and outside the shader lock.
 */
static int bl_sync_ccf(struct bl_gpu_hw *hw, u32 khz)
{
	struct clk *pll = clk_get_parent(hw->clk[BL_MAIN]);
	unsigned long hz;

	if (IS_ERR_OR_NULL(pll))
		return -ENODEV;
	hz = clk_get_rate(pll);
	if (khz && (!hz || abs((long)hz - khz * 1000L) > 250))
		return -EIO;
	return clk_get_rate(hw->clk[BL_MAIN]) == hz ? 0 : -EIO;
}

static int bl_switch(struct bl_gpu_hw *hw, const struct bl_gpu_opp *opp)
{
	unsigned long flags;
	u32 before, after;
	int ret, restore;

	if (!bl_domains(hw, MFG_ALL) || !hw->rates_owned)
		return -EIO;
	ret = bl_clk_on(hw, BL_PLL4);
	if (ret)
		return ret;
	bl_gpu_park_lock(hw, &flags);
	before = readl(hw->pll + MFG_PLL1) & ~PLL_CHANGE;
	if (READ_ONCE(hw->fault) ||
	    (readl(hw->top + MFG_SEL) & MFG_SEL_MASK) != MFG_SEL_MAIN) {
		ret = -EIO;
		goto out;
	}
	/* CONFIG_MTK_FREQ_HOPPING=n: park only on a verified live PLL4. */
	if (!(readl(hw->pll + 0x38) & BIT(0)) ||
	    !bl_khz(readl(hw->pll + MFG_PLL4)) ||
	    bl_khz(readl(hw->pll + MFG_PLL4)) > BL_GPU_FLOOR_KHZ) {
		ret = -ENODEV;
		goto out;
	}
	ret = bl_gpu_park(hw, 1);
	if (!ret) {
		ret = bl_program(hw, bl_pcw(opp));
		after = readl(hw->pll + MFG_PLL1);
		if (!ret && bl_khz(after) != opp->khz)
			ret = -EIO;
		if (ret && bl_program(hw, before))
			WRITE_ONCE(hw->fault, true);
	}
	restore = bl_gpu_park(hw, 0);
	if (!ret)
		ret = restore;
out:
	bl_gpu_park_unlock(hw, &flags);
	/* Keep the parking clock alive on a failed return to the main PLL. */
	if ((readl(hw->top + MFG_SEL) & MFG_SEL_MASK) != MFG_SEL_SUB)
		bl_clk_off(hw, BL_PLL4);
	return ret ? ret : bl_sync_ccf(hw, opp->khz);
}

/* Only the fields held by this owner may change. A missing bank or a
 * dropped write must keep the snapshot live for a later stop retry.
 */
static int bl_mfg_field(struct bl_gpu_hw *hw, unsigned int off,
			u32 mask, u32 value)
{
	u32 old, new;

	if (!bl_domains(hw, MFG_ALL))
		return -EIO;
	old = readl(hw->mfg + off);
	if (old == U32_MAX)
		return -EIO;
	new = (old & ~mask) | (value & mask);
	writel(new, hw->mfg + off);
	old = readl(hw->mfg + off);
	if (old == U32_MAX || ((old ^ new) & mask))
		return -EIO;
	return 0;
}

/* +78f48c..+78f528, +78ea34. Change only the fields used on this board. */
static int bl_cg_setup(struct bl_gpu_hw *hw)
{
	u32 *v = hw->old_cg;

	if (!bl_domains(hw, MFG_ALL))
		return -EIO;
	v[0] = readl(hw->mfg + 0x20);
	v[1] = readl(hw->mfg + 0xb0);
	v[2] = readl(hw->mfg + 0x10);
	v[3] = readl(hw->mfg + 0x130);
	if (v[0] == U32_MAX || v[1] == U32_MAX ||
	    v[2] == U32_MAX || v[3] == U32_MAX)
		return -EIO;
	hw->saved_cg = true;
	if (bl_mfg_field(hw, 0x20, 0x03c00000, 0x03c00000) ||
	    bl_mfg_field(hw, 0xb0, 0x00300500, 0) ||
	    bl_mfg_field(hw, 0x10, 0x807f, 0x803f) ||
	    bl_mfg_field(hw, 0x130, 3, 3))
		return -EIO;
	return 0;
}

static int bl_cg_restore(struct bl_gpu_hw *hw)
{
	u32 *v = hw->old_cg;

	if (bl_mfg_field(hw, 0x130, 3, v[3]) ||
	    bl_mfg_field(hw, 0x10, 0x807f, v[2]) ||
	    bl_mfg_field(hw, 0xb0, 0x00300500, v[1]) ||
	    bl_mfg_field(hw, 0x20, 0x03c00000, v[0]))
		return -EIO;
	hw->saved_cg = false;
	return 0;
}

static int bl_quiet_bus(struct bl_gpu_hw *hw)
{
	u32 val;
	int ret, sel, query;

	/* +78ea64..+78eac0. Only sample the fixed MFG bus idle bit. */
	if (!bl_domains(hw, MFG_ALL))
		return -EIO;
	if (!hw->saved_idle) {
		hw->idle_query = readl(hw->mfg + 0xb4);
		hw->idle_sel = readl(hw->mfg + 0x170);
		if (hw->idle_query == U32_MAX || hw->idle_sel == U32_MAX)
			return -EIO;
		hw->saved_idle = true;
	}
	ret = bl_mfg_field(hw, 0xb4, 3, 1);
	if (!ret)
		ret = bl_mfg_field(hw, 0x170, 0xff, 3);
	if (!ret)
		ret = readl_poll_timeout(hw->mfg + 0x178, val,
					 val != U32_MAX && (val & BIT(2)),
					 10, 50000);
	/* Try both restorations even after a failed selection or timeout.
	 * Preserve the original bits across retries, not the last query.
	 */
	sel = bl_mfg_field(hw, 0x170, 0xff, hw->idle_sel);
	query = bl_mfg_field(hw, 0xb4, 3, hw->idle_query);
	if (sel || query)
		return -EIO;
	hw->saved_idle = false;
	return ret;
}

int bl_gpu_health(struct bl_gpu_hw *hw, const struct bl_gpu_opp *opp)
{
	unsigned long flags;
	int ret;
	u32 sel, pll;

	if (READ_ONCE(hw->fault) || !bl_domains(hw, MFG_ALL) ||
	    (readl(hw->infra + POWER_STATUS) & POWER_TRIP))
		return -EIO;
	bl_gpu_park_lock(hw, &flags);
	sel = readl(hw->top + MFG_SEL) & MFG_SEL_MASK;
	pll = readl(hw->pll + MFG_PLL1);
	bl_gpu_park_unlock(hw, &flags);
	if (sel != MFG_SEL_MAIN || (pll & (DIV_MASK | PCW_MASK)) != bl_pcw(opp) ||
	    bl_khz(pll) != opp->khz)
		return -EIO;
	ret = bl_rails_match(hw, opp);
	return ret;
}

int bl_gpu_power_up(struct bl_gpu_hw *hw, const struct bl_gpu_opp *opp)
{
	static const char * const pg[] = { "mfg0", "mfg1", "mfg2",
					   "mfg3", "mfg4", "mfg5" };
	unsigned int i;
	int ret;

	hw->power_step = "ownership";
	if (hw->core || hw->sram || hw->clocks || hw->nr_pg)
		return -EBUSY;
	hw->power_step = "spm";
	if (!bl_domains(hw, 0) || (readl(hw->infra + POWER_STATUS) & POWER_TRIP))
		return -EBUSY;
	hw->power_step = "clock_tree";
	ret = bl_clock_tree(hw);
	if (ret)
		return ret;
	WRITE_ONCE(hw->fault, false);
	ret = bl_rails_start(hw, opp);
	if (ret)
		return ret;
	BUILD_BUG_ON(ARRAY_SIZE(pg) != BL_NR_CLK - BL_PG0);
	for (i = 0; i < ARRAY_SIZE(pg); i++) {
		hw->power_step = "domain_limits";
		ret = bl_gpu_check_raise(BL_GPU_FLOOR_IDX);
		if (ret)
			return ret;
		hw->power_step = pg[i];
		ret = bl_clk_on(hw, BL_PG0 + i);
		if (ret)
			return ret;
		hw->nr_pg++;
		if (!bl_domains(hw, GENMASK(i, 0)))
			return -EIO;
	}

	hw->power_step = "pll_claim";
	ret = clk_rate_exclusive_get(hw->clk[BL_MAIN]);
	if (ret)
		return ret;
	ret = clk_rate_exclusive_get(hw->clk[BL_PLL4]);
	if (ret) {
		clk_rate_exclusive_put(hw->clk[BL_MAIN]);
		return ret;
	}
	hw->rates_owned = true;
	/* Set the idle muxes before preparing them. The inherited secondary
	 * source can be PLL4, whose rate is not a verified parking rate.
	 */
	hw->parent_saved = true;
	hw->power_step = "park";
	ret = clk_set_parent(hw->sub_mux, hw->park_26m);
	if (ret)
		return ret;
	if (!clk_is_match(clk_get_parent(hw->sub_mux), hw->park_26m) ||
	    (readl(hw->top + MFG_SEL) & MFG_SEL_SUB))
		return -EIO;
	ret = bl_mux(hw, BL_SUB);
	if (ret)
		return ret;
	hw->power_step = "mux_enable";
	ret = bl_clk_on(hw, BL_MUX);
	if (ret)
		return ret;
	hw->power_step = "pll_enable";
	ret = bl_clk_on(hw, BL_MAIN);
	if (ret)
		return ret;
	hw->old_pcw = readl(hw->pll + MFG_PLL1) & ~PLL_CHANGE;
	if (hw->old_pcw == (U32_MAX & ~PLL_CHANGE))
		return -EIO;
	hw->have_pcw = true;
	/* Program the floor on the parked, gated domain before opening BG3D. */
	hw->power_step = "pll_program";
	ret = bl_program(hw, bl_pcw(opp));
	if (ret)
		return ret;
	hw->power_step = "pll_readback";
	ret = bl_sync_ccf(hw, opp->khz);
	if (ret)
		return ret;
	hw->power_step = "gate_limits";
	ret = bl_gpu_check_raise(BL_GPU_FLOOR_IDX);
	if (ret)
		return ret;
	hw->power_step = "bg3d";
	ret = bl_clk_on(hw, BL_GATE);
	if (ret)
		return ret;
	hw->power_step = "mux_main";
	ret = bl_mux(hw, BL_MAIN);
	if (ret)
		return ret;
	hw->power_step = "cg_setup";
	ret = bl_cg_setup(hw);
	if (ret)
		return ret;
	hw->idx = BL_GPU_FLOOR_IDX;
	hw->power_step = "readback";
	ret = bl_gpu_health(hw, opp);
	if (!ret)
		hw->power_step = "ready";
	return ret;
}

int bl_gpu_power_down(struct bl_gpu_hw *hw)
{
	int ret;

	if (hw->clocks & BIT(BL_GATE)) {
		ret = bl_quiet_bus(hw);
		if (ret)
			return ret;
		if (hw->saved_cg) {
			ret = bl_cg_restore(hw);
			if (ret)
				return ret;
		}
		ret = bl_mux(hw, BL_SUB);
		if (ret)
			return ret;
		bl_clk_off(hw, BL_GATE);
	}
	if (hw->have_pcw) {
		if (!bl_domains(hw, MFG_ALL))
			return -EIO;
		ret = bl_program(hw, hw->old_pcw);
		if (ret)
			return ret;
		ret = bl_sync_ccf(hw, 0);
		if (ret)
			return ret;
		hw->have_pcw = false;
	}
	bl_clk_off(hw, BL_PLL4);
	bl_clk_off(hw, BL_MAIN);
	bl_clk_off(hw, BL_MUX);
	if (hw->parent_saved) {
		ret = clk_set_parent(hw->clk[BL_MUX], hw->old_parent);
		if (ret)
			return ret;
		ret = clk_set_parent(hw->sub_mux, hw->old_sub);
		if (ret)
			return ret;
		if (!clk_is_match(clk_get_parent(hw->clk[BL_MUX]), hw->old_parent) ||
		    !clk_is_match(clk_get_parent(hw->sub_mux), hw->old_sub) ||
		    (readl(hw->top + MFG_SEL) & MFG_SEL_MASK) != hw->old_sel)
			return -EIO;
		hw->parent_saved = false;
	}
	if (hw->rates_owned) {
		clk_rate_exclusive_put(hw->clk[BL_PLL4]);
		clk_rate_exclusive_put(hw->clk[BL_MAIN]);
		hw->rates_owned = false;
	}
	while (hw->nr_pg) {
		if (!bl_domains(hw, BIT(hw->nr_pg) - 1))
			return -EIO;
		bl_clk_off(hw, BL_PG0 + hw->nr_pg - 1);
		hw->nr_pg--;
		if (!bl_domains(hw, BIT(hw->nr_pg) - 1))
			return -EIO;
	}
	if ((hw->core_on || hw->sram_on) && !bl_domains(hw, 0))
		return -EBUSY;
	return bl_rails_stop(hw);
}

int bl_gpu_change(struct bl_gpu_hw *hw, const struct bl_gpu_opp *table,
		  unsigned int idx)
{
	const struct bl_gpu_opp *p;
	int ret;

	if (idx >= BL_GPU_MAX_OPPS || hw->idx >= BL_GPU_MAX_OPPS)
		return -EINVAL;
	ret = bl_gpu_health(hw, &table[hw->idx]);
	if (ret || idx == hw->idx)
		return ret;
	p = &table[idx];
	if (idx < hw->idx) {
		ret = bl_voltage_path(hw, table, hw->idx, idx);
		if (!ret)
			ret = bl_gpu_check_raise(idx);
		if (!ret)
			ret = bl_switch(hw, p);
	} else {
		ret = bl_switch(hw, p);
		if (!ret)
			ret = bl_voltage_path(hw, table, hw->idx, idx);
	}
	if (!ret)
		ret = bl_gpu_health(hw, p);
	if (!ret)
		hw->idx = idx;
	else
		WRITE_ONCE(hw->fault, true);
	return ret;
}
