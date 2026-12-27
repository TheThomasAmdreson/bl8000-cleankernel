// SPDX-License-Identifier: GPL-2.0-only
/* MT6877 TOPCKGEN and arch_initcall_sync dispatch, BL8000 Image +641b34. */
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/spinlock.h>

#include "clk-mt6877.h"

struct mt6877_factor {
	u16 id;
	const char *name;
	const char *parent;
	u16 mult;
	u16 div;
};

struct mt6877_mux_desc {
	u16 id;
	const char *name;
	const char * const *parents;
	u8 num_parents;
	unsigned long flags;
	u16 cfg;
	u8 shift;
	u8 width;
	s8 gate_bit;
	u16 update;
	s8 update_bit;
};

struct mt6877_mux {
	struct clk_hw hw;
	const struct mt6877_mux_desc *desc;
	struct regmap *map;
};

struct mt6877_audio_mux {
	u16 id;
	const char *name;
	const char *parents[2];
	u16 reg;
	u8 shift;
};

struct mt6877_audio_div {
	u16 id;
	const char *name;
	const char *parent;
	u16 reg;
	u8 shift;
	u8 width;
	u16 gate_reg;
	u8 gate_bit;
};

#include "clk-mt6877-top.h"

#define to_mt6877_mux(_hw) container_of(_hw, struct mt6877_mux, hw)
#define CFG_SET		4
#define CFG_CLR		8

static DEFINE_SPINLOCK(top_lock);

static u8 mt6877_mux_get_parent(struct clk_hw *hw)
{
	struct mt6877_mux *mux = to_mt6877_mux(hw);
	const struct mt6877_mux_desc *d = mux->desc;
	unsigned int val;

	if (regmap_read(mux->map, d->cfg, &val))
		return -EINVAL;
	val = (val >> d->shift) & GENMASK(d->width - 1, 0);
	return val < d->num_parents ? val : -EINVAL;
}

static int mt6877_mux_set_parent(struct clk_hw *hw, u8 index)
{
	struct mt6877_mux *mux = to_mt6877_mux(hw);
	const struct mt6877_mux_desc *d = mux->desc;
	u32 mask = GENMASK(d->width - 1, 0) << d->shift;
	u32 sel = (u32)index << d->shift;
	unsigned long flags;
	unsigned int val;
	int ret;

	if (index >= d->num_parents)
		return -EINVAL;

	spin_lock_irqsave(&top_lock, flags);
	ret = regmap_read(mux->map, d->cfg, &val);
	if (ret || (val & mask) == sel)
		goto out;
	ret = regmap_write(mux->map, d->cfg + CFG_CLR, mask);
	if (ret)
		goto out;
	ret = regmap_write(mux->map, d->cfg + CFG_SET, sel);
	if (!ret && d->update_bit >= 0)
		ret = regmap_write(mux->map, d->update, BIT(d->update_bit));
out:
	spin_unlock_irqrestore(&top_lock, flags);
	return ret;
}

static int mt6877_mux_gate(struct clk_hw *hw, bool on)
{
	struct mt6877_mux *mux = to_mt6877_mux(hw);
	const struct mt6877_mux_desc *d = mux->desc;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&top_lock, flags);
	ret = regmap_write(mux->map, d->cfg + (on ? CFG_CLR : CFG_SET),
			   BIT(d->gate_bit));
	spin_unlock_irqrestore(&top_lock, flags);
	return ret;
}

static int mt6877_mux_enable(struct clk_hw *hw)
{
	return mt6877_mux_gate(hw, true);
}

static void mt6877_mux_disable(struct clk_hw *hw)
{
	mt6877_mux_gate(hw, false);
}

static int mt6877_mux_is_enabled(struct clk_hw *hw)
{
	struct mt6877_mux *mux = to_mt6877_mux(hw);
	const struct mt6877_mux_desc *d = mux->desc;
	unsigned int val;

	if (regmap_read(mux->map, d->cfg, &val))
		return 0;
	return !(val & BIT(d->gate_bit));
}

static const struct clk_ops mt6877_mux_ops = {
	.get_parent = mt6877_mux_get_parent,
	.set_parent = mt6877_mux_set_parent,
};

static const struct clk_ops mt6877_mux_gate_ops = {
	.get_parent = mt6877_mux_get_parent,
	.set_parent = mt6877_mux_set_parent,
	.enable = mt6877_mux_enable,
	.disable = mt6877_mux_disable,
	.is_enabled = mt6877_mux_is_enabled,
	.disable_unused = mt6877_mux_disable,
};

static int mt6877_register_factors(struct device *dev,
				   struct clk_hw_onecell_data *data)
{
	struct clk_fixed_factor *factors;
	unsigned int i;
	int ret;

	factors = devm_kcalloc(dev, ARRAY_SIZE(top_divs), sizeof(*factors),
			       GFP_KERNEL);
	if (!factors)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(top_divs); i++) {
		const struct mt6877_factor *d = &top_divs[i];
		struct clk_init_data init = {
			.name = d->name,
			.ops = &clk_fixed_factor_ops,
			.parent_names = &d->parent,
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT | CLK_IS_BASIC,
		};

		if (IS_ENABLED(CONFIG_BL8000_GPU_POWER) &&
		    (d->id == CLK_TOP_MFGPLL1_CK || d->id == CLK_TOP_MFGPLL4_CK))
			init.flags |= CLK_GET_RATE_NOCACHE;
		factors[i].mult = d->mult;
		factors[i].div = d->div;
		ret = mt6877_add_clk(dev, data, d->id, &factors[i].hw, &init);
		if (ret)
			return ret;
	}

	return 0;
}

static int mt6877_register_muxes(struct device *dev,
				 struct clk_hw_onecell_data *data)
{
	struct mt6877_mux *muxes;
	struct regmap *map;
	unsigned int i;
	int ret;

