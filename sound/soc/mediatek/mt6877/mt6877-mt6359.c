// SPDX-License-Identifier: GPL-2.0
/*
 * mt6877-mt6359.c -- MT6877/MT6359 machine driver
 * Copyright (c) 2020 MediaTek Inc.
 * Author: Eason Yen <eason.yen@mediatek.com>
 *
 * BL8000: selected links from +1d28360, matched with the GPL 4.19.191
 * ruby machine driver. Reconstruct the board protocol, pin ownership
 * and phase search from +d7824..+d80c4. See Documentation/bl8000/audio.
 */
#include <linux/device.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <sound/control.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include "mt6877-afe-common.h"
#include "mt6877-afe-clk.h"
#include "../../codecs/mt6359.h"
#ifdef CONFIG_SND_SOC_AW88394
#include "../../codecs/bl8000-aw88394.h"
#endif

struct bl_card {
	struct snd_soc_card card;
	int phases[3];
};

static void collect_error(int *ret, int error)
{
	if (!*ret && error < 0)
		*ret = error;
}

/* +d7d64..+d7ef8. The done bits are sticky in the AP's *software*
 * state. Keep updating each completed lane until all lanes are done.
 * A late reading of one done bit must not forget a different lane. */
static int measure(struct regmap *top, unsigned int mask, int cycle[3])
{
	unsigned int monitor, done = 0, count, i;
	int ret;

	ret = regmap_update_bits(top, CKSYS_AUD_TOP_CFG, BIT(0), BIT(0));
	if (ret)
		goto clear;
	for (count = 0; count < 10000; count++) {
		ret = regmap_read(top, CKSYS_AUD_TOP_MON, &monitor);
		if (ret)
			break;
		done |= (monitor >> 28) & mask;
		for (i = 0; i < 3; ++i)
			if (done & BIT(i))
				cycle[i] = (monitor >> (4 * i)) & 15;
		if (done == mask)
			break;
		cpu_relax();
	}
	if (!ret && done != mask)
		ret = -ETIMEDOUT;
clear:
	collect_error(&ret, regmap_update_bits(top, CKSYS_AUD_TOP_CFG, BIT(0), 0));
	return ret;
}

static int sweep(struct mtk_base_afe *afe, struct snd_soc_component *codec,
		 unsigned int mask)
{
	struct mt6877_afe_private *p = afe->platform_priv;
	int first[3] = {}, cycle[3] = {}, setting[3] = {};
	int ret, phase, i;

	ret = regmap_update_bits(afe->regmap, AFE_AUD_PAD_TOP, 0xff, 0x38);
	if (!ret)
		ret = regmap_update_bits(afe->regmap, AFE_AUD_PAD_TOP, 0xff, 0x39);
	if (!ret)
		ret = regmap_update_bits(p->topckgen, CKSYS_AUD_TOP_CFG, 0xffff, 4);
	for (phase = 0; !ret && phase <= MT6359_PHASE_MAX; phase++) {
		ret = mt6359_set_mtkaif_calibration_phase(codec, phase, phase, phase);
		if (!ret)
			ret = measure(p->topckgen, mask, cycle);
		if (ret)
			break;
		for (i = 0; i < 3; i++) {
			if (!(mask & BIT(i)))
				continue;
			if (!phase)
				first[i] = cycle[i];
			if (cycle[i] == first[i] || p->mtkaif_chosen_phase[i] >= 0)
				continue;
			p->mtkaif_chosen_phase[i] = phase - 1;
			p->mtkaif_phase_cycle[i] = first[i];
			setting[i] = phase - 1;
		}
	}
	/* +d7f30. The PMIC receives zero for an undetected transition.
	 * AFE retains -1 and rejects capture on that lane. A measured phase
	 * of zero (first change at phase one) is a valid, distinct result. */
	if (!ret)
		ret = mt6359_set_mtkaif_calibration_phase(codec, setting[0],
							   setting[1], setting[2]);
	collect_error(&ret, regmap_update_bits(afe->regmap, AFE_AUD_PAD_TOP, 0xff, 0x38));
	return ret;
}

