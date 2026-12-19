// SPDX-License-Identifier: GPL-2.0
/*
 * MT6877 DRAMC. Read the LK handoff and active DDRPHY configuration.
 * No register writes or synthetic frequency steps.
 */
#include <linux/module.h>
#include <linux/soc/mediatek/mt6877-dramc.h>

#include "mt6877-memory.h"

#define DRAMC_MAX_STEPS	8
#define DRAMC_MAX_MR	4
#define DRAMC_PLLS	2

enum dramc_bank {
	DRAMC_AO,
	DRAMC_NAO,
	DDRPHY_AO,
	DDRPHY_NAO,
	DRAMC_BANKS,
};

enum dramc_field_id {
	F_PLL_MD,
	F_SDMPCW,
	F_PREDIV,
	F_POSDIV,
	F_CKDIV4,
	F_CLDIV2,
	F_FBKSEL,
	F_DQSOPEN,
	F_DQOPEN,
	F_CKDIV4_CA,
	F_COUNT,
};

static const char * const dramc_names[F_COUNT] = {
	[F_PLL_MD] = "pll_md",
	[F_SDMPCW] = "sdmpcw",
	[F_PREDIV] = "prediv",
	[F_POSDIV] = "posdiv",
	[F_CKDIV4] = "ckdiv4",
	[F_CLDIV2] = "cldiv2",
	[F_FBKSEL] = "fbksel",
	[F_DQSOPEN] = "dqsopen",
	[F_DQOPEN] = "dqopen",
	[F_CKDIV4_CA] = "ckdiv4_ca",
};

struct dramc_field {
	u32 offset;
	u32 mask;
	u32 shift;
};

struct mt6877_dramc {
	struct mt6877_geometry geometry;
	struct mt6877_window bank[DRAMC_BANKS][MT6877_MAX_CHANNELS];
	struct mt6877_window sleep;
	u32 type;
	u32 supported;
	u32 nsteps;
	u32 freq[DRAMC_MAX_STEPS];
	u32 nmr;
	u32 mr[DRAMC_MAX_MR * 2];
	bool has_mr4;
	struct dramc_field mr4;
	u32 crystal;
	u32 shuffle_stride;
	struct dramc_field shuffle;
	struct dramc_field pll_id;
	struct dramc_field pll[DRAMC_PLLS][F_COUNT];
};

static struct mt6877_dramc *dramc;

bool mtk_dramc_ready(void)
{
	return smp_load_acquire(&dramc) != NULL;
}
EXPORT_SYMBOL_GPL(mtk_dramc_ready);

const struct mt6877_geometry *mt6877_dramc_geometry(void)
{
	struct mt6877_dramc *d = smp_load_acquire(&dramc);

	return d ? &d->geometry : NULL;
}

int mtk_dramc_get_steps_freq(unsigned int step)
{
	struct mt6877_dramc *d = smp_load_acquire(&dramc);

	if (!d || step >= d->nsteps)
		return -1;
	return d->freq[step];
}
EXPORT_SYMBOL_GPL(mtk_dramc_get_steps_freq);

u32 mtk_dramc_get_ddr_type(void)
{
	struct mt6877_dramc *d = smp_load_acquire(&dramc);

	return d ? d->type : 0;
}
EXPORT_SYMBOL_GPL(mtk_dramc_get_ddr_type);

static u32 dramc_read(const struct mt6877_window *bank,
		      const struct dramc_field *field, u32 shuffle)
{
	u32 val = readl(bank->base + field->offset + shuffle);

	return (val & field->mask) >> field->shift;
}

u32 mtk_dramc_get_mr4(unsigned int channel)
{
	struct mt6877_dramc *d = smp_load_acquire(&dramc);

	if (!d || !d->has_mr4 || channel >= d->geometry.channels)
		return 0;
	return dramc_read(&d->bank[DRAMC_NAO][channel], &d->mr4, 0);
}
EXPORT_SYMBOL_GPL(mtk_dramc_get_mr4);

/* Exact comparisons in mtk_dramc_get_data_rate, +0x7f70e4..+0x7f7210. */
static int dramc_normalize(u32 rate)
{
	switch (rate) {
	case 396:
		return 400;
	case 754:
	case 799:
		return 800;
	case 1144:
	case 1196:
		return 1200;
	case 1534:
		return 1600;
	case 1794:
	case 1859:
		return 1866;
	case 2366:
		return 2400;
	case 2652:
		return 2667;
	case 3068:
		return 3200;
	case 3588:
	case 3718:
		return 3733;
	case 4264:
		return 4266;
	case 5460:
		return 5500;
	default:
		return rate;
	}
}

