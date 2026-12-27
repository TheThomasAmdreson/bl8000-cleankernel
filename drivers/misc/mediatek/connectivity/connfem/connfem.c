// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2019 MediaTek Inc.
 * BL8000 MT6877 Wi-Fi FEM. Based on the matching connfem_api,
 * connfem_dt_parser and connfem_epaelna paths (MTK_kernel_modules,
 * d854c51c4cab4e54923aa3ac6d67d7348b01346b) and BL8000 connfem.ko.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>

#include "include/connfem_api.h"

#define FEM_CHIP	0x6877
#define FEM_PINS	13

struct bl_fem {
	struct connfem_epaelna_fem_info info;
	struct connfem_epaelna_pin_info pins;
	struct connfem_epaelna_laa_pin_info laa;
};

static DEFINE_MUTEX(fem_lock);
static struct bl_fem *board;

bool connfem_is_available(enum connfem_type type)
{
	bool available;

	mutex_lock(&fem_lock);
	available = board && type == CONNFEM_TYPE_EPAELNA && board->info.id;
	mutex_unlock(&fem_lock);
	return available;
}
EXPORT_SYMBOL_GPL(connfem_is_available);

int connfem_epaelna_get_fem_info(struct connfem_epaelna_fem_info *info)
{
	int ret = -EOPNOTSUPP;

	if (!info)
		return -EINVAL;
	memset(info, 0, sizeof(*info));
	mutex_lock(&fem_lock);
	if (board) {
		*info = board->info;
		ret = 0;
	}
	mutex_unlock(&fem_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(connfem_epaelna_get_fem_info);

int connfem_epaelna_get_pin_info(struct connfem_epaelna_pin_info *info)
{
	int ret = -EOPNOTSUPP;

	if (!info)
		return -EINVAL;
	memset(info, 0, sizeof(*info));
	mutex_lock(&fem_lock);
	if (board) {
		*info = board->pins;
		ret = 0;
	}
	mutex_unlock(&fem_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(connfem_epaelna_get_pin_info);

int connfem_epaelna_laa_get_pin_info(struct connfem_epaelna_laa_pin_info *info)
{
	int ret = -EOPNOTSUPP;

	if (!info)
		return -EINVAL;
	memset(info, 0, sizeof(*info));
	mutex_lock(&fem_lock);
	if (board) {
		*info = board->laa;
		ret = 0;
	}
	mutex_unlock(&fem_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(connfem_epaelna_laa_get_pin_info);

/* Only the complete, explicitly selected BL8000 pair may drive these
 * lines. The names in pinctrl-names alone do not select a front end.
 */
static const struct {
	const char *state;
	u8 count;
	u16 mux[4];
	u8 ant[4], fem[4];
} wf_groups[] = {
	{ "wlan7204h_wf0", 4, { 0xbc01, 0xbd01, 0xbe01, 0x2005 },
	  { 0, 1, 2, 12 }, { 0x12, 0x11, 0x10, 0x0f } },
	{ "wlan7204h_wf1", 3, { 0xc201, 0xc301, 0x1c05 },
	  { 6, 7, 8 }, { 0x92, 0x91, 0x90 } },
	{ "wlan7102c_wf0", 3, { 0xbf01, 0xc001, 0xc101 },
	  { 3, 4, 5 }, { 0x4c, 0x4d, 0x4e } },
	{ "wlan7102c_wf1", 3, { 0x1d05, 0x1e05, 0x1f05 },
	  { 9, 10, 11 }, { 0xcc, 0xcd, 0xcb } },
};

static int parse_group(struct bl_fem *ctx, struct device_node *group, int n)
{
	struct device_node *pins;
	typeof(wf_groups[0]) *g = &wf_groups[n];
	unsigned int i;
	int ret = -EINVAL;

	if (!group || !of_device_is_available(group) ||
	    strcmp(group->name, g->state) ||
	    of_get_available_child_count(group) != 1)
		return -EINVAL;
	pins = of_get_child_by_name(group, "pins_cmd_dat");
	if (!pins || !of_device_is_available(pins) ||
	    of_find_property(pins, "laa-pinmux", NULL) ||
	    of_property_count_u32_elems(pins, "pinmux") != g->count ||
	    of_property_count_u32_elems(pins, "mapping") != g->count * 3)
		goto out;
	for (i = 0; i < g->count; i++) {
		struct connfem_epaelna_pin *pin;
		u32 mux, ant, fem, pol;

		if (ctx->pins.count >= ARRAY_SIZE(ctx->pins.pin) ||
		    of_property_read_u32_index(pins, "pinmux", i, &mux) ||
		    of_property_read_u32_index(pins, "mapping", 3 * i, &ant) ||
		    of_property_read_u32_index(pins, "mapping", 3 * i + 1, &fem) ||
		    of_property_read_u32_index(pins, "mapping", 3 * i + 2, &pol) ||
		    mux != g->mux[i] || ant != g->ant[i] || fem != g->fem[i] || pol)
			goto out;
		pin = &ctx->pins.pin[ctx->pins.count++];
		pin->antsel = ant;
		pin->fem = fem;
		pin->polarity = !!pol;
	}
	ret = 0;
out:
	of_node_put(pins);
	return ret;
}

static int parse_selected(struct device *dev, struct bl_fem *ctx,
			  struct device_node *selection)
{
	static const char * const parts[] = { "wlan7204h", "wlan7102c" };
	const char *state = "wlan7204h_wlan7102c";
	struct device_node *np = dev->of_node, *node;
	struct pinctrl_state *active;
	struct pinctrl *p;
	unsigned int i;
	int ret;

	/* Do not infer an HWID or pick index 0 on another board revision. */
	node = of_get_child_by_name(selection, "hwid");
	if (node) {
		of_node_put(node);
		return -EOPNOTSUPP;
	}
	if (of_property_count_u32_elems(selection, "parts") != 2)
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(parts); i++) {
		struct connfem_part *part = &ctx->info.part[i];
		u32 vid, pid;

		node = of_parse_phandle(selection, "parts", i);
		if (!node || node->parent != np || !of_device_is_available(node) ||
		    of_property_read_u32(node, "vid", &vid) ||
		    of_property_read_u32(node, "pid", &pid) ||
		    strcmp(node->name, parts[i]) || vid != 2 || pid != (i ? 1 : 3)) {
			of_node_put(node);
			return -EINVAL;
		}
		part->vid = vid;
		part->pid = pid;
		strscpy(ctx->info.part_name[i], node->name, CONNFEM_PART_NAME_SIZE);
		of_node_put(node);
		ctx->info.id |= vid << (i ? 16 : 20);
		ctx->info.id |= pid << (i ? 0 : 8);
	}

	if (of_property_match_string(np, "pinctrl-names", state) != 0 ||
	    of_property_count_u32_elems(np, "pinctrl-0") != ARRAY_SIZE(wf_groups))
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(wf_groups); i++) {
		node = of_parse_phandle(np, "pinctrl-0", i);
		ret = parse_group(ctx, node, i);
		of_node_put(node);
		if (ret)
			return ret;
	}
	if (ctx->pins.count != FEM_PINS)
		return -EINVAL;
	p = devm_pinctrl_get(dev);
	if (IS_ERR(p))
		return PTR_ERR(p);
	active = pinctrl_lookup_state(p, state);
	if (IS_ERR(active))
		return PTR_ERR(active);
	return pinctrl_select_state(p, active);
}

static int bl_fem_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np;
	struct bl_fem *ctx;
	int ret = 0;

	BUILD_BUG_ON(sizeof(ctx->info) != 136);
	BUILD_BUG_ON(sizeof(ctx->pins) != 100);
	BUILD_BUG_ON(sizeof(ctx->laa) != 40);
	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;
	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	ctx->laa.chip_id = FEM_CHIP;
	mutex_lock(&fem_lock);
	if (board) {
		ret = -EBUSY;
		goto out;
	}
	/* connfem.ko .text+0x1434..0x1458 leaves the zero-initialised
	 * context intact when epa_elna is absent in the shipped tree.
	 */
	np = of_get_child_by_name(dev->of_node, "epa_elna");
	if (np && of_device_is_available(np))
		ret = parse_selected(dev, ctx, np);
	of_node_put(np);
	if (!ret) {
		platform_set_drvdata(pdev, ctx);
		board = ctx;
	}
out:
	mutex_unlock(&fem_lock);
	return ret;
}

static int bl_fem_remove(struct platform_device *pdev)
{
	mutex_lock(&fem_lock);
	if (board == platform_get_drvdata(pdev))
		board = NULL;
	mutex_unlock(&fem_lock);
	return 0;
}

static const struct of_device_id bl_fem_match[] = {
	{ .compatible = "mediatek,mt6877-connfem" },
	{}
};
MODULE_DEVICE_TABLE(of, bl_fem_match);

static struct platform_driver bl_fem_driver = {
	.probe = bl_fem_probe,
	.remove = bl_fem_remove,
	.driver = {
		.name = "bl8000-connfem",
		.of_match_table = bl_fem_match,
		.suppress_bind_attrs = true,
	},
};

builtin_platform_driver(bl_fem_driver);
MODULE_LICENSE("GPL v2");
