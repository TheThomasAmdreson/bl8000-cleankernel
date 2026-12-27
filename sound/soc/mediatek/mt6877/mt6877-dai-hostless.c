// SPDX-License-Identifier: GPL-2.0
/*
 *  MediaTek ALSA SoC Audio DAI Hostless Control
 *
 *  Copyright (c) 2020 MediaTek Inc.
 *  Author: Eason Yen <eason.yen@mediatek.com>
 */

#include "mt6877-afe-common.h"

static const struct snd_pcm_hardware mt6877_hostless_hardware = {
	.info = (SNDRV_PCM_INFO_INTERLEAVED),
	.period_bytes_min = 256,
	.period_bytes_max = 4 * 48 * 1024,
	.periods_min = 2,
	.periods_max = 256,
	.buffer_bytes_max = 4 * 48 * 1024,
	.fifo_size = 0,
};

/* dai component */
static const struct snd_soc_dapm_route mtk_dai_hostless_routes[] = {
	{"ADDA_DL_CH1", "PCM_2_CAP_CH1", "Hostless Speech DL"},
	{"ADDA_DL_CH2", "PCM_2_CAP_CH1", "Hostless Speech DL"},
	{"ADDA_DL_CH2", "PCM_2_CAP_CH2", "Hostless Speech DL"},
	{"ADDA_DL_CH3", "PCM_2_CAP_CH1", "Hostless Speech DL"},
	{"ADDA_DL_CH4", "PCM_2_CAP_CH1", "Hostless Speech DL"},
	{"ADDA_DL_CH4", "PCM_2_CAP_CH2", "Hostless Speech DL"},
	{"I2S3_CH1", "PCM_2_CAP_CH1", "Hostless Speech DL"},
	{"I2S3_CH2", "PCM_2_CAP_CH1", "Hostless Speech DL"},
	{"I2S3_CH2", "PCM_2_CAP_CH2", "Hostless Speech DL"},
	{"PCM_2_PB_CH1", "ADDA_UL_CH1", "Hostless Speech DL"},
	{"PCM_2_PB_CH1", "ADDA_UL_CH2", "Hostless Speech DL"},
	{"PCM_2_PB_CH1", "ADDA_UL_CH3", "Hostless Speech DL"},
	{"PCM_2_PB_CH2", "ADDA_UL_CH1", "Hostless Speech DL"},
	{"PCM_2_PB_CH2", "ADDA_UL_CH2", "Hostless Speech DL"},
	{"PCM_2_PB_CH2", "ADDA_UL_CH3", "Hostless Speech DL"},
	{"PCM_2_PB_CH3", "ADDA_UL_CH3", "Hostless Speech DL"},
	{"Hostless Speech UL", NULL, "PCM 2 Capture"},
	{"Hostless Speech UL", NULL, "ADDA_UL_Mux"},
	{"Hostless Speech UL", NULL, "ADDA_CH34_UL_Mux"},
	{"PCM_2_PB_CH4", "I2S0_CH1", "Hostless_Sph_Echo_Ref_DL"},
	{"PCM_2_PB_CH4", "I2S0_CH2", "Hostless_Sph_Echo_Ref_DL"},
	{"PCM_2_PB_CH5", "I2S0_CH2", "Hostless_Sph_Echo_Ref_DL"},
	{"Hostless_Sph_Echo_Ref_UL", NULL, "I2S0"},
	{"I2S3", NULL, "Hostless_Spk_Init_DL"},
	{"ADDA Playback", NULL, "Hostless_ADDA_DL_I2S_OUT DL"},
	{"I2S3", NULL, "Hostless_ADDA_DL_I2S_OUT DL"},
};

/* dai ops */
static int mtk_dai_hostless_startup(struct snd_pcm_substream *substream,
				    struct snd_soc_dai *dai)
{
	int ret;

	ret = snd_soc_set_runtime_hwparams(substream, &mt6877_hostless_hardware);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_integer(substream->runtime,
					    SNDRV_PCM_HW_PARAM_PERIODS);
	if (ret < 0)
		return ret;
	return mt6877_open_stream(snd_soc_dai_get_drvdata(dai));
}

static void mt6877_hostless_shutdown(struct snd_pcm_substream *substream,
				     struct snd_soc_dai *dai)
{
	mt6877_close_stream(snd_soc_dai_get_drvdata(dai));
}

