/* SPDX-License-Identifier: GPL-2.0 */
/*
 * mt6877-afe-common.h  --  MediaTek MT6877 audio driver definitions
 *
 * Copyright (c) 2020 MediaTek Inc.
 * Author: Eason Yen <eason.yen@mediatek.com>
 */

#ifndef _MT6877_AFE_COMMON_H_
#define _MT6877_AFE_COMMON_H_
#include <sound/soc.h>
#include <linux/list.h>
#include <linux/regmap.h>
#include "mt6877-reg.h"
#include <linux/bitmap.h>
#include <linux/interrupt.h>
#include <linux/mutex.h>
#include <linux/pm_runtime.h>
#include <linux/spinlock.h>
#include <sound/pcm_params.h>
#include <sound/memalloc.h>
#include "mt6877-afe-gpio.h"

#define AFE_PCM_NAME "mtk-afe-pcm"

enum {
	MT6877_MEMIF_DL1,
	MT6877_MEMIF_DL12,
	MT6877_MEMIF_DL2,
	MT6877_MEMIF_DL3,
	MT6877_MEMIF_DL4,
	MT6877_MEMIF_DL5,
	MT6877_MEMIF_DL6,
	MT6877_MEMIF_DL7,
	MT6877_MEMIF_DL8,
	MT6877_MEMIF_DL9,
	MT6877_MEMIF_DAI,
	MT6877_MEMIF_DAI2,
	MT6877_MEMIF_MOD_DAI,
	MT6877_MEMIF_VUL12,
	MT6877_MEMIF_VUL2,
	MT6877_MEMIF_VUL3,
	MT6877_MEMIF_VUL4,
	MT6877_MEMIF_VUL5,
	MT6877_MEMIF_VUL6,
	MT6877_MEMIF_AWB,
	MT6877_MEMIF_AWB2,
	MT6877_MEMIF_NUM,
	MT6877_DAI_ADDA = MT6877_MEMIF_NUM,
	MT6877_DAI_ADDA_CH34,
	MT6877_DAI_AP_DMIC,
	MT6877_DAI_AP_DMIC_CH34,
	MT6877_DAI_VOW,
	MT6877_DAI_CONNSYS_I2S,
	MT6877_DAI_I2S_0,
	MT6877_DAI_I2S_1,
	MT6877_DAI_I2S_2,
	MT6877_DAI_I2S_3,
	MT6877_DAI_I2S_5,
	MT6877_DAI_I2S_6,
	MT6877_DAI_I2S_7,
	MT6877_DAI_I2S_8,
	MT6877_DAI_I2S_9,
	MT6877_DAI_HW_GAIN_1,
	MT6877_DAI_HW_GAIN_2,
	MT6877_DAI_SRC_1,
	MT6877_DAI_SRC_2,
	MT6877_DAI_PCM_1,
	MT6877_DAI_PCM_2,
	MT6877_DAI_HOSTLESS_LPBK,
	MT6877_DAI_HOSTLESS_FM,
	MT6877_DAI_HOSTLESS_HW_GAIN_AAUDIO,
	MT6877_DAI_HOSTLESS_SRC_AAUDIO,
	MT6877_DAI_HOSTLESS_SPEECH,
	MT6877_DAI_HOSTLESS_SPH_ECHO_REF,
	MT6877_DAI_HOSTLESS_SPK_INIT,
	MT6877_DAI_HOSTLESS_IMPEDANCE,
	MT6877_DAI_HOSTLESS_SRC_1,
	MT6877_DAI_HOSTLESS_SRC_BARGEIN,
	MT6877_DAI_HOSTLESS_UL1,
	MT6877_DAI_HOSTLESS_UL2,
	MT6877_DAI_HOSTLESS_UL3,
	MT6877_DAI_HOSTLESS_UL6,
	MT6877_DAI_NUM,
};


enum {
	MT6877_IRQ_0,
	MT6877_IRQ_1,
	MT6877_IRQ_2,
	MT6877_IRQ_3,
	MT6877_IRQ_4,
	MT6877_IRQ_5,
	MT6877_IRQ_6,
	MT6877_IRQ_7,
	MT6877_IRQ_8,
	MT6877_IRQ_9,
	MT6877_IRQ_10,
	MT6877_IRQ_11,
	MT6877_IRQ_12,
	MT6877_IRQ_13,
	MT6877_IRQ_14,
	MT6877_IRQ_15,
	MT6877_IRQ_16,
	MT6877_IRQ_17,
	MT6877_IRQ_18,
	MT6877_IRQ_19,
	MT6877_IRQ_20,
	MT6877_IRQ_21,
	MT6877_IRQ_22,
	MT6877_IRQ_23,
	MT6877_IRQ_24,
	MT6877_IRQ_25,
	MT6877_IRQ_26,
	MT6877_IRQ_NUM,
};

enum {
	MTKAIF_PROTOCOL_1 = 0,
	MTKAIF_PROTOCOL_2,
	MTKAIF_PROTOCOL_2_CLK_P2,
};

enum {
	MTK_AFE_ADDA_DL_GAIN_MUTE = 0,
	MTK_AFE_ADDA_DL_GAIN_NORMAL = 0xf74f,
	/* SA suggest apply -0.3db to audio/speech path */
};

/* MCLK */
enum {
	MT6877_I2S0_MCK = 0,
	MT6877_I2S1_MCK,
	MT6877_I2S2_MCK,
	MT6877_I2S3_MCK,
	MT6877_I2S4_MCK,
	MT6877_I2S4_BCK,
	MT6877_I2S5_MCK,
	MT6877_I2S6_MCK,
	MT6877_I2S7_MCK,
	MT6877_I2S8_MCK,
	MT6877_I2S9_MCK,
	MT6877_MCK_NUM,
};