int mtk_dramc_get_data_rate(void)
{
	struct mt6877_dramc *d = smp_load_acquire(&dramc);
	const struct mt6877_window *ao, *nao;
	const struct dramc_field *pll;
	u32 level, id, fields[F_COUNT];
	u64 delta, rate;
	unsigned int i;

	if (!d)
		return 0;
	ao = &d->bank[DDRPHY_AO][0];
	nao = &d->bank[DDRPHY_NAO][0];
	level = dramc_read(nao, &d->shuffle, 0);
	id = dramc_read(nao, &d->pll_id, 0);
	if (id >= DRAMC_PLLS)
		return -ERANGE;

	delta = (u64)level * d->shuffle_stride;
	pll = d->pll[id];
	for (i = 0; i < F_COUNT; i++) {
		if (!mt6877_offset_valid(ao, delta + pll[i].offset))
			return -ERANGE;
		fields[i] = dramc_read(ao, &pll[i], delta);
	}

	/* Do not mix two shuffle levels if DVFS changed during the reads. */
	if (dramc_read(nao, &d->shuffle, 0) != level ||
	    dramc_read(nao, &d->pll_id, 0) != id)
		return -EAGAIN;

	rate = (u64)(d->crystal >> fields[F_PREDIV]) *
	       (fields[F_SDMPCW] >> 8);
	rate >>= fields[F_POSDIV];
	rate >>= fields[F_CKDIV4];
	rate >>= fields[F_PLL_MD];
	rate >>= fields[F_CLDIV2];
	rate <<= fields[F_FBKSEL];

	if (fields[F_DQSOPEN] == 1 || fields[F_DQOPEN] == 1)
		rate >>= fields[F_CKDIV4_CA] == 1 ? 2 : 1;
	if (rate > INT_MAX)
		return -ERANGE;
	return dramc_normalize(rate);
}
EXPORT_SYMBOL_GPL(mtk_dramc_get_data_rate);

static int dramc_field_parse(struct dramc_field *f, const u32 *cells,
			     const struct mt6877_window *w)
{
	f->offset = cells[0];
	f->mask = cells[1];
	f->shift = cells[2];
	if (!mt6877_offset_valid(w, f->offset) ||
	    !f->mask || f->shift >= 32 || __ffs(f->mask) != f->shift)
		return -EINVAL;
	return 0;
}

static int dramc_field_get(struct device_node *np, const char *name,
			   struct dramc_field *f, const struct mt6877_window *w)
{
	u32 cells[3];
	int ret = of_property_read_u32_array(np, name, cells, ARRAY_SIZE(cells));

	if (ret)
		return ret;
	return dramc_field_parse(f, cells, w);
}

static int dramc_parse_fmeter(struct mt6877_dramc *d, struct device_node *np)
{
	const struct mt6877_window *ao = &d->bank[DDRPHY_AO][0];
	const struct mt6877_window *nao = &d->bank[DDRPHY_NAO][0];
	struct dramc_field *f;
	unsigned int i, id;
	u32 cells[DRAMC_PLLS * 3];
	u32 version, maxval;
	int ret;

	ret = of_property_read_u32(np, "fmeter_version", &version);
	if (ret)
		return ret;
	if (version != 1)
		return -EOPNOTSUPP;
	ret = of_property_read_u32(np, "crystal_freq", &d->crystal);
	if (ret)
		return ret;
	ret = of_property_read_u32(np, "shu_of", &d->shuffle_stride);
	if (ret)
		return ret;
	if (!d->crystal || !d->shuffle_stride ||
	    !IS_ALIGNED(d->shuffle_stride, 4))
		return -EINVAL;

	ret = dramc_field_get(np, "shu_lv", &d->shuffle, nao);
	if (ret)
		return ret;
	ret = dramc_field_get(np, "pll_id", &d->pll_id, nao);
	if (ret)
		return ret;
	if ((d->pll_id.mask >> d->pll_id.shift) >= DRAMC_PLLS)
		return -EINVAL;

	for (i = 0; i < F_COUNT; i++) {
		ret = of_property_read_u32_array(np, dramc_names[i], cells,
						 ARRAY_SIZE(cells));
		if (ret)
			return ret;
		for (id = 0; id < DRAMC_PLLS; id++) {
			f = &d->pll[id][i];
			ret = dramc_field_parse(f, &cells[3 * id], ao);
			if (ret)
				return ret;
			maxval = f->mask >> f->shift;
			if (i != F_SDMPCW && maxval >= 32)
				return -EINVAL;
			if (i >= F_FBKSEL && maxval > 1)
				return -EINVAL;
		}
	}
	return 0;
}

