/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __CLK_MT6877_H
#define __CLK_MT6877_H

#include <linux/clk-provider.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/of_device.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <dt-bindings/clock/mt6877-clk.h>

/* The factory DT uses one-cell indices, including holes in TOPCKGEN. */
static inline struct clk_hw_onecell_data *
mt6877_alloc_clks(struct device *dev, unsigned int num)
{
	struct clk_hw_onecell_data *data;
	unsigned int i;

	data = devm_kzalloc(dev, struct_size(data, hws, num), GFP_KERNEL);
	if (!data)
		return NULL;

	data->num = num;
	for (i = 0; i < num; i++)
		data->hws[i] = ERR_PTR(-ENOENT);
	return data;
}

static inline int mt6877_add_clk(struct device *dev,
				 struct clk_hw_onecell_data *data,
				 unsigned int id, struct clk_hw *hw,
				 const struct clk_init_data *init)
{
	int ret;

	if (id >= data->num || !IS_ERR(data->hws[id]))
		return -EINVAL;
	hw->init = init;
	ret = devm_clk_hw_register(dev, hw);
	if (ret) {
		dev_err(dev, "cannot register %s (%u): %d\n",
			init->name, id, ret);
		return ret;
	}

	data->hws[id] = hw;
	return 0;
}

/*
 * The Image gate check (+640138) uses OR of the two SPM samples.
 * The explicit BL8000 MFG owner requires both acknowledgements before
 * touching the GPU bank, as does SCPSYS during a transition.
 */
struct mt6877_power_status {
	u16 status;
	u16 status_2nd;
	u32 mask;
};

static inline bool mt6877_clk_powered(struct regmap *map,
				      const struct mt6877_power_status *power)
{
	unsigned int first, second;

	if (!map || !power->mask)
		return true;
	if (regmap_read(map, power->status, &first) ||
	    regmap_read(map, power->status_2nd, &second))
		return false;
	return (first & power->mask) == power->mask ||
	       (second & power->mask) == power->mask;
}

static inline bool mt6877_mfg_accessible(struct regmap *spm,
					   const struct mt6877_power_status *power)
{
	unsigned int first, second;

	if (!spm || !power->mask ||
	    regmap_read(spm, power->status, &first) ||
	    regmap_read(spm, power->status_2nd, &second))
		return false;
	return first != U32_MAX && second != U32_MAX &&
	       (first & second & power->mask) == power->mask;
}

int mt6877_apmixed_probe(struct platform_device *pdev);
int mt6877_check_swcg(struct device *dev, u8 id);
int mt6877_ifrao_probe(struct platform_device *pdev);

#endif
