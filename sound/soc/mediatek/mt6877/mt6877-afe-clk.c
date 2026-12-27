// SPDX-License-Identifier: GPL-2.0
/*
 *  mt6877-afe-clk.c  --  MediaTek MT6877 afe clock ctrl
 *
 *  Copyright (c) 2020 MediaTek Inc.
 *  Author: Eason Yen <eason.yen@mediatek.com>
 */

#include <linux/clk.h>
#include <linux/regmap.h>
#include <linux/mfd/syscon.h>
#include <linux/arm-smccc.h> /* for Kernel Native SMC API */

#include "mt6877-afe-common.h"
#include "mt6877-afe-clk.h"

static const char * const aud_clks[CLK_NUM] = {
	[CLK_AFE] = "aud_afe_clk",
	[CLK_APLL22M] = "aud_22m_clk",
	[CLK_APLL24M] = "aud_24m_clk",
	[CLK_APLL1_TUNER] = "aud_apll1_tuner_clk",
	[CLK_APLL2_TUNER] = "aud_apll2_tuner_clk",
	[CLK_INFRA_SYS_AUDIO] = "aud_infra_clk",
	[CLK_INFRA_AUDIO_26M] = "aud_infra_26m_clk",
	[CLK_SCP_SYS_AUD] = "scp_sys_audio",
	[CLK_MUX_AUDIO] = "top_mux_audio",
	[CLK_MUX_AUDIO_H] = "top_mux_audio_h",
	[CLK_MUX_AUDIOINTBUS] = "top_mux_audio_int",
	[CLK_TOP_MAINPLL_D4_D4] = "top_mainpll_d4_d4",
	[CLK_TOP_MUX_AUD_1] = "top_mux_aud_1",
	[CLK_TOP_APLL1_CK] = "top_apll1_ck",
	[CLK_TOP_MUX_AUD_2] = "top_mux_aud_2",
	[CLK_TOP_APLL2_CK] = "top_apll2_ck",
	[CLK_TOP_MUX_AUD_ENG1] = "top_mux_aud_eng1",
	[CLK_TOP_APLL1_D4] = "top_apll1_d4",
	[CLK_TOP_MUX_AUD_ENG2] = "top_mux_aud_eng2",
	[CLK_TOP_APLL2_D4] = "top_apll2_d4",
	[CLK_TOP_I2S0_M_SEL] = "top_i2s0_m_sel",
	[CLK_TOP_I2S1_M_SEL] = "top_i2s1_m_sel",
	[CLK_TOP_I2S2_M_SEL] = "top_i2s2_m_sel",
	[CLK_TOP_I2S3_M_SEL] = "top_i2s3_m_sel",
	[CLK_TOP_I2S4_M_SEL] = "top_i2s4_m_sel",
	[CLK_TOP_I2S5_M_SEL] = "top_i2s5_m_sel",
	[CLK_TOP_I2S6_M_SEL] = "top_i2s6_m_sel",
	[CLK_TOP_I2S7_M_SEL] = "top_i2s7_m_sel",
	[CLK_TOP_I2S8_M_SEL] = "top_i2s8_m_sel",
	[CLK_TOP_I2S9_M_SEL] = "top_i2s9_m_sel",
	[CLK_TOP_APLL12_DIV0] = "top_apll12_div0",
	[CLK_TOP_APLL12_DIV1] = "top_apll12_div1",
	[CLK_TOP_APLL12_DIV2] = "top_apll12_div2",
	[CLK_TOP_APLL12_DIV3] = "top_apll12_div3",
	[CLK_TOP_APLL12_DIV4] = "top_apll12_div4",
	[CLK_TOP_APLL12_DIVB] = "top_apll12_divb",
	[CLK_TOP_APLL12_DIV5] = "top_apll12_div5",
	[CLK_TOP_APLL12_DIV6] = "top_apll12_div6",
	[CLK_TOP_APLL12_DIV7] = "top_apll12_div7",
	[CLK_TOP_APLL12_DIV8] = "top_apll12_div8",
	[CLK_TOP_APLL12_DIV9] = "top_apll12_div9",
	[CLK_CLK26M] = "top_clk26m_clk",
};

/*
 * Factory Image +0xef138c, +0xef3314 and +0xef341c.
 * Fixed audio-only requests. No address or user-controlled arguments.
 */
static int audio_smc(unsigned int op)
{
	struct arm_smccc_res result;

	arm_smccc_smc(0xc2000517, op, 0, 0, 0, 0, 0, 0, &result);
	return (s32)result.a0 < 0 ? -EIO : 0;
}

int mt6877_audio_init(void)
{
	return audio_smc(0);
}

