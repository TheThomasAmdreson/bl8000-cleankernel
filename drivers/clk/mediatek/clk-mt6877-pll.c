// SPDX-License-Identifier: GPL-2.0-only
/* BL8000 Image +63eeb8..63fba0, +641900, +641bd4, +792cdc. */
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/mfd/syscon.h>

#include "clk-mt6877.h"

#define PLL_PWR_ON	BIT(0)
#define PLL_ISO		BIT(1)
#define PLL_EN		BIT(0)
#define PLL_RST_BAR	BIT(23)
#define PLL_POSTDIV	GENMASK(26, 24)
#define PLL_PCW_CHG	BIT(31)
#define PLL_FMIN	1500000000UL
#define PLL_FMAX	3800000000UL
#define PLL_PCW_INT	8

struct mt6877_pll_desc {
	const char *name;
	u16 con0;
	u16 power;
	u16 divider;
	u16 pcw;
	u8 pcw_bits;
	u8 tuner_bit;
	bool reset;
	bool critical;
};

struct mt6877_pll {
	struct clk_hw hw;
	void __iomem *base;
	const struct mt6877_pll_desc *desc;
	struct regmap *spm;
};

#define to_mt6877_pll(_hw) container_of(_hw, struct mt6877_pll, hw)

/*
 * The two APMIXED tables only differ at slot 4. In the LP5 table both
 * divider and PCW still point to 0x30c even though CON0 moves to 0x370.
 */
static const struct mt6877_pll_desc apmixed_plls[] = {
	[CLK_APMIXED_ARMPLL_LL] = {
		"armpll_ll", 0x208, 0x214, 0x20c, 0x20c, 22, 0, false, true },
	[CLK_APMIXED_ARMPLL_BL] = {
		"armpll_bl", 0x218, 0x224, 0x21c, 0x21c, 22, 0, false, true },
	[CLK_APMIXED_CCIPLL] = {
		"ccipll", 0x238, 0x244, 0x23c, 0x23c, 22, 0, false, true },
	[CLK_APMIXED_MAINPLL] = {
		"mainpll", 0x350, 0x35c, 0x354, 0x354, 22, 0, true, true },
	[CLK_APMIXED_UNIVPLL] = {
		"univpll", 0x308, 0x314, 0x30c, 0x30c, 22, 0, true },
	[CLK_APMIXED_MSDCPLL] = {
		"msdcpll", 0x360, 0x36c, 0x364, 0x364, 22 },
	[CLK_APMIXED_MMPLL] = {
		"mmpll", 0x3a0, 0x3ac, 0x3a4, 0x3a4, 22, 0, true },
	[CLK_APMIXED_ADSPPLL] = {
		"adsppll", 0x380, 0x38c, 0x384, 0x384, 22 },
	[CLK_APMIXED_TVDPLL] = {
		"tvdpll", 0x248, 0x254, 0x24c, 0x24c, 22 },
	[CLK_APMIXED_APLL1] = {
		"apll1", 0x328, 0x338, 0x32c, 0x330, 32, 0 },
	[CLK_APMIXED_APLL2] = {
		"apll2", 0x33c, 0x34c, 0x340, 0x344, 32, 5 },
	[CLK_APMIXED_MPLL] = {
		"mpll", 0x390, 0x39c, 0x394, 0x394, 22, 0, false, true },
	[CLK_APMIXED_USBPLL] = {
		"usbpll", 0x318, 0x324, 0x31c, 0x31c, 22 },
};

static const struct mt6877_pll_desc lp5_univpll = {
	"univpll", 0x370, 0x37c, 0x30c, 0x30c, 22
};

static const struct mt6877_pll_desc mfg_plls[] = {
	[CLK_MFG_AO_MFGPLL1] = { "mfg_ao_mfgpll1", 0x08, 0x14, 0x0c, 0x0c, 22 },
	[CLK_MFG_AO_MFGPLL4] = { "mfg_ao_mfgpll4", 0x38, 0x44, 0x3c, 0x3c, 22 },
};

static const struct mt6877_power_status mfg_power = { 0xef8, 0xefc, 0x3f };

/* Both GPU PLLs share one bank. A partial domain transition, a posted
 * acknowledgement in only one SPM register or a failed read cannot
 * authorize a register access. APMIXED has no MFG power dependency.
 */
static bool mt6877_pll_accessible(const struct mt6877_pll *pll)
{
	if (!IS_ENABLED(CONFIG_BL8000_GPU_POWER) || !pll->spm)
		return true;
	return mt6877_mfg_accessible(pll->spm, &mfg_power);
}

static inline void pll_update(void __iomem *reg, u32 mask, bool set)
{
	u32 val = readl(reg);

	writel(set ? val | mask : val & ~mask, reg);
}

