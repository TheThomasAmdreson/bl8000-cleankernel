/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2019 MediaTek Inc.
 * Author: Argus Lin <argus.lin@mediatek.com>
 * BL8000 MT6359P subset of the GPL ruby MT6359 machine interface.
 */
#ifndef __BL8000_MT6359_H
#define __BL8000_MT6359_H

#include <linux/types.h>

struct snd_soc_component;

#define CODEC_MT6359_NAME "mtk-codec-mt6359"
#define MT6359_PHASE_MAX 42

enum {
	MT6359_MTKAIF_PROTOCOL_1,
	MT6359_MTKAIF_PROTOCOL_2,
	MT6359_MTKAIF_PROTOCOL_2_CLK_P2,
};

struct mt6359_codec_ops {
	int (*enable_dc_compensation)(bool enable);
	int (*set_lch_dc_compensation)(int value);
	int (*set_rch_dc_compensation)(int value);
	int (*adda_dl_gain_control)(bool mute);
};

/* Sleepable. The machine holds AFE runtime PM and the selected pins
 * through the phase sweep, final phase write, disable and result.
 * Always finish a successful enable, including on timeout or removal.
 */
int mt6359_set_codec_ops(struct snd_soc_component *c,
			 struct mt6359_codec_ops *ops);
int mt6359_set_mtkaif_protocol(struct snd_soc_component *c, int protocol);
int mt6359_mtkaif_calibration_enable(struct snd_soc_component *c);
int mt6359_set_mtkaif_calibration_phase(struct snd_soc_component *c,
					int phase_1, int phase_2, int phase_3);
int mt6359_mtkaif_calibration_disable(struct snd_soc_component *c);
int mt6359_mtkaif_calibration_result(struct snd_soc_component *c, bool valid);

#endif