/* Serialised with allocation and hw_free by afe->lock. */
int mt6877_afe_dram_request(struct device *dev)
{
	struct mtk_base_afe *afe = dev_get_drvdata(dev);
	struct mt6877_afe_private *priv = afe->platform_priv;
	int ret;

	if (!priv->dram_users) {
		ret = audio_smc(1);
		if (ret)
			return ret;
	}
	priv->dram_users++;
	return 0;
}

int mt6877_afe_dram_release(struct device *dev)
{
	struct mtk_base_afe *afe = dev_get_drvdata(dev);
	struct mt6877_afe_private *priv = afe->platform_priv;

	if (!priv->dram_users)
		return -EINVAL;
	if (--priv->dram_users)
		return 0;
	return audio_smc(2);
}

int mt6877_init_clock(struct mtk_base_afe *afe)
{
	struct mt6877_afe_private *priv = afe->platform_priv;
	struct device *dev = afe->dev;
	unsigned int i;

	priv->clk = devm_kcalloc(dev, CLK_NUM, sizeof(*priv->clk), GFP_KERNEL);
	if (!priv->clk)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(aud_clks); i++) {
		priv->clk[i] = devm_clk_get(dev, aud_clks[i]);
		if (IS_ERR(priv->clk[i]))
			return PTR_ERR(priv->clk[i]);
	}
	priv->topckgen = syscon_regmap_lookup_by_phandle(dev->of_node,
							  "topckgen");
	if (IS_ERR(priv->topckgen))
		return PTR_ERR(priv->topckgen);
	priv->infracfg_ao = syscon_regmap_lookup_by_phandle(dev->of_node,
							     "infracfg_ao");
	return PTR_ERR_OR_ZERO(priv->infracfg_ao);
}

/* Keep PG_AUDIO first and last so gates remain accessible on rollback. */
static const int domain_order[] = {
	CLK_SCP_SYS_AUD, CLK_INFRA_SYS_AUDIO, CLK_INFRA_AUDIO_26M,
	CLK_MUX_AUDIO, CLK_MUX_AUDIOINTBUS, CLK_AFE
};

static void unwind_domain(struct clk **clk, unsigned int acquired)
{
	while (acquired)
		clk_disable_unprepare(clk[domain_order[--acquired]]);
}

int mt6877_afe_enable_clock(struct mtk_base_afe *afe)
{
	struct clk **clk = afe->platform_priv->clk;
	unsigned int acquired = 0;
	int ret;

	while (acquired < ARRAY_SIZE(domain_order)) {
		int id = domain_order[acquired];

		ret = clk_prepare_enable(clk[id]);
		if (ret)
			goto fail;
		acquired++;
		if (id == CLK_MUX_AUDIO || id == CLK_MUX_AUDIOINTBUS) {
			ret = clk_set_parent(clk[id], clk[CLK_CLK26M]);
			if (ret)
				goto fail;
		}
	}
	return 0;
fail:
	unwind_domain(clk, acquired);
	return ret;
}

void mt6877_afe_disable_clock(struct mtk_base_afe *afe)
{
	unwind_domain(afe->platform_priv->clk, ARRAY_SIZE(domain_order));
}

struct apll_path {
	int mux, parent, engine, divider, gate, tuner;
	unsigned int cfg, value, mask;
};

static const struct apll_path apll[] = {
	[MT6877_APLL1] = {
		CLK_TOP_MUX_AUD_1, CLK_TOP_APLL1_CK, CLK_TOP_MUX_AUD_ENG1,
		CLK_TOP_APLL1_D4, CLK_APLL22M, CLK_APLL1_TUNER,
		AFE_APLL1_TUNER_CFG, 0x832, AFE_22M_ON_MASK_SFT,
	},
	[MT6877_APLL2] = {
		CLK_TOP_MUX_AUD_2, CLK_TOP_APLL2_CK, CLK_TOP_MUX_AUD_ENG2,
		CLK_TOP_APLL2_D4, CLK_APLL24M, CLK_APLL2_TUNER,
		AFE_APLL2_TUNER_CFG, 0x634, AFE_24M_ON_MASK_SFT,
	},
};

static void drop_mux(struct mtk_base_afe *afe, int id)
{
	struct clk **clk = afe->platform_priv->clk;

	if (clk_set_parent(clk[id], clk[CLK_CLK26M]))
		dev_warn_ratelimited(afe->dev, "failed to park %s\n", aud_clks[id]);
	clk_disable_unprepare(clk[id]);
}

static int start_mux(struct clk **clk, int id, int parent)
{
	int ret = clk_prepare_enable(clk[id]);

	if (ret)
		return ret;
	ret = clk_set_parent(clk[id], clk[parent]);
	if (ret)
		clk_disable_unprepare(clk[id]);
	return ret;
}

