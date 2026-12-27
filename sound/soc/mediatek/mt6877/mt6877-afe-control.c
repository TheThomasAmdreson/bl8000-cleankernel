// SPDX-License-Identifier: GPL-2.0
/*
 *  MediaTek ALSA SoC Audio Control
 *
 *  Copyright (c) 2020 MediaTek Inc.
 *  Author: Eason Yen <eason.yen@mediatek.com>
 */

#include "mt6877-afe-common.h"
#include <linux/pm_runtime.h>

enum {
	MTK_AFE_RATE_8K = 0,
	MTK_AFE_RATE_11K = 1,
	MTK_AFE_RATE_12K = 2,
	MTK_AFE_RATE_384K = 3,
	MTK_AFE_RATE_16K = 4,
	MTK_AFE_RATE_22K = 5,
	MTK_AFE_RATE_24K = 6,
	MTK_AFE_RATE_352K = 7,
	MTK_AFE_RATE_32K = 8,
	MTK_AFE_RATE_44K = 9,
	MTK_AFE_RATE_48K = 10,
	MTK_AFE_RATE_88K = 11,
	MTK_AFE_RATE_96K = 12,
	MTK_AFE_RATE_176K = 13,
	MTK_AFE_RATE_192K = 14,
	MTK_AFE_RATE_260K = 15,
};

enum {
	MTK_AFE_DAI_MEMIF_RATE_8K = 0,
	MTK_AFE_DAI_MEMIF_RATE_16K = 1,
	MTK_AFE_DAI_MEMIF_RATE_32K = 2,
	MTK_AFE_DAI_MEMIF_RATE_48K = 3,
};

enum {
	MTK_AFE_PCM_RATE_8K = 0,
	MTK_AFE_PCM_RATE_16K = 1,
	MTK_AFE_PCM_RATE_32K = 2,
	MTK_AFE_PCM_RATE_48K = 3,
};

unsigned int mt6877_general_rate_transform(struct device *dev,
					   unsigned int rate)
{
	switch (rate) {
	case 8000:
		return MTK_AFE_RATE_8K;
	case 11025:
		return MTK_AFE_RATE_11K;
	case 12000:
		return MTK_AFE_RATE_12K;
	case 16000:
		return MTK_AFE_RATE_16K;
	case 22050:
		return MTK_AFE_RATE_22K;
	case 24000:
		return MTK_AFE_RATE_24K;
	case 32000:
		return MTK_AFE_RATE_32K;
	case 44100:
		return MTK_AFE_RATE_44K;
	case 48000:
		return MTK_AFE_RATE_48K;
	case 88200:
		return MTK_AFE_RATE_88K;
	case 96000:
		return MTK_AFE_RATE_96K;
	case 176400:
		return MTK_AFE_RATE_176K;
	case 192000:
		return MTK_AFE_RATE_192K;
	case 260000:
		return MTK_AFE_RATE_260K;
	case 352800:
		return MTK_AFE_RATE_352K;
	case 384000:
		return MTK_AFE_RATE_384K;
	default:
		dev_warn(dev, "%s(), rate %u invalid, use %d!!!\n",
			 __func__,
			 rate, MTK_AFE_RATE_48K);
		return MTK_AFE_RATE_48K;
	}
}

static unsigned int dai_memif_rate_transform(struct device *dev,
					     unsigned int rate)
{
	switch (rate) {
	case 8000:
		return MTK_AFE_DAI_MEMIF_RATE_8K;
	case 16000:
		return MTK_AFE_DAI_MEMIF_RATE_16K;
	case 32000:
		return MTK_AFE_DAI_MEMIF_RATE_32K;
	case 48000:
		return MTK_AFE_DAI_MEMIF_RATE_48K;
	default:
		dev_warn(dev, "%s(), rate %u invalid, use %d!!!\n",
			 __func__,
			 rate, MTK_AFE_DAI_MEMIF_RATE_16K);
		return MTK_AFE_DAI_MEMIF_RATE_16K;
	}
}

