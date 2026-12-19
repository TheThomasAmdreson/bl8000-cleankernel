// SPDX-License-Identifier: GPL-2.0
/*
 * MT6877 EMICEN topology. The controller and EMIMPU share the EMI
 * register window. This driver reads the configuration and owns no IRQ.
 */
#include <linux/module.h>
#include <linux/soc/mediatek/mt6877-dramc.h>

#include "mt6877-memory.h"

struct mt6877_rank {
	u32 rows;
	u32 columns;
	u32 banks;
	u64 bytes;
};

struct mt6877_emicen {
	struct mt6877_geometry geometry;
	struct mt6877_window center;
	struct mt6877_window channel[MT6877_MAX_CHANNELS];
	struct mt6877_rank rank[MT6877_MAX_RANKS];
	u32 disph;
	u32 hash;
	u32 channel_bit;
	u32 channel_mode;
	u8 center_map[8];
	u8 channel_map[6];
	u64 configured_bytes;
};

static struct mt6877_emicen *emicen;

bool mtk_emicen_ready(void)
{
	return smp_load_acquire(&emicen) != NULL;
}
EXPORT_SYMBOL_GPL(mtk_emicen_ready);

u32 mtk_emicen_get_ch_cnt(void)
{
	struct mt6877_emicen *e = smp_load_acquire(&emicen);

	return e ? e->geometry.channels : 0;
}
EXPORT_SYMBOL_GPL(mtk_emicen_get_ch_cnt);

u32 mtk_emicen_get_rk_cnt(void)
{
	struct mt6877_emicen *e = smp_load_acquire(&emicen);

	return e ? e->geometry.ranks : 0;
}
EXPORT_SYMBOL_GPL(mtk_emicen_get_rk_cnt);

u64 mtk_emicen_get_rk_size(unsigned int rank)
{
	struct mt6877_emicen *e = smp_load_acquire(&emicen);

	if (!e || rank >= e->geometry.ranks)
		return 0;
	return e->geometry.rank_bytes[rank];
}
EXPORT_SYMBOL_GPL(mtk_emicen_get_rk_size);

static int emicen_read_lk(struct device_node *np, struct mt6877_geometry *geo)
{
	const struct mt6877_geometry *other;
	unsigned int i;
	int ret;

	ret = mt6877_read_counts(np, geo);
	if (ret)
		return ret;
	/* LK +0x1b5fa emits two full big-endian byte counts for EMICEN. */
	ret = of_property_read_u64_array(np, "rk_size", geo->rank_bytes,
					 geo->ranks);
	if (ret)
		return ret;

	other = mt6877_dramc_geometry();
	if (other && (geo->channels != other->channels ||
		      geo->ranks != other->ranks))
		return -EINVAL;
	for (i = 0; i < geo->ranks; i++) {
		if (!geo->rank_bytes[i])
			return -ENODATA;
		/* DRAMC uses a truncated count of 128 MiB units. */
		if (other && (geo->rank_bytes[i] >> 27) !=
			     (other->rank_bytes[i] >> 27))
			return -EINVAL;
	}
	return 0;
}

/* Image +0x7fa618..+0x7fa884. Rows, columns and banks are bit counts. */
static void emicen_rank_v2(struct mt6877_rank *r, u32 cona, unsigned int id)
{
	u32 code, width;

	r->rows = 13 + (((cona >> (12 + 2 * id)) & 3) |
			(((cona >> (2 + id)) & 1) << 2));
	r->columns = 9 + ((cona >> (4 + 2 * id)) & 3);
	if (cona & BIT(10 + id))
		r->banks = 4;
	else
		r->banks = cona & BIT(24) ? 2 : 3;

	code = ((cona >> (16 + 4 * id)) & 0xf) |
	       (((cona >> (8 + id)) & 1) << 4);
	if (code) {
		r->bytes = (u64)code << 28;
	} else {
		width = 1 + ((cona >> 1) & 1);
		r->bytes = BIT_ULL(r->rows + r->columns + r->banks + width);
	}
}

static int emicen_read_regs(const struct mt6877_window *w, u32 *regs,
			     unsigned int count)
{
	unsigned int i;

	for (i = 0; i < count; i++) {
		if (!mt6877_offset_valid(w, regs[i]))
			return -EINVAL;
		regs[i] = readl(w->base + regs[i]);
	}
	return 0;
}