	map = syscon_node_to_regmap(dev->of_node);
	if (IS_ERR(map))
		return PTR_ERR(map);

	muxes = devm_kcalloc(dev, ARRAY_SIZE(top_muxes), sizeof(*muxes),
			     GFP_KERNEL);
	if (!muxes)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(top_muxes); i++) {
		const struct mt6877_mux_desc *d = &top_muxes[i];
		struct clk_init_data init = {
			.name = d->name,
			.ops = d->gate_bit < 0 ? &mt6877_mux_ops :
						 &mt6877_mux_gate_ops,
			.parent_names = d->parents,
			.num_parents = d->num_parents,
			.flags = CLK_SET_RATE_PARENT | d->flags,
		};

		muxes[i].map = map;
		muxes[i].desc = d;
		ret = mt6877_add_clk(dev, data, d->id, &muxes[i].hw, &init);
		if (ret)
			return ret;
	}

	return 0;
}

static void mt6877_unregister_composite(void *clk)
{
	clk_unregister_composite(clk);
}

static int mt6877_register_composites(struct device *dev, void __iomem *base,
				      struct clk_hw_onecell_data *data)
{
	struct clk_mux *mux;
	struct clk_divider *div;
	struct clk_gate *gate;
	struct clk *clk;
	unsigned int i;
	int ret;

	mux = devm_kcalloc(dev, ARRAY_SIZE(top_audio_muxes), sizeof(*mux),
			   GFP_KERNEL);
	div = devm_kcalloc(dev, ARRAY_SIZE(top_audio_divs), sizeof(*div),
			   GFP_KERNEL);
	gate = devm_kcalloc(dev, ARRAY_SIZE(top_audio_divs), sizeof(*gate),
			    GFP_KERNEL);
	if (!mux || !div || !gate)
		return -ENOMEM;

	for (i = 0; i < ARRAY_SIZE(top_audio_muxes); i++) {
		const struct mt6877_audio_mux *d = &top_audio_muxes[i];

		mux[i].reg = base + d->reg;
		mux[i].shift = d->shift;
		mux[i].mask = 1;
		mux[i].lock = &top_lock;
		clk = clk_register_composite(dev, d->name, d->parents, 2,
					     &mux[i].hw, &clk_mux_ops, NULL,
					     NULL, NULL, NULL, CLK_SET_RATE_PARENT);
		if (IS_ERR(clk))
			return PTR_ERR(clk);

		ret = devm_add_action_or_reset(dev, mt6877_unregister_composite,
					       clk);
		if (ret)
			return ret;
		data->hws[d->id] = __clk_get_hw(clk);
	}

	for (i = 0; i < ARRAY_SIZE(top_audio_divs); i++) {
		const struct mt6877_audio_div *d = &top_audio_divs[i];

		div[i].reg = base + d->reg;
		div[i].shift = d->shift;
		div[i].width = d->width;
		div[i].lock = &top_lock;
		gate[i].reg = base + d->gate_reg;
		gate[i].bit_idx = d->gate_bit;
		gate[i].flags = CLK_GATE_SET_TO_DISABLE;
		gate[i].lock = &top_lock;
		clk = clk_register_composite(dev, d->name, &d->parent, 1,
					     NULL, NULL, &div[i].hw,
					     &clk_divider_ops, &gate[i].hw,
					     &clk_gate_ops, 0);
		if (IS_ERR(clk))
			return PTR_ERR(clk);

		ret = devm_add_action_or_reset(dev, mt6877_unregister_composite,
					       clk);
		if (ret)
			return ret;
		data->hws[d->id] = __clk_get_hw(clk);
	}

	return 0;
}

static int mt6877_top_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct clk_hw_onecell_data *data;
	struct resource *res;
	void __iomem *base;
	int ret;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	base = devm_ioremap_resource(dev, res);
	if (IS_ERR(base))
		return PTR_ERR(base);
	data = mt6877_alloc_clks(dev, CLK_TOP_NR_CLK);
	if (!data)
		return -ENOMEM;

	ret = mt6877_register_factors(dev, data);
	if (ret)
		return ret;
	ret = mt6877_register_muxes(dev, data);
	if (ret)
		return ret;
	ret = mt6877_register_composites(dev, base, data);
	if (ret)
		return ret;

	return devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get, data);
}

struct mt6877_driver_data {
	int (*probe)(struct platform_device *pdev);
};

static const struct mt6877_driver_data apmixed_data = {
	.probe = mt6877_apmixed_probe,
};

static const struct mt6877_driver_data ifrao_data = {
	.probe = mt6877_ifrao_probe,
};

static const struct mt6877_driver_data top_data = {
	.probe = mt6877_top_probe,
};

static const struct of_device_id mt6877_clk_match[] = {
	{ .compatible = "mediatek,mt6877-apmixedsys", .data = &apmixed_data },
	{ .compatible = "mediatek,mt6877-infracfg_ao", .data = &ifrao_data },
	{ .compatible = "mediatek,mt6877-topckgen", .data = &top_data },
	{ }
};

static int mt6877_clk_probe(struct platform_device *pdev)
{
	const struct mt6877_driver_data *data;

	data = of_device_get_match_data(&pdev->dev);
	if (!data)
		return -EINVAL;
	return data->probe(pdev);
}

static struct platform_driver mt6877_clk_driver = {
	.probe = mt6877_clk_probe,
	.driver = {
		.name = "clk-mt6877",
		.of_match_table = mt6877_clk_match,
		.suppress_bind_attrs = true,
	},
};

static int __init clk_mt6877_init(void)
{
	return platform_driver_register(&mt6877_clk_driver);
}
arch_initcall_sync(clk_mt6877_init);