static int calibrate(struct mtk_base_afe *afe, struct snd_soc_component *codec)
{
	static const struct {
		int dai;
		int uplink;
	} pins[] = {
		{ MT6877_DAI_ADDA, 1 }, { MT6877_DAI_ADDA, 0 },
		{ MT6877_DAI_ADDA_CH34, 1 }, { MT6877_DAI_ADDA_CH34, 0 },
	};
	static const enum mt6877_afe_gpio in[] = {
		MT6877_AFE_GPIO_DAT_MISO0_ON,
		MT6877_AFE_GPIO_DAT_MISO1_ON,
		MT6877_AFE_GPIO_DAT_MISO2_ON,
	};
	struct mt6877_afe_private *p = afe->platform_priv;
	unsigned int acquired = 0, mask = 0, i;
	bool started = false;
	int ret;

	p->mtkaif_calibration_num_phase = MT6359_PHASE_MAX;
	for (i = 0; i < ARRAY_SIZE(in); i++) {
		p->mtkaif_chosen_phase[i] = -1;
		p->mtkaif_phase_cycle[i] = 0;
	}
	ret = pm_runtime_get_sync(afe->dev);
	if (ret < 0) {
		pm_runtime_put_noidle(afe->dev);
		return ret;
	}
	for (i = 0; i < ARRAY_SIZE(in); i++)
		if (mt6877_afe_gpio_is_prepared(afe, in[i]))
			mask |= BIT(i);
	/* This board has all three MISO pairs. Do not mask a broken pin
	 * lookup as the optional-lane variant of the general MTK algorithm. */
	if (mask != GENMASK(2, 0)) {
		ret = -ENODEV;
		goto out;
	}
	for (i = 0; i < ARRAY_SIZE(pins); i++) {
		ret = mt6877_afe_gpio_request(afe, true, pins[i].dai, pins[i].uplink);
		if (ret)
			goto out;
		acquired++;
	}
	ret = mt6359_mtkaif_calibration_enable(codec);
	if (ret)
		goto out;
	started = true;
	ret = sweep(afe, codec, mask);
	collect_error(&ret, mt6359_mtkaif_calibration_disable(codec));
out:
	for (i = 0; i < acquired; i++)
		collect_error(&ret, mt6877_afe_gpio_request(afe, false,
					pins[i].dai, pins[i].uplink));
	if (started)
		collect_error(&ret, mt6359_mtkaif_calibration_result(codec, !ret));
	collect_error(&ret, pm_runtime_put_sync(afe->dev));
	if (ret)
		for (i = 0; i < ARRAY_SIZE(in); i++)
			p->mtkaif_chosen_phase[i] = -1;
	return ret;
}

static int mt6877_mt6359_init(struct snd_soc_pcm_runtime *rtd)
{
	struct mt6359_codec_ops ops = {
		.enable_dc_compensation = mt6877_enable_dc_compensation,
		.set_lch_dc_compensation = mt6877_set_lch_dc_compensation,
		.set_rch_dc_compensation = mt6877_set_rch_dc_compensation,
		.adda_dl_gain_control = mt6877_adda_dl_gain_control,
	};
	struct bl_card *bl = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_component *component = snd_soc_rtdcom_lookup(rtd, AFE_PCM_NAME);
	struct snd_soc_component *codec = snd_soc_rtdcom_lookup(rtd, CODEC_MT6359_NAME);
	struct mtk_base_afe *afe;
	int ret;

	if (!component || !codec || codec != rtd->codec_dai->component)
		return -ENODEV;
	afe = snd_soc_component_get_drvdata(component);
	if (!afe || !afe->platform_priv || IS_ERR_OR_NULL(afe->platform_priv->topckgen))
		return -ENODEV;
	ret = mt6359_set_codec_ops(codec, &ops);
	if (!ret)
		ret = mt6359_set_mtkaif_protocol(codec, MT6359_MTKAIF_PROTOCOL_2_CLK_P2);
	if (ret)
		return ret;
	afe->platform_priv->mtkaif_protocol = MTKAIF_PROTOCOL_2_CLK_P2;
	ret = calibrate(afe, codec);
	if (ret) {
		dev_err(afe->dev, "MTKAIF phase search failed: %d\n", ret);
		return ret;
	}
	memcpy(bl->phases, afe->platform_priv->mtkaif_chosen_phase, sizeof(bl->phases));
	if (bl->phases[0] < 0 || bl->phases[1] < 0)
		dev_warn(afe->dev, "MTKAIF input transition missing, capture disabled\n");
	return 0;
}

static int phase_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *info)
{
	info->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	info->count = 3;
	info->value.integer.min = -1;
	info->value.integer.max = MT6359_PHASE_MAX;
	return 0;
}

static int phase_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *v)
{
	struct snd_soc_card *card = snd_kcontrol_chip(k);
	struct bl_card *bl = snd_soc_card_get_drvdata(card);
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(bl->phases); ++i)
		v->value.integer.value[i] = bl->phases[i];
	return 0;
}

static const struct snd_kcontrol_new bl_controls[] = {
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "BL8000 MTKAIF Phase",
		.access = SNDRV_CTL_ELEM_ACCESS_READ,
		.info = phase_info, .get = phase_get,
	},
};

#ifdef CONFIG_SND_SOC_AW88394
/* Image +d80c8, +d8260. Force 32-bit slots on the backend only.
 * The standard BL8000 DT does not request a separate MCLK pin. */