static int emicen_parse_v2(struct device *dev, struct mt6877_emicen *e)
{
	/* Default offsets at +0x1da81f0 and +0x1da8204. */
	u32 center[] = { 0, 0x28, 0x38, 0x3c, 0x50 };
	u32 channel[] = { 0, 0x10, 0x14 };
	static const u8 channel_bits[] = { 7, 8, 9, 12 };
	struct device_node *np = dev->of_node;
	unsigned int i;
	u32 shift, selector, cona;
	u64 size;
	int ret;

	/* +0x7fa218..+0x7fa2fc specifies 0 and 7 when both are absent. */
	e->hash = 7;
	if (of_find_property(np, "a2d_disph", NULL)) {
		ret = of_property_read_u32(np, "a2d_disph", &e->disph);
		if (ret)
			return ret;
	}
	if (of_find_property(np, "a2d_hash", NULL)) {
		ret = of_property_read_u32(np, "a2d_hash", &e->hash);
		if (ret)
			return ret;
	}
	if (of_find_property(np, "a2d_conf_offset", NULL)) {
		ret = of_property_read_u32_array(np, "a2d_conf_offset",
						 center, ARRAY_SIZE(center));
		if (ret)
			return ret;
	}
	if (of_find_property(np, "a2d_chn_conf_offset", NULL)) {
		ret = of_property_read_u32_array(np, "a2d_chn_conf_offset",
						 channel, ARRAY_SIZE(channel));
		if (ret)
			return ret;
	}

	ret = emicen_read_regs(&e->center, center, ARRAY_SIZE(center));
	if (ret)
		return ret;
	ret = emicen_read_regs(&e->channel[0], channel, ARRAY_SIZE(channel));
	if (ret)
		return ret;

	e->channel_bit = channel_bits[(center[0] >> 2) & 3];
	e->channel_mode = (center[0] >> 8) & 3;
	for (i = 0; i < ARRAY_SIZE(e->center_map); i++)
		e->center_map[i] = (center[1] >> (4 * i)) & 0xf;
	for (i = 0; i < ARRAY_SIZE(e->channel_map); i++) {
		shift = 8 + 4 * i;
		selector = (channel[1] >> shift) & 0xf;
		e->channel_map[i] = selector | ((channel[2] >> (2 * i)) & 0x30);
	}

	cona = channel[0];
	for (i = 0; i < MT6877_MAX_RANKS; i++)
		emicen_rank_v2(&e->rank[i], cona, i);
	size = e->rank[0].bytes;
	if (cona & BIT(0))
		size += e->rank[1].bytes;
	if (e->channel_mode)
		size <<= 1;
	if (e->disph)
		size <<= 1;
	e->configured_bytes = size;
	return 0;
}

static int mt6877_emicen_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node, *channels;
	struct mt6877_emicen *e;
	unsigned int i;
	u64 lk_total = 0;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;
	if (mtk_emicen_ready())
		return -EBUSY;

	e = devm_kzalloc(dev, sizeof(*e), GFP_KERNEL);
	if (!e)
		return -ENOMEM;
	ret = emicen_read_lk(np, &e->geometry);
	if (ret) {
		dev_err(dev, "missing or inconsistent LK EMI topology: %d\n", ret);
		return ret;
	}

	ret = mt6877_map_window(dev, np, 0, &e->center);
	if (ret)
		return ret;
	channels = of_parse_phandle(np, "mediatek,emi-reg", 0);
	if (!channels)
		return -ENODEV;
	for (i = 0; i < e->geometry.channels; i++) {
		ret = mt6877_map_window(dev, channels, i, &e->channel[i]);
		if (ret)
			break;
	}
	of_node_put(channels);
	if (ret)
		return ret;

	ret = emicen_parse_v2(dev, e);
	if (ret)
		return ret;

	for (i = 0; i < e->geometry.ranks; i++) {
		const struct mt6877_rank *r = &e->rank[i];

		if (e->geometry.rank_bytes[i] > U64_MAX - lk_total)
			return -EOVERFLOW;
		lk_total += e->geometry.rank_bytes[i];
		dev_info(dev, "rank %u: LK %#llx bytes, row/bank/column bits %u/%u/%u\n",
			 i, e->geometry.rank_bytes[i], r->rows,
			 r->banks, r->columns);
	}
	if (lk_total != e->configured_bytes)
		dev_warn(dev, "EMI capacity %#llx differs from LK %#llx bytes\n",
			 e->configured_bytes, lk_total);

	/* Address decoding describes capacity. Firmware describes fitted RAM. */
	platform_set_drvdata(pdev, e);
	smp_store_release(&emicen, e);
	return 0;
}

static const struct of_device_id mt6877_emicen_match[] = {
	{ .compatible = "mediatek,mt6877-emicen" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6877_emicen_match);

static struct platform_driver mt6877_emicen_driver = {
	.probe = mt6877_emicen_probe,
	.driver = {
		.name = "mt6877-emicen",
		.of_match_table = mt6877_emicen_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(mt6877_emicen_driver);

MODULE_DESCRIPTION("MediaTek MT6877 central EMI topology");
MODULE_LICENSE("GPL v2");