static unsigned int pcm_rate_transform(struct device *dev,
				       unsigned int rate)
{
	switch (rate) {
	case 8000:
		return MTK_AFE_PCM_RATE_8K;
	case 16000:
		return MTK_AFE_PCM_RATE_16K;
	case 32000:
		return MTK_AFE_PCM_RATE_32K;
	case 48000:
		return MTK_AFE_PCM_RATE_48K;
	default:
		dev_warn(dev, "%s(), rate %u invalid, use %d!!!\n",
			 __func__,
			 rate, MTK_AFE_PCM_RATE_32K);
		return MTK_AFE_PCM_RATE_32K;
	}
}

unsigned int mt6877_rate_transform(struct device *dev,
				   unsigned int rate, int aud_blk)
{
	switch (aud_blk) {
	case MT6877_MEMIF_DAI:
	case MT6877_MEMIF_MOD_DAI:
		return dai_memif_rate_transform(dev, rate);
	case MT6877_DAI_PCM_1:
	case MT6877_DAI_PCM_2:
		return pcm_rate_transform(dev, rate);
	default:
		return mt6877_general_rate_transform(dev, rate);
	}
}

/*
 * The codec callbacks have no context argument (Image +0xd7bc8).
 * Publish one fully initialised AFE; unbind must wait out callbacks.
 */
static DEFINE_MUTEX(owner_lock);
static struct mtk_base_afe *local_afe;

int mt6877_set_local_afe(struct mtk_base_afe *afe)
{
	int ret = 0;

	mutex_lock(&owner_lock);
	if (local_afe)
		ret = -EBUSY;
	else
		local_afe = afe;
	mutex_unlock(&owner_lock);
	return ret;
}

void mt6877_clear_local_afe(void *data)
{
	mutex_lock(&owner_lock);
	if (local_afe == data)
		local_afe = NULL;
	mutex_unlock(&owner_lock);
}

static int codec_write(unsigned int reg, unsigned int mask, unsigned int value)
{
	struct mtk_base_afe *afe;
	int ret;

	mutex_lock(&owner_lock);
	afe = local_afe;
	if (!afe || READ_ONCE(afe->sleeping)) {
		ret = -ENODEV;
		goto out;
	}
	ret = pm_runtime_get_sync(afe->dev);
	if (ret < 0) {
		pm_runtime_put_noidle(afe->dev);
		goto out;
	}
	ret = mask == ~0U ? regmap_write(afe->regmap, reg, value) :
			    regmap_update_bits(afe->regmap, reg, mask, value);
	pm_runtime_put(afe->dev);
out:
	mutex_unlock(&owner_lock);
	return ret;
}

int mt6877_enable_dc_compensation(bool enable)
{
	return codec_write(AFE_ADDA_DL_SDM_DCCOMP_CON, AUD_DC_COMP_EN_MASK_SFT,
			   enable ? AUD_DC_COMP_EN_MASK_SFT : 0);
}

int mt6877_set_lch_dc_compensation(int value)
{
	return codec_write(AFE_ADDA_DL_DC_COMP_CFG0, ~0U, value);
}

int mt6877_set_rch_dc_compensation(int value)
{
	return codec_write(AFE_ADDA_DL_DC_COMP_CFG1, ~0U, value);
}

int mt6877_adda_dl_gain_control(bool mute)
{
	unsigned int gain = mute ? MTK_AFE_ADDA_DL_GAIN_MUTE :
				   MTK_AFE_ADDA_DL_GAIN_NORMAL;

	return codec_write(AFE_ADDA_DL_SRC2_CON1, DL_2_GAIN_CTL_PRE_MASK_SFT,
			   gain << DL_2_GAIN_CTL_PRE_SFT);
}

int mt6877_dai_set_priv(struct mtk_base_afe *afe, int id, int priv_size,
			const void *priv_data)
{
	void *priv;

	if (id < 0 || id >= MT6877_DAI_NUM || priv_size <= 0)
		return -EINVAL;
	priv = devm_kzalloc(afe->dev, priv_size, GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	if (priv_data)
		memcpy(priv, priv_data, priv_size);
	afe->platform_priv->dai_priv[id] = priv;
	return 0;
}