static int speaker_fixup(struct snd_soc_pcm_runtime *rtd,
			 struct snd_pcm_hw_params *params)
{
	struct snd_mask *fmt = hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT);

	if (params_rate(params) != 48000 || params_channels(params) != 2)
		return -EINVAL;
	snd_mask_none(fmt);
	params_set_format(params, SNDRV_PCM_FORMAT_S32_LE);
	return 0;
}

static int speaker_clock(struct snd_pcm_substream *s, struct snd_pcm_hw_params *p)
{
	struct snd_soc_pcm_runtime *rtd = s->private_data;

	if (params_rate(p) != 48000)
		return -EINVAL;
	return snd_soc_dai_set_sysclk(rtd->cpu_dai, 0,
				      params_rate(p) * 128, SND_SOC_CLOCK_OUT);
}

static const struct snd_soc_ops speaker_clk_ops = {
	.hw_params = speaker_clock,
};

#define AW_FMT (SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_CBS_CFS)
static const struct snd_soc_dai_link speaker_links[] = {
	{
		.name = "I2S3",
		.cpu_dai_name = "I2S3",
		.codec_dai_name = BL8000_AW_DAI_NAME,
		.no_pcm = 1, .dpcm_playback = 1,
		.ignore_pmdown_time = 1,
		.dai_fmt = AW_FMT,
		.be_hw_params_fixup = speaker_fixup,
	},
	{
		.name = "I2S0",
		.cpu_dai_name = "I2S0",
		.codec_dai_name = BL8000_AW_DAI_NAME,
		.no_pcm = 1, .dpcm_capture = 1,
		.dai_fmt = AW_FMT,
		.be_hw_params_fixup = speaker_fixup,
	},
};
#endif

/* Keep the matched link names, not the numbering of unused Android
 * frontends. Userspace resolves a PCM by name and direction. */
static const struct snd_soc_dai_link bl_links[] = {
	{
		.name = "Playback_1",
		.stream_name = "Playback_1",
		.cpu_dai_name = "DL1",
		.codec_name = "snd-soc-dummy",
		.codec_dai_name = "snd-soc-dummy-dai",
		.trigger = { SND_SOC_DPCM_TRIGGER_PRE, SND_SOC_DPCM_TRIGGER_PRE },
		.dynamic = 1,
		.dpcm_playback = 1,
		.ignore_pmdown_time = 1,
	},
	{
		.name = "Capture_1",
		.stream_name = "Capture_1",
		.cpu_dai_name = "UL1",
		.codec_name = "snd-soc-dummy",
		.codec_dai_name = "snd-soc-dummy-dai",
		.trigger = { SND_SOC_DPCM_TRIGGER_PRE, SND_SOC_DPCM_TRIGGER_PRE },
		.dynamic = 1,
		.dpcm_capture = 1,
	},
#ifdef CONFIG_BL8000_MD_VOICE
	/* +1d29a60. The audio samples stay in the AFE/MD pipeline. */
	{
		.name = "Hostless_Speech",
		.stream_name = "Hostless_Speech",
		.cpu_dai_name = "Hostless Speech DAI",
		.codec_name = "snd-soc-dummy",
		.codec_dai_name = "snd-soc-dummy-dai",
		.trigger = { SND_SOC_DPCM_TRIGGER_PRE, SND_SOC_DPCM_TRIGGER_PRE },
		.dynamic = 1,
		.dpcm_playback = 1,
		.dpcm_capture = 1,
		.ignore_pmdown_time = 1,
	},
	{
		.name = "PCM 2",
		.cpu_dai_name = "PCM 2",
		.codec_name = "snd-soc-dummy",
		.codec_dai_name = "snd-soc-dummy-dai",
		.no_pcm = 1,
		.dpcm_playback = 1,
		.dpcm_capture = 1,
		.ignore_pmdown_time = 1,
	},
#endif
	{
		.name = "Primary Codec",
		.cpu_dai_name = "ADDA",
		.codec_dai_name = "mt6359-snd-codec-aif1",
		.no_pcm = 1,
		.dpcm_playback = 1,
		.dpcm_capture = 1,
		.ignore_pmdown_time = 1,
		.init = mt6877_mt6359_init,
	},
};

static void put_node(void *node)
{
	of_node_put(node);
}

#ifdef CONFIG_SND_SOC_AW88394
/* This runs after deferred probes. If I2C6, the speaker node, or its
 * passive component is absent, keep the independent MT6359 paths usable. */
static int add_speaker(struct device *dev, struct device_node *afe,
		       struct snd_soc_dai_link *links)
{
	struct device_node *child, *speaker;
	const char *dai = NULL;
	u32 input, output;
	unsigned int i;
	int ret;