static int mt6877_pll_prepare(struct clk_hw *hw)
{
	struct mt6877_pll *pll = to_mt6877_pll(hw);
	const struct mt6877_pll_desc *d = pll->desc;
	void __iomem *base = pll->base;

	if (!mt6877_pll_accessible(pll))
		return -EHOSTDOWN;
	pll_update(base + d->power, PLL_PWR_ON, true);
	udelay(1);
	pll_update(base + d->power, PLL_ISO, false);
	udelay(1);
	pll_update(base + d->con0, PLL_EN, true);
	if (d->pcw_bits == 32)
		pll_update(base + 0x0c, BIT(d->tuner_bit), true);
	udelay(20);
	if (d->reset)
		pll_update(base + d->con0, PLL_RST_BAR, true);

	return 0;
}

static void mt6877_pll_unprepare(struct clk_hw *hw)
{
	struct mt6877_pll *pll = to_mt6877_pll(hw);
	const struct mt6877_pll_desc *d = pll->desc;
	void __iomem *base = pll->base;
	int i;

	if (!mt6877_pll_accessible(pll))
		return;
	/* Three reset pulses before holding reset low (+63f2ec..63f4b4). */
	if (d->reset) {
		for (i = 0; i < 3; i++) {
			pll_update(base + d->con0, PLL_RST_BAR, false);
			udelay(1);
			pll_update(base + d->con0, PLL_RST_BAR, true);
			udelay(1);
		}
		pll_update(base + d->con0, PLL_RST_BAR, false);
	}
	if (d->pcw_bits == 32)
		pll_update(base + 0x0c, BIT(d->tuner_bit), false);
	pll_update(base + d->con0, PLL_EN, false);
	pll_update(base + d->power, PLL_ISO, true);
	pll_update(base + d->power, PLL_PWR_ON, false);
}

static int mt6877_pll_is_prepared(struct clk_hw *hw)
{
	struct mt6877_pll *pll = to_mt6877_pll(hw);

	if (IS_ENABLED(CONFIG_BL8000_GPU_POWER) ?
	    !mt6877_pll_accessible(pll) : !mt6877_clk_powered(pll->spm, &mfg_power))
		return 0;
	return !!(readl(pll->base + pll->desc->con0) & PLL_EN);
}

static unsigned long pll_rate(const struct mt6877_pll_desc *d, u32 parent,
			      u32 pcw, u32 shift)
{
	u64 rate = (u64)parent * pcw;
	u32 frac = d->pcw_bits - PLL_PCW_INT;

	rate = (rate + BIT(frac) - 1) >> frac;
	return (rate + BIT(shift) - 1) >> shift;
}

static unsigned long mt6877_pll_recalc_rate(struct clk_hw *hw,
					    unsigned long parent)
{
	struct mt6877_pll *pll = to_mt6877_pll(hw);
	const struct mt6877_pll_desc *d = pll->desc;
	u32 shift, pcw;

	/* gpufreq parks MFGPLL1 under its atomic shader-transition lock.
	 * Do not touch an unpowered MFG register during CCF re-evaluation.
	 */
	if (!mt6877_pll_accessible(pll))
		return 0;

	shift = (readl(pll->base + d->divider) & PLL_POSTDIV) >> 24;
	pcw = readl(pll->base + d->pcw) & GENMASK(d->pcw_bits - 1, 0);
	return pll_rate(d, parent, pcw, shift);
}

static u32 pll_calc_pcw(const struct mt6877_pll_desc *d, u32 rate, u32 parent,
			u32 *shift)
{
	u64 vco = min_t(u32, rate, PLL_FMAX);
	u32 n;

	/*
	 * At rates below FMIN/16 the Image leaves the divider at 16 but
	 * computes PCW using one further shift (+63f844 and +63f974).
	 */
	for (n = 0; n <= 4 && (vco << n) < PLL_FMIN; n++)
		;
	*shift = min(n, 4U);
	return div_u64(vco << (n + d->pcw_bits - PLL_PCW_INT), parent);
}

static long mt6877_pll_round_rate(struct clk_hw *hw, unsigned long rate,
				  unsigned long *parent)
{
	const struct mt6877_pll_desc *d = to_mt6877_pll(hw)->desc;
	u32 shift, pcw;

	if (!*parent)
		return -EINVAL;
	pcw = pll_calc_pcw(d, rate, *parent, &shift);
	return pll_rate(d, *parent, pcw, shift);
}