/* DAPM owns the two shared supplies. Each POST_PMD balances one PRE_PMU. */
static int enable_apll(struct mtk_base_afe *afe, unsigned int index)
{
	const struct apll_path *p = &apll[index];
	struct mt6877_afe_private *priv = afe->platform_priv;
	struct clk **clk = priv->clk;
	int ret;

	if (priv->apll_on[index])
		return 0;
	ret = start_mux(clk, p->mux, p->parent);
	if (ret)
		return ret;
	ret = start_mux(clk, p->engine, p->divider);
	if (ret)
		goto mux;
	ret = clk_prepare_enable(clk[p->gate]);
	if (ret)
		goto engine;
	ret = clk_prepare_enable(clk[p->tuner]);
	if (ret)
		goto gate;
	ret = regmap_update_bits(afe->regmap, p->cfg, 0xfff7, p->value);
	if (!ret)
		ret = regmap_update_bits(afe->regmap, p->cfg, BIT(0), BIT(0));
	if (!ret)
		ret = regmap_update_bits(afe->regmap, AFE_HD_ENGEN_ENABLE,
					 p->mask, p->mask);
	if (!ret) {
		priv->apll_on[index] = true;
		return 0;
	}
	regmap_update_bits(afe->regmap, p->cfg, BIT(0), 0);
	clk_disable_unprepare(clk[p->tuner]);
gate:
	clk_disable_unprepare(clk[p->gate]);
engine:
	drop_mux(afe, p->engine);
mux:
	drop_mux(afe, p->mux);
	return ret;
}

static void disable_apll(struct mtk_base_afe *afe, unsigned int index)
{
	const struct apll_path *p = &apll[index];
	struct mt6877_afe_private *priv = afe->platform_priv;

	if (!priv->apll_on[index])
		return;
	regmap_update_bits(afe->regmap, AFE_HD_ENGEN_ENABLE, p->mask, 0);
	regmap_update_bits(afe->regmap, p->cfg, BIT(0), 0);
	clk_disable_unprepare(priv->clk[p->tuner]);
	clk_disable_unprepare(priv->clk[p->gate]);
	drop_mux(afe, p->engine);
	drop_mux(afe, p->mux);
	priv->apll_on[index] = false;
}

int mt6877_apll1_enable(struct mtk_base_afe *afe)
{
	return enable_apll(afe, MT6877_APLL1);
}

void mt6877_apll1_disable(struct mtk_base_afe *afe)
{
	disable_apll(afe, MT6877_APLL1);
}

int mt6877_apll2_enable(struct mtk_base_afe *afe)
{
	return enable_apll(afe, MT6877_APLL2);
}

void mt6877_apll2_disable(struct mtk_base_afe *afe)
{
	disable_apll(afe, MT6877_APLL2);
}

int mt6877_get_apll_rate(struct mtk_base_afe *afe, int apll)
{
	return (apll == MT6877_APLL1) ? 180633600 : 196608000;
}

int mt6877_get_apll_by_rate(struct mtk_base_afe *afe, int rate)
{
	return ((rate % 8000) == 0) ? MT6877_APLL2 : MT6877_APLL1;
}

int mt6877_get_apll_by_name(struct mtk_base_afe *afe, const char *name)
{
	if (strcmp(name, APLL1_W_NAME) == 0)
		return MT6877_APLL1;
	else
		return MT6877_APLL2;
}

int mt6877_mck_enable(struct mtk_base_afe *afe, int id, int rate)
{
	struct mt6877_afe_private *priv = afe->platform_priv;
	struct clk **clk = priv->clk;
	int sel, div, parent, ret;

	if ((id != MT6877_I2S0_MCK && id != MT6877_I2S3_MCK) || rate <= 0)
		return -EINVAL;
	if (priv->mck_on[id])
		return -EBUSY;
	sel = CLK_TOP_I2S0_M_SEL + id;
	div = CLK_TOP_APLL12_DIV0 + id;
	parent = mt6877_get_apll_by_rate(afe, rate) == MT6877_APLL1 ?
		 CLK_TOP_MUX_AUD_1 : CLK_TOP_MUX_AUD_2;
	ret = start_mux(clk, sel, parent);
	if (ret)
		return ret;
	ret = clk_prepare_enable(clk[div]);
	if (ret)
		goto fail;
	ret = clk_set_rate(clk[div], rate);
	if (ret) {
		clk_disable_unprepare(clk[div]);
		goto fail;
	}
	priv->mck_on[id] = true;
	return 0;
fail:
	clk_disable_unprepare(clk[sel]);
	return ret;
}

void mt6877_mck_disable(struct mtk_base_afe *afe, int id)
{
	struct mt6877_afe_private *priv = afe->platform_priv;

	if ((id != MT6877_I2S0_MCK && id != MT6877_I2S3_MCK) || !priv->mck_on[id])
		return;
	clk_disable_unprepare(priv->clk[CLK_TOP_APLL12_DIV0 + id]);
	clk_disable_unprepare(priv->clk[CLK_TOP_I2S0_M_SEL + id]);
	priv->mck_on[id] = false;
}