	if (of_property_read_u32(dev->of_node, "mtk_spk_i2s_in", &input) ||
	    of_property_read_u32(dev->of_node, "mtk_spk_i2s_out", &output) ||
	    input || output != 3)
		return -ENODEV;
	child = of_get_child_by_name(dev->of_node, "mediatek,speaker-codec");
	if (!child)
		return -ENODEV;
	speaker = of_parse_phandle(child, "sound-dai", 0);
	ret = snd_soc_of_get_dai_name(child, &dai);
	of_node_put(child);
	if (ret || !dai || strcmp(dai, BL8000_AW_DAI_NAME) ||
	    !speaker || !of_device_is_available(speaker) ||
	    !of_device_is_compatible(speaker, "mediatek,speaker_amp")) {
		of_node_put(speaker);
		return ret ?: -ENODEV;
	}
	ret = devm_add_action_or_reset(dev, put_node, speaker);
	if (ret)
		return ret;
	memcpy(links, speaker_links, sizeof(speaker_links));
	for (i = 0; i < ARRAY_SIZE(speaker_links); ++i) {
		links[i].cpu_of_node = afe;
		links[i].platform_of_node = afe;
		links[i].codec_of_node = speaker;
		if (of_property_read_bool(dev->of_node, "mtk_spk_i2s_mck"))
			links[i].ops = &speaker_clk_ops;
	}
	return ARRAY_SIZE(speaker_links);
}
#endif

static struct device_node *port_node(struct device *dev, const char *property,
				     const char *compatible)
{
	struct device_node *n = of_parse_phandle(dev->of_node, property, 0);
	int ret;

	if (!n || !of_device_is_available(n) || !of_device_is_compatible(n, compatible)) {
		of_node_put(n);
		return ERR_PTR(-ENODEV);
	}
	ret = devm_add_action_or_reset(dev, put_node, n);
	return ret ? ERR_PTR(ret) : n;
}

static int mt6877_mt6359_dev_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *afe, *codec;
	struct snd_soc_card *card;
	struct snd_soc_dai_link *links;
	struct bl_card *bl;
	unsigned int i, count = ARRAY_SIZE(bl_links);
#ifdef CONFIG_SND_SOC_AW88394
	int added;

	count += ARRAY_SIZE(speaker_links);
#endif

	afe = port_node(dev, "mediatek,platform", "mediatek,mt6877-sound");
	if (IS_ERR(afe))
		return PTR_ERR(afe);
	codec = port_node(dev, "mediatek,audio-codec", "mediatek,mt6359-sound");
	if (IS_ERR(codec))
		return PTR_ERR(codec);
	bl = devm_kzalloc(dev, sizeof(*bl), GFP_KERNEL);
	links = devm_kcalloc(dev, count, sizeof(*links), GFP_KERNEL);
	if (!bl || !links)
		return -ENOMEM;
	memcpy(links, bl_links, sizeof(bl_links));
	for (i = 0; i < ARRAY_SIZE(bl_links); i++) {
		links[i].cpu_of_node = afe;
		links[i].platform_of_node = afe;
		if (!links[i].codec_name)
			links[i].codec_of_node = codec;
	}
	card = &bl->card;
	card->dev = dev;
	card->owner = THIS_MODULE;
	card->name = "mt6877-mt6359";
	card->dai_link = links;
	card->num_links = ARRAY_SIZE(bl_links);
#ifdef CONFIG_SND_SOC_AW88394
	added = add_speaker(dev, afe, links + card->num_links);
	if (added > 0)
		card->num_links += added;
	else
		dev_warn(dev, "AW88394 unavailable (%d), internal codec only\n", added);
#endif
	card->controls = bl_controls;
	card->num_controls = ARRAY_SIZE(bl_controls);
	snd_soc_card_set_drvdata(card, bl);
	return devm_snd_soc_register_card(dev, card);
}

static const struct of_device_id mt6877_mt6359_dt_match[] = {
	{ .compatible = "mediatek,mt6877-mt6359-sound" },
	{}
};
MODULE_DEVICE_TABLE(of, mt6877_mt6359_dt_match);

static struct platform_driver mt6877_mt6359_driver = {
	.driver = {
		.name = "mt6877-mt6359",
		.of_match_table = mt6877_mt6359_dt_match,
		.pm = &snd_soc_pm_ops,
		.suppress_bind_attrs = true,
	},
	.probe = mt6877_mt6359_dev_probe,
};
static int __init bl8000_sound_init(void)
{
	return platform_driver_register(&mt6877_mt6359_driver);
}
late_initcall_sync(bl8000_sound_init);

MODULE_DESCRIPTION("Blackview BL8000 MT6877/MT6359P sound card");
MODULE_LICENSE("GPL v2");