static int dramc_parse_lk(struct mt6877_dramc *d, struct device_node *np)
{
	struct mt6877_geometry *geo = &d->geometry;
	unsigned int i;
	u32 units[MT6877_MAX_RANKS];
	int ret;

	ret = mt6877_read_counts(np, geo);
	if (ret)
		return ret;
	ret = of_property_read_u32(np, "dram_type", &d->type);
	if (ret)
		return ret;
	ret = of_property_read_u32(np, "support_ch_cnt", &d->supported);
	if (ret)
		return ret;
	ret = of_property_read_u32(np, "mr_cnt", &d->nmr);
	if (ret)
		return ret;
	ret = of_property_read_u32(np, "freq_cnt", &d->nsteps);
	if (ret)
		return ret;
	if (d->supported < geo->channels || d->supported > MT6877_MAX_CHANNELS ||
	    d->nmr > DRAMC_MAX_MR || !d->nsteps || d->nsteps > DRAMC_MAX_STEPS)
		return -EINVAL;

	/* LK +0x1c0c8 uses rank_bytes >> 27 for DRAMC, unlike EMICEN. */
	ret = of_property_read_u32_array(np, "rk_size", units, geo->ranks);
	if (ret)
		return ret;
	for (i = 0; i < geo->ranks; i++) {
		if (!units[i])
			return -ENODATA;
		geo->rank_bytes[i] = (u64)units[i] << 27;
	}

	if (d->nmr) {
		ret = of_property_read_u32_array(np, "mr", d->mr, d->nmr * 2);
		if (ret)
			return ret;
	}
	ret = of_property_read_u32_array(np, "freq_step", d->freq, d->nsteps);
	if (ret)
		return ret;
	for (i = 0; i < d->nsteps; i++)
		if (!d->freq[i] || d->freq[i] > INT_MAX)
			return -EINVAL;

	return 0;
}

static int mt6877_dramc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct mt6877_dramc *d;
	u32 version;
	unsigned int ch, bank, index;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;
	if (mtk_dramc_ready())
		return -EBUSY;

	d = devm_kzalloc(dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	ret = dramc_parse_lk(d, np);
	if (ret) {
		dev_err(dev, "missing or invalid LK DRAMC data: %d\n", ret);
		return ret;
	}

	ret = mt6877_map_window(dev, np, DRAMC_BANKS * d->supported, &d->sleep);
	if (ret)
		return ret;
	for (ch = 0; ch < d->geometry.channels; ch++) {
		for (bank = 0; bank < DRAMC_BANKS; bank++) {
			index = bank * d->supported + ch;
			ret = mt6877_map_window(dev, np, index,
						 &d->bank[bank][ch]);
			if (ret)
				return ret;
		}
	}

	if (!of_property_read_u32(np, "mr4_version", &version) && version == 1) {
		ret = dramc_field_get(np, "mr4_rg", &d->mr4,
				      &d->bank[DRAMC_NAO][0]);
		if (ret)
			return ret;
		for (ch = 1; ch < d->geometry.channels; ch++)
			if (!mt6877_offset_valid(&d->bank[DRAMC_NAO][ch],
						  d->mr4.offset))
				return -EINVAL;

		d->has_mr4 = true;
	}

	ret = dramc_parse_fmeter(d, np);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, d);
	smp_store_release(&dramc, d);
	dev_info(dev, "DRAM type %u, %u channels, %u ranks, %u steps\n",
		 d->type, d->geometry.channels, d->geometry.ranks, d->nsteps);
	ret = mtk_dramc_get_data_rate();
	if (ret > 0)
		dev_info(dev, "DDR data rate %d MT/s\n", ret);
	else
		dev_warn(dev, "no stable DDR data rate (%d)\n", ret);
	return 0;
}

static const struct of_device_id mt6877_dramc_match[] = {
	{ .compatible = "mediatek,mt6877-dramc" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6877_dramc_match);

static struct platform_driver mt6877_dramc_driver = {
	.probe = mt6877_dramc_probe,
	.driver = {
		.name = "mt6877-dramc",
		.of_match_table = mt6877_dramc_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(mt6877_dramc_driver);

MODULE_DESCRIPTION("MediaTek MT6877 DRAM geometry and DDRPHY rate");
MODULE_LICENSE("GPL v2");