static int mt6877_pll_set_rate(struct clk_hw *hw, unsigned long rate,
			       unsigned long parent)
{
	struct mt6877_pll *pll = to_mt6877_pll(hw);
	const struct mt6877_pll_desc *d = pll->desc;
	void __iomem *base = pll->base;
	u32 pcw, val, shift, tuner = 0;

	if (!parent)
		return -EINVAL;
	if (!mt6877_pll_accessible(pll))
		return -EHOSTDOWN;
	pcw = pll_calc_pcw(d, rate, parent, &shift);
	if (d->pcw_bits == 32) {
		val = readl(base + 0x0c);
		tuner = val & BIT(d->tuner_bit);
		if (tuner)
			writel(val & ~tuner, base + 0x0c);
	}

	val = readl(base + d->divider);
	val &= ~(PLL_POSTDIV | PLL_PCW_CHG);
	val |= shift << 24;
	if (d->pcw != d->divider) {
		writel(val, base + d->divider);
		val = readl(base + d->pcw);
	}
	val = (val & ~GENMASK(d->pcw_bits - 1, 0)) | pcw;
	writel(val, base + d->pcw);
	if (d->pcw != d->divider)
		val = readl(base + d->divider);
	writel(val | PLL_PCW_CHG, base + d->divider);

	if (tuner)
		pll_update(base + 0x0c, tuner, true);
	udelay(20);
	return 0;
}

static const struct clk_ops mt6877_pll_ops = {
	.prepare = mt6877_pll_prepare,
	.unprepare = mt6877_pll_unprepare,
	.is_prepared = mt6877_pll_is_prepared,
	.unprepare_unused = mt6877_pll_unprepare,
	.recalc_rate = mt6877_pll_recalc_rate,
	.round_rate = mt6877_pll_round_rate,
	.set_rate = mt6877_pll_set_rate,
};

static int mt6877_register_plls(struct platform_device *pdev,
				const struct mt6877_pll_desc *table,
				unsigned int num, bool lp5)
{
	struct device *dev = &pdev->dev;
	struct clk_hw_onecell_data *data;
	struct mt6877_pll *plls;
	struct regmap *spm = NULL;
	struct resource *res;
	void __iomem *base;
	const char *parent = "clk26m";
	unsigned int i;
	int ret;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	base = devm_ioremap_resource(dev, res);
	if (IS_ERR(base))
		return PTR_ERR(base);
	if (table == mfg_plls) {
		spm = syscon_regmap_lookup_by_phandle(dev->of_node, "pwr-regmap");
		if (IS_ERR(spm))
			return PTR_ERR(spm);
	}

	data = mt6877_alloc_clks(dev, num);
	plls = devm_kcalloc(dev, num, sizeof(*plls), GFP_KERNEL);
	if (!data || !plls)
		return -ENOMEM;

	for (i = 0; i < num; i++) {
		const struct mt6877_pll_desc *d = &table[i];
		struct clk_init_data init = {
			.ops = &mt6877_pll_ops,
			.parent_names = &parent,
			.num_parents = 1,
		};

		if (lp5 && i == CLK_APMIXED_UNIVPLL)
			d = &lp5_univpll;
		init.name = d->name;
		init.flags = d->critical ? CLK_IS_CRITICAL : 0;
		if (IS_ENABLED(CONFIG_BL8000_GPU_POWER) && table == mfg_plls)
			init.flags |= CLK_GET_RATE_NOCACHE;
		plls[i].desc = d;
		plls[i].base = base;
		plls[i].spm = spm;
		ret = mt6877_add_clk(dev, data, i, &plls[i].hw, &init);
		if (ret)
			return ret;
	}

	return devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get, data);
}

int mt6877_apmixed_probe(struct platform_device *pdev)
{
	struct device_node *dram;
	u32 type;
	int ret;

	dram = of_find_compatible_node(NULL, NULL, "mediatek,mt6877-dramc");
	if (!dram) {
		dev_err(&pdev->dev, "no DRAMC node, skipping APMIXEDSYS\n");
		return 0;
	}
	ret = of_property_read_u32(dram, "dram_type", &type);
	of_node_put(dram);
	if (ret) {
		dev_err(&pdev->dev, "missing DRAMC dram_type\n");
		return -EINVAL;
	}
	return mt6877_register_plls(pdev, apmixed_plls, ARRAY_SIZE(apmixed_plls),
				    type == 8);
}

#ifdef CONFIG_COMMON_CLK_MT6877_MFGCFG
static int mt6877_mfgpll_probe(struct platform_device *pdev)
{
	return mt6877_register_plls(pdev, mfg_plls, ARRAY_SIZE(mfg_plls), false);
}

static const struct of_device_id mt6877_mfgpll_match[] = {
	{ .compatible = "mediatek,mt6877-gpu_pll_ctrl" },
	{ }
};

static struct platform_driver mt6877_mfgpll_driver = {
	.probe = mt6877_mfgpll_probe,
	.driver = {
		.name = "gpufreq_mfgpll",
		.of_match_table = mt6877_mfgpll_match,
		.suppress_bind_attrs = true,
	},
};

static int __init mt6877_mfgpll_init(void)
{
	return platform_driver_register(&mt6877_mfgpll_driver);
}
arch_initcall_sync(mt6877_mfgpll_init);
#endif