/* Private copies of the GPL MediaTek 4.19 smartphone descriptors.
 * The upstream common/ drivers used by other SoCs have a different ABI.
 * Copyright (c) 2016 MediaTek Inc. Author: Garlic Tseng <garlic.tseng@mediatek.com>.
 */
struct mtk_base_memif_data {
	int id;
	const char *name;
	int reg_ofs_base;
	int reg_ofs_cur;
	int reg_ofs_end;
	int reg_ofs_base_msb;
	int reg_ofs_cur_msb;
	int reg_ofs_end_msb;
	int fs_reg;
	int fs_shift;
	int fs_maskbit;
	int mono_reg;
	int mono_shift;
	int mono_invert;
	int quad_ch_reg;
	int quad_ch_mask_shift;
	int quad_ch_shift;
	int enable_reg;
	int enable_shift;
	int hd_reg;
	int hd_shift;
	int msb_reg;
	int msb_shift;
	int msb2_reg;
	int msb2_shift;
	int agent_disable_reg;
	int agent_disable_shift;
	/* playback memif only */
	int pbuf_reg;
	int pbuf_mask_shift;
	int pbuf_shift;
	int minlen_reg;
	int minlen_mask_shift;
	int minlen_shift;
};

struct mtk_base_irq_data {
	int id;
	int irq_cnt_reg;
	int irq_cnt_shift;
	int irq_cnt_maskbit;
	int irq_fs_reg;
	int irq_fs_shift;
	int irq_fs_maskbit;
	int irq_en_reg;
	int irq_en_shift;
	int irq_clr_reg;
	int irq_clr_shift;
	int irq_ap_en_reg;
	int irq_ap_en_shift;
	int irq_scp_en_reg;
	int irq_scp_en_shift;
};

struct mtk_base_afe_dai {
	struct snd_soc_dai_driver *dai_drivers;
	unsigned int num_dai_drivers;

	const struct snd_kcontrol_new *controls;
	unsigned int num_controls;
	const struct snd_soc_dapm_widget *dapm_widgets;
	unsigned int num_dapm_widgets;
	const struct snd_soc_dapm_route *dapm_routes;
	unsigned int num_dapm_routes;

	struct list_head list;
};

struct mt6877_afe_private {
	struct clk **clk;
	struct regmap *topckgen;
	struct regmap *infracfg_ao;
	struct pinctrl *pinctrl;
	struct pinctrl_state *pins[MT6877_AFE_GPIO_GPIO_NUM];
	unsigned int pin_users[MT6877_AFE_GPIO_GPIO_NUM / 2];
	struct mutex pins_lock;
	void *dai_priv[MT6877_DAI_NUM];
	int mtkaif_protocol;
	int mtkaif_chosen_phase[4];
	int mtkaif_phase_cycle[4];
	int mtkaif_calibration_num_phase;
	int mtkaif_adda6_only;
	int stf_positive_gain_db;
	unsigned int dram_users;
	bool apll_on[2];
	bool mck_on[MT6877_MCK_NUM];
};

struct mt6877_stream {
	struct snd_dma_buffer buffer;
	struct snd_pcm_substream *substream;
	unsigned int first, blocks;
	bool running, allocated, routed_here;
};

struct mtk_base_afe {
	struct device *dev;
	struct regmap *regmap;
	struct mt6877_afe_private *platform_priv;
	struct list_head sub_dais;

	int irq;
	spinlock_t irq_lock; /* stream publication, engine and IRQ enable */
	struct mt6877_stream streams[MT6877_MEMIF_NUM];
	struct mutex lock; /* SRAM blocks, DRAM votes, open and system sleep */
	void __iomem *sram;
	dma_addr_t sram_base;
	unsigned long sram_used;
	unsigned int sram_blocks;
	unsigned int users;
	bool powered, sleeping;
	int route_error;
};

/* 4.19 dapm_seq_check_event() logs a failed PRE_PMU without propagating
 * its error. Never start a stream on a partially configured path.
 */
static inline int mt6877_route_result(struct mtk_base_afe *afe, int ret)
{
	if (ret < 0)
		WRITE_ONCE(afe->route_error, ret);
	return ret;
}

int mt6877_dai_adda_register(struct mtk_base_afe *afe);
int mt6877_dai_i2s_register(struct mtk_base_afe *afe);
int mt6877_dai_pcm_register(struct mtk_base_afe *afe);
int mt6877_dai_hostless_register(struct mtk_base_afe *afe);
int mt6877_add_memif_routes(struct snd_soc_component *component);
int mt6877_add_misc_control(struct snd_soc_component *component);
int mt6877_set_local_afe(struct mtk_base_afe *afe);
void mt6877_clear_local_afe(void *data);
int mt6877_open_stream(struct mtk_base_afe *afe);
void mt6877_close_stream(struct mtk_base_afe *afe);

unsigned int mt6877_general_rate_transform(struct device *dev, unsigned int rate);
unsigned int mt6877_rate_transform(struct device *dev, unsigned int rate,
				   int aud_blk);
int mt6877_enable_dc_compensation(bool enable);
int mt6877_set_lch_dc_compensation(int value);
int mt6877_set_rch_dc_compensation(int value);
int mt6877_adda_dl_gain_control(bool mute);
int mt6877_dai_set_priv(struct mtk_base_afe *afe, int id,
			int priv_size, const void *priv_data);

#endif