static int mt6877_hostless_trigger(struct snd_pcm_substream *substream,
				    int cmd, struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);

	if (cmd == SNDRV_PCM_TRIGGER_START || cmd == SNDRV_PCM_TRIGGER_RESUME) {
		if (!READ_ONCE(afe->powered) || READ_ONCE(afe->route_error))
			return -EIO;
	}
	return 0;
}

static const struct snd_soc_dai_ops mtk_dai_hostless_ops = {
	.trigger = mt6877_hostless_trigger,
	.startup = mtk_dai_hostless_startup,
	.shutdown = mt6877_hostless_shutdown,
};

/* dai driver */
#define MTK_HOSTLESS_RATES (SNDRV_PCM_RATE_8000_48000 |\
			   SNDRV_PCM_RATE_88200 |\
			   SNDRV_PCM_RATE_96000 |\
			   SNDRV_PCM_RATE_176400 |\
			   SNDRV_PCM_RATE_192000)

#define MTK_HOSTLESS_FORMATS (SNDRV_PCM_FMTBIT_S16_LE |\
			     SNDRV_PCM_FMTBIT_S24_LE |\
			     SNDRV_PCM_FMTBIT_S32_LE)

static struct snd_soc_dai_driver mtk_dai_hostless_driver[] = {
	{
		.name = "Hostless Speech DAI",
		.id = MT6877_DAI_HOSTLESS_SPEECH,
		.playback = {
			.stream_name = "Hostless Speech DL",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_HOSTLESS_RATES,
			.formats = MTK_HOSTLESS_FORMATS,
		},
		.capture = {
			.stream_name = "Hostless Speech UL",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_HOSTLESS_RATES,
			.formats = MTK_HOSTLESS_FORMATS,
		},
		.ops = &mtk_dai_hostless_ops,
	},
	{
		.name = "Hostless_Sph_Echo_Ref_DAI",
		.id = MT6877_DAI_HOSTLESS_SPH_ECHO_REF,
		.playback = {
			.stream_name = "Hostless_Sph_Echo_Ref_DL",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_HOSTLESS_RATES,
			.formats = MTK_HOSTLESS_FORMATS,
		},
		.capture = {
			.stream_name = "Hostless_Sph_Echo_Ref_UL",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_HOSTLESS_RATES,
			.formats = MTK_HOSTLESS_FORMATS,
		},
		.ops = &mtk_dai_hostless_ops,
	},
	{
		.name = "Hostless_Spk_Init_DAI",
		.id = MT6877_DAI_HOSTLESS_SPK_INIT,
		.playback = {
			.stream_name = "Hostless_Spk_Init_DL",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_HOSTLESS_RATES,
			.formats = MTK_HOSTLESS_FORMATS,
		},
		.capture = {
			.stream_name = "Hostless_Spk_Init_UL",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_HOSTLESS_RATES,
			.formats = MTK_HOSTLESS_FORMATS,
		},
		.ops = &mtk_dai_hostless_ops,
	},
	{
		.name = "Hostless_ADDA_DL_I2S_OUT DAI",
		.id = MT6877_DAI_HOSTLESS_IMPEDANCE,
		.playback = {
			.stream_name = "Hostless_ADDA_DL_I2S_OUT DL",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_HOSTLESS_RATES,
			.formats = MTK_HOSTLESS_FORMATS,
		},
		.ops = &mtk_dai_hostless_ops,
	},
};

int mt6877_dai_hostless_register(struct mtk_base_afe *afe)
{
	struct mtk_base_afe_dai *dai;

	dev_dbg(afe->dev, "%s()\n", __func__);

	dai = devm_kzalloc(afe->dev, sizeof(*dai), GFP_KERNEL);
	if (!dai)
		return -ENOMEM;

	list_add(&dai->list, &afe->sub_dais);

	dai->dai_drivers = mtk_dai_hostless_driver;
	dai->num_dai_drivers = ARRAY_SIZE(mtk_dai_hostless_driver);

	dai->dapm_routes = mtk_dai_hostless_routes;
	dai->num_dapm_routes = ARRAY_SIZE(mtk_dai_hostless_routes);

	return 0;
}
