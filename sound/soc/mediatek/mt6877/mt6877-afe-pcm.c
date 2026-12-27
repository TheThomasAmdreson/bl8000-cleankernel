// SPDX-License-Identifier: GPL-2.0
/*
 *  MediaTek MT6877 AFE platform for BL8000
 *
 *  Copyright (c) 2020 MediaTek Inc.
 *  Author: Eason Yen <eason.yen@mediatek.com>
 */

#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/pm_runtime.h>
#include <sound/soc.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/platform_device.h>
#include <linux/uaccess.h>
#include <sound/core.h>
#include <sound/memalloc.h>

#include "mt6877-afe-common.h"
#include "mt6877-afe-clk.h"
#include "mt6877-interconnection.h"

#define SRAM_BLOCK 0x1000U
#define SRAM_NORMAL 0x12000U
#define SRAM_TOTAL 0x18000U
#define AFE_AP_IRQS GENMASK(20, 0)

static const struct snd_pcm_hardware mt6877_afe_hardware = {
	.info = (SNDRV_PCM_INFO_MMAP |
		 SNDRV_PCM_INFO_INTERLEAVED |
		 SNDRV_PCM_INFO_MMAP_VALID),
	.formats = (SNDRV_PCM_FMTBIT_S16_LE |
		    SNDRV_PCM_FMTBIT_S24_LE |
		    SNDRV_PCM_FMTBIT_S32_LE),
	.period_bytes_min = 96,
	.period_bytes_max = 4 * 48 * 1024,
	.periods_min = 2,
	.periods_max = 256,
	.buffer_bytes_max = 4 * 48 * 1024,
	.fifo_size = 0,
};

/*
 * BL8000 vendor.Image +0x1ad1f88, +0x1ad2bac, +0x1ad2b58.
 * Stable hardware indices, independent of ALSA PCM enumeration.
 */
static const struct mtk_base_memif_data memif_data[MT6877_MEMIF_NUM] = {
	[MT6877_MEMIF_DL1] = {
		.name = "DL1",
		.id = MT6877_MEMIF_DL1,
		.reg_ofs_base = AFE_DL1_BASE,
		.reg_ofs_cur = AFE_DL1_CUR,
		.reg_ofs_end = AFE_DL1_END,
		.reg_ofs_base_msb = AFE_DL1_BASE_MSB,
		.reg_ofs_cur_msb = AFE_DL1_CUR_MSB,
		.reg_ofs_end_msb = AFE_DL1_END_MSB,
		.fs_reg = AFE_DL1_CON0,
		.fs_shift = DL1_MODE_SFT,
		.fs_maskbit = DL1_MODE_MASK,
		.mono_reg = AFE_DL1_CON0,
		.mono_shift = DL1_MONO_SFT,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = DL1_ON_SFT,
		.hd_reg = AFE_DL1_CON0,
		.hd_shift = DL1_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
		.pbuf_reg = AFE_DL1_CON0,
		.pbuf_mask_shift = DL1_PBUF_SIZE_MASK_SFT,
		.pbuf_shift = DL1_PBUF_SIZE_SFT,
		.minlen_reg = AFE_DL1_CON0,
		.minlen_mask_shift = DL1_MINLEN_MASK_SFT,
		.minlen_shift = DL1_MINLEN_SFT,
	},
	[MT6877_MEMIF_DL12] = {
		.name = "DL12",
		.id = MT6877_MEMIF_DL12,
		.reg_ofs_base = AFE_DL12_BASE,
		.reg_ofs_cur = AFE_DL12_CUR,
		.reg_ofs_end = AFE_DL12_END,
		.reg_ofs_base_msb = AFE_DL12_BASE_MSB,
		.reg_ofs_cur_msb = AFE_DL12_CUR_MSB,
		.reg_ofs_end_msb = AFE_DL12_END_MSB,
		.fs_reg = AFE_DL12_CON0,
		.fs_shift = DL12_MODE_SFT,
		.fs_maskbit = DL12_MODE_MASK,
		.mono_reg = AFE_DL12_CON0,
		.mono_shift = DL12_MONO_SFT,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = DL12_ON_SFT,
		.hd_reg = AFE_DL12_CON0,
		.hd_shift = DL12_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
		.pbuf_reg = AFE_DL12_CON0,
		.pbuf_mask_shift = DL12_PBUF_SIZE_MASK_SFT,
		.pbuf_shift = DL12_PBUF_SIZE_SFT,
		.minlen_reg = AFE_DL12_CON0,
		.minlen_mask_shift = DL12_MINLEN_MASK_SFT,
		.minlen_shift = DL12_MINLEN_SFT,
	},
	[MT6877_MEMIF_DL2] = {
		.name = "DL2",
		.id = MT6877_MEMIF_DL2,
		.reg_ofs_base = AFE_DL2_BASE,
		.reg_ofs_cur = AFE_DL2_CUR,
		.reg_ofs_end = AFE_DL2_END,
		.reg_ofs_base_msb = AFE_DL2_BASE_MSB,
		.reg_ofs_cur_msb = AFE_DL2_CUR_MSB,
		.reg_ofs_end_msb = AFE_DL2_END_MSB,
		.fs_reg = AFE_DL2_CON0,
		.fs_shift = DL2_MODE_SFT,
		.fs_maskbit = DL2_MODE_MASK,
		.mono_reg = AFE_DL2_CON0,
		.mono_shift = DL2_MONO_SFT,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = DL2_ON_SFT,
		.hd_reg = AFE_DL2_CON0,
		.hd_shift = DL2_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
		.pbuf_reg = AFE_DL2_CON0,
		.pbuf_mask_shift = DL2_PBUF_SIZE_MASK_SFT,
		.pbuf_shift = DL2_PBUF_SIZE_SFT,
		.minlen_reg = AFE_DL2_CON0,
		.minlen_mask_shift = DL2_MINLEN_MASK_SFT,
		.minlen_shift = DL2_MINLEN_SFT,
	},
	[MT6877_MEMIF_DL3] = {
		.name = "DL3",
		.id = MT6877_MEMIF_DL3,
		.reg_ofs_base = AFE_DL3_BASE,
		.reg_ofs_cur = AFE_DL3_CUR,
		.reg_ofs_end = AFE_DL3_END,
		.reg_ofs_base_msb = AFE_DL3_BASE_MSB,
		.reg_ofs_cur_msb = AFE_DL3_CUR_MSB,
		.reg_ofs_end_msb = AFE_DL3_END_MSB,
		.fs_reg = AFE_DL3_CON0,
		.fs_shift = DL3_MODE_SFT,
		.fs_maskbit = DL3_MODE_MASK,
		.mono_reg = AFE_DL3_CON0,
		.mono_shift = DL3_MONO_SFT,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = DL3_ON_SFT,
		.hd_reg = AFE_DL3_CON0,
		.hd_shift = DL3_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
		.pbuf_reg = AFE_DL3_CON0,
		.pbuf_mask_shift = DL3_PBUF_SIZE_MASK_SFT,
		.pbuf_shift = DL3_PBUF_SIZE_SFT,
		.minlen_reg = AFE_DL3_CON0,
		.minlen_mask_shift = DL3_MINLEN_MASK_SFT,
		.minlen_shift = DL3_MINLEN_SFT,
	},
	[MT6877_MEMIF_DL4] = {
		.name = "DL4",
		.id = MT6877_MEMIF_DL4,
		.reg_ofs_base = AFE_DL4_BASE,
		.reg_ofs_cur = AFE_DL4_CUR,
		.reg_ofs_end = AFE_DL4_END,
		.reg_ofs_base_msb = AFE_DL4_BASE_MSB,
		.reg_ofs_cur_msb = AFE_DL4_CUR_MSB,
		.reg_ofs_end_msb = AFE_DL4_END_MSB,
		.fs_reg = AFE_DL4_CON0,
		.fs_shift = DL4_MODE_SFT,
		.fs_maskbit = DL4_MODE_MASK,
		.mono_reg = AFE_DL4_CON0,
		.mono_shift = DL4_MONO_SFT,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = DL4_ON_SFT,
		.hd_reg = AFE_DL4_CON0,
		.hd_shift = DL4_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
		.pbuf_reg = AFE_DL4_CON0,
		.pbuf_mask_shift = DL4_PBUF_SIZE_MASK_SFT,
		.pbuf_shift = DL4_PBUF_SIZE_SFT,
		.minlen_reg = AFE_DL4_CON0,
		.minlen_mask_shift = DL4_MINLEN_MASK_SFT,
		.minlen_shift = DL4_MINLEN_SFT,
	},
	[MT6877_MEMIF_DL5] = {
		.name = "DL5",
		.id = MT6877_MEMIF_DL5,
		.reg_ofs_base = AFE_DL5_BASE,
		.reg_ofs_cur = AFE_DL5_CUR,
		.reg_ofs_end = AFE_DL5_END,
		.reg_ofs_base_msb = AFE_DL5_BASE_MSB,
		.reg_ofs_cur_msb = AFE_DL5_CUR_MSB,
		.reg_ofs_end_msb = AFE_DL5_END_MSB,
		.fs_reg = AFE_DL5_CON0,
		.fs_shift = DL5_MODE_SFT,
		.fs_maskbit = DL5_MODE_MASK,
		.mono_reg = AFE_DL5_CON0,
		.mono_shift = DL5_MONO_SFT,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = DL5_ON_SFT,
		.hd_reg = AFE_DL5_CON0,
		.hd_shift = DL5_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
		.pbuf_reg = AFE_DL5_CON0,
		.pbuf_mask_shift = DL5_PBUF_SIZE_MASK_SFT,
		.pbuf_shift = DL5_PBUF_SIZE_SFT,
		.minlen_reg = AFE_DL5_CON0,
		.minlen_mask_shift = DL5_MINLEN_MASK_SFT,
		.minlen_shift = DL5_MINLEN_SFT,
	},
	[MT6877_MEMIF_DL6] = {
		.name = "DL6",
		.id = MT6877_MEMIF_DL6,
		.reg_ofs_base = AFE_DL6_BASE,
		.reg_ofs_cur = AFE_DL6_CUR,
		.reg_ofs_end = AFE_DL6_END,
		.reg_ofs_base_msb = AFE_DL6_BASE_MSB,
		.reg_ofs_cur_msb = AFE_DL6_CUR_MSB,
		.reg_ofs_end_msb = AFE_DL6_END_MSB,
		.fs_reg = AFE_DL6_CON0,
		.fs_shift = DL6_MODE_SFT,
		.fs_maskbit = DL6_MODE_MASK,
		.mono_reg = AFE_DL6_CON0,
		.mono_shift = DL6_MONO_SFT,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = DL6_ON_SFT,
		.hd_reg = AFE_DL6_CON0,
		.hd_shift = DL6_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
		.pbuf_reg = AFE_DL6_CON0,
		.pbuf_mask_shift = DL6_PBUF_SIZE_MASK_SFT,
		.pbuf_shift = DL6_PBUF_SIZE_SFT,
		.minlen_reg = AFE_DL6_CON0,
		.minlen_mask_shift = DL6_MINLEN_MASK_SFT,
		.minlen_shift = DL6_MINLEN_SFT,
	},
	[MT6877_MEMIF_DL7] = {
		.name = "DL7",
		.id = MT6877_MEMIF_DL7,
		.reg_ofs_base = AFE_DL7_BASE,
		.reg_ofs_cur = AFE_DL7_CUR,
		.reg_ofs_end = AFE_DL7_END,
		.reg_ofs_base_msb = AFE_DL7_BASE_MSB,
		.reg_ofs_cur_msb = AFE_DL7_CUR_MSB,
		.reg_ofs_end_msb = AFE_DL7_END_MSB,
		.fs_reg = AFE_DL7_CON0,
		.fs_shift = DL7_MODE_SFT,
		.fs_maskbit = DL7_MODE_MASK,
		.mono_reg = AFE_DL7_CON0,
		.mono_shift = DL7_MONO_SFT,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = DL7_ON_SFT,
		.hd_reg = AFE_DL7_CON0,
		.hd_shift = DL7_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
		.pbuf_reg = AFE_DL7_CON0,
		.pbuf_mask_shift = DL7_PBUF_SIZE_MASK_SFT,
		.pbuf_shift = DL7_PBUF_SIZE_SFT,
		.minlen_reg = AFE_DL7_CON0,
		.minlen_mask_shift = DL7_MINLEN_MASK_SFT,
		.minlen_shift = DL7_MINLEN_SFT,
	},
	[MT6877_MEMIF_DL8] = {
		.name = "DL8",
		.id = MT6877_MEMIF_DL8,
		.reg_ofs_base = AFE_DL8_BASE,
		.reg_ofs_cur = AFE_DL8_CUR,
		.reg_ofs_end = AFE_DL8_END,
		.reg_ofs_base_msb = AFE_DL8_BASE_MSB,
		.reg_ofs_cur_msb = AFE_DL8_CUR_MSB,
		.reg_ofs_end_msb = AFE_DL8_END_MSB,
		.fs_reg = AFE_DL8_CON0,
		.fs_shift = DL8_MODE_SFT,
		.fs_maskbit = DL8_MODE_MASK,
		.mono_reg = AFE_DL8_CON0,
		.mono_shift = DL8_MONO_SFT,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = DL8_ON_SFT,
		.hd_reg = AFE_DL8_CON0,
		.hd_shift = DL8_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
		.pbuf_reg = AFE_DL8_CON0,
		.pbuf_mask_shift = DL8_PBUF_SIZE_MASK_SFT,
		.pbuf_shift = DL8_PBUF_SIZE_SFT,
		.minlen_reg = AFE_DL8_CON0,
		.minlen_mask_shift = DL8_MINLEN_MASK_SFT,
		.minlen_shift = DL8_MINLEN_SFT,
	},
	[MT6877_MEMIF_DL9] = {
		.name = "DL9",
		.id = MT6877_MEMIF_DL9,
		.reg_ofs_base = AFE_DL9_BASE,
		.reg_ofs_cur = AFE_DL9_CUR,
		.reg_ofs_end = AFE_DL9_END,
		.reg_ofs_base_msb = AFE_DL9_BASE_MSB,
		.reg_ofs_cur_msb = AFE_DL9_CUR_MSB,
		.reg_ofs_end_msb = AFE_DL9_END_MSB,
		.fs_reg = AFE_DL9_CON0,
		.fs_shift = DL9_MODE_SFT,
		.fs_maskbit = DL9_MODE_MASK,
		.mono_reg = AFE_DL9_CON0,
		.mono_shift = DL9_MONO_SFT,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = DL9_ON_SFT,
		.hd_reg = AFE_DL9_CON0,
		.hd_shift = DL9_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
		.pbuf_reg = AFE_DL9_CON0,
		.pbuf_mask_shift = DL9_PBUF_SIZE_MASK_SFT,
		.pbuf_shift = DL9_PBUF_SIZE_SFT,
		.minlen_reg = AFE_DL9_CON0,
		.minlen_mask_shift = DL9_MINLEN_MASK_SFT,
		.minlen_shift = DL9_MINLEN_SFT,
	},
	[MT6877_MEMIF_DAI] = {
		.name = "DAI",
		.id = MT6877_MEMIF_DAI,
		.reg_ofs_base = AFE_DAI_BASE,
		.reg_ofs_cur = AFE_DAI_CUR,
		.reg_ofs_end = AFE_DAI_END,
		.reg_ofs_base_msb = AFE_DAI_BASE_MSB,
		.reg_ofs_cur_msb = AFE_DAI_CUR_MSB,
		.reg_ofs_end_msb = AFE_DAI_END_MSB,
		.fs_reg = AFE_DAI_CON0,
		.fs_shift = DAI_MODE_SFT,
		.fs_maskbit = DAI_MODE_MASK,
		.mono_reg = AFE_DAI_CON0,
		.mono_shift = DAI_DUPLICATE_WR_SFT,
		.mono_invert = 1,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = DAI_ON_SFT,
		.hd_reg = AFE_DAI_CON0,
		.hd_shift = DAI_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
	},
	[MT6877_MEMIF_MOD_DAI] = {
		.name = "MOD_DAI",
		.id = MT6877_MEMIF_MOD_DAI,
		.reg_ofs_base = AFE_MOD_DAI_BASE,
		.reg_ofs_cur = AFE_MOD_DAI_CUR,
		.reg_ofs_end = AFE_MOD_DAI_END,
		.reg_ofs_base_msb = AFE_MOD_DAI_BASE_MSB,
		.reg_ofs_cur_msb = AFE_MOD_DAI_CUR_MSB,
		.reg_ofs_end_msb = AFE_MOD_DAI_END_MSB,
		.fs_reg = AFE_MOD_DAI_CON0,
		.fs_shift = MOD_DAI_MODE_SFT,
		.fs_maskbit = MOD_DAI_MODE_MASK,
		.mono_reg = AFE_MOD_DAI_CON0,
		.mono_shift = MOD_DAI_DUPLICATE_WR_SFT,
		.mono_invert = 1,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = MOD_DAI_ON_SFT,
		.hd_reg = AFE_MOD_DAI_CON0,
		.hd_shift = MOD_DAI_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
	},
	[MT6877_MEMIF_DAI2] = {
		.name = "DAI2",
		.id = MT6877_MEMIF_DAI2,
		.reg_ofs_base = AFE_DAI2_BASE,
		.reg_ofs_cur = AFE_DAI2_CUR,
		.reg_ofs_end = AFE_DAI2_END,
		.reg_ofs_base_msb = AFE_DAI2_BASE_MSB,
		.reg_ofs_cur_msb = AFE_DAI2_CUR_MSB,
		.reg_ofs_end_msb = AFE_DAI2_END_MSB,
		.fs_reg = AFE_DAI2_CON0,
		.fs_shift = DAI2_MODE_SFT,
		.fs_maskbit = DAI2_MODE_MASK,
		.mono_reg = AFE_DAI2_CON0,
		.mono_shift = DAI2_DUPLICATE_WR_SFT,
		.mono_invert = 1,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = DAI2_ON_SFT,
		.hd_reg = AFE_DAI2_CON0,
		.hd_shift = DAI2_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
	},
	[MT6877_MEMIF_VUL12] = {
		.name = "VUL12",
		.id = MT6877_MEMIF_VUL12,
		.reg_ofs_base = AFE_VUL12_BASE,
		.reg_ofs_cur = AFE_VUL12_CUR,
		.reg_ofs_end = AFE_VUL12_END,
		.reg_ofs_base_msb = AFE_VUL12_BASE_MSB,
		.reg_ofs_cur_msb = AFE_VUL12_CUR_MSB,
		.reg_ofs_end_msb = AFE_VUL12_END_MSB,
		.fs_reg = AFE_VUL12_CON0,
		.fs_shift = VUL12_MODE_SFT,
		.fs_maskbit = VUL12_MODE_MASK,
		.mono_reg = AFE_VUL12_CON0,
		.mono_shift = VUL12_MONO_SFT,
		.quad_ch_reg = AFE_VUL12_CON0,
		.quad_ch_mask_shift = VUL12_4CH_EN_MASK_SFT,
		.quad_ch_shift = VUL12_4CH_EN_SFT,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = VUL12_ON_SFT,
		.hd_reg = AFE_VUL12_CON0,
		.hd_shift = VUL12_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
	},
	[MT6877_MEMIF_VUL2] = {
		.name = "VUL2",
		.id = MT6877_MEMIF_VUL2,
		.reg_ofs_base = AFE_VUL2_BASE,
		.reg_ofs_cur = AFE_VUL2_CUR,
		.reg_ofs_end = AFE_VUL2_END,
		.reg_ofs_base_msb = AFE_VUL2_BASE_MSB,
		.reg_ofs_cur_msb = AFE_VUL2_CUR_MSB,
		.reg_ofs_end_msb = AFE_VUL2_END_MSB,
		.fs_reg = AFE_VUL2_CON0,
		.fs_shift = VUL2_MODE_SFT,
		.fs_maskbit = VUL2_MODE_MASK,
		.mono_reg = AFE_VUL2_CON0,
		.mono_shift = VUL2_MONO_SFT,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = VUL2_ON_SFT,
		.hd_reg = AFE_VUL2_CON0,
		.hd_shift = VUL2_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
	},
	[MT6877_MEMIF_AWB] = {
		.name = "AWB",
		.id = MT6877_MEMIF_AWB,
		.reg_ofs_base = AFE_AWB_BASE,
		.reg_ofs_cur = AFE_AWB_CUR,
		.reg_ofs_end = AFE_AWB_END,
		.reg_ofs_base_msb = AFE_AWB_BASE_MSB,
		.reg_ofs_cur_msb = AFE_AWB_CUR_MSB,
		.reg_ofs_end_msb = AFE_AWB_END_MSB,
		.fs_reg = AFE_AWB_CON0,
		.fs_shift = AWB_MODE_SFT,
		.fs_maskbit = AWB_MODE_MASK,
		.mono_reg = AFE_AWB_CON0,
		.mono_shift = AWB_MONO_SFT,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = AWB_ON_SFT,
		.hd_reg = AFE_AWB_CON0,
		.hd_shift = AWB_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
	},
	[MT6877_MEMIF_AWB2] = {
		.name = "AWB2",
		.id = MT6877_MEMIF_AWB2,
		.reg_ofs_base = AFE_AWB2_BASE,
		.reg_ofs_cur = AFE_AWB2_CUR,
		.reg_ofs_end = AFE_AWB2_END,
		.reg_ofs_base_msb = AFE_AWB2_BASE_MSB,
		.reg_ofs_cur_msb = AFE_AWB2_CUR_MSB,
		.reg_ofs_end_msb = AFE_AWB2_END_MSB,
		.fs_reg = AFE_AWB2_CON0,
		.fs_shift = AWB2_MODE_SFT,
		.fs_maskbit = AWB2_MODE_MASK,
		.mono_reg = AFE_AWB2_CON0,
		.mono_shift = AWB2_MONO_SFT,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = AWB2_ON_SFT,
		.hd_reg = AFE_AWB2_CON0,
		.hd_shift = AWB2_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
	},
	[MT6877_MEMIF_VUL3] = {
		.name = "VUL3",
		.id = MT6877_MEMIF_VUL3,
		.reg_ofs_base = AFE_VUL3_BASE,
		.reg_ofs_cur = AFE_VUL3_CUR,
		.reg_ofs_end = AFE_VUL3_END,
		.reg_ofs_base_msb = AFE_VUL3_BASE_MSB,
		.reg_ofs_cur_msb = AFE_VUL3_CUR_MSB,
		.reg_ofs_end_msb = AFE_VUL3_END_MSB,
		.fs_reg = AFE_VUL3_CON0,
		.fs_shift = VUL3_MODE_SFT,
		.fs_maskbit = VUL3_MODE_MASK,
		.mono_reg = AFE_VUL3_CON0,
		.mono_shift = VUL3_MONO_SFT,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = VUL3_ON_SFT,
		.hd_reg = AFE_VUL3_CON0,
		.hd_shift = VUL3_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
	},
	[MT6877_MEMIF_VUL4] = {
		.name = "VUL4",
		.id = MT6877_MEMIF_VUL4,
		.reg_ofs_base = AFE_VUL4_BASE,
		.reg_ofs_cur = AFE_VUL4_CUR,
		.reg_ofs_end = AFE_VUL4_END,
		.reg_ofs_base_msb = AFE_VUL4_BASE_MSB,
		.reg_ofs_cur_msb = AFE_VUL4_CUR_MSB,
		.reg_ofs_end_msb = AFE_VUL4_END_MSB,
		.fs_reg = AFE_VUL4_CON0,
		.fs_shift = VUL4_MODE_SFT,
		.fs_maskbit = VUL4_MODE_MASK,
		.mono_reg = AFE_VUL4_CON0,
		.mono_shift = VUL4_MONO_SFT,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = VUL4_ON_SFT,
		.hd_reg = AFE_VUL4_CON0,
		.hd_shift = VUL4_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
	},
	[MT6877_MEMIF_VUL5] = {
		.name = "VUL5",
		.id = MT6877_MEMIF_VUL5,
		.reg_ofs_base = AFE_VUL5_BASE,
		.reg_ofs_cur = AFE_VUL5_CUR,
		.reg_ofs_end = AFE_VUL5_END,
		.reg_ofs_base_msb = AFE_VUL5_BASE_MSB,
		.reg_ofs_cur_msb = AFE_VUL5_CUR_MSB,
		.reg_ofs_end_msb = AFE_VUL5_END_MSB,
		.fs_reg = AFE_VUL5_CON0,
		.fs_shift = VUL5_MODE_SFT,
		.fs_maskbit = VUL5_MODE_MASK,
		.mono_reg = AFE_VUL5_CON0,
		.mono_shift = VUL5_MONO_SFT,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = VUL5_ON_SFT,
		.hd_reg = AFE_VUL5_CON0,
		.hd_shift = VUL5_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
	},
	[MT6877_MEMIF_VUL6] = {
		.name = "VUL6",
		.id = MT6877_MEMIF_VUL6,
		.reg_ofs_base = AFE_VUL6_BASE,
		.reg_ofs_cur = AFE_VUL6_CUR,
		.reg_ofs_end = AFE_VUL6_END,
		.reg_ofs_base_msb = AFE_VUL6_BASE_MSB,
		.reg_ofs_cur_msb = AFE_VUL6_CUR_MSB,
		.reg_ofs_end_msb = AFE_VUL6_END_MSB,
		.fs_reg = AFE_VUL6_CON0,
		.fs_shift = VUL6_MODE_SFT,
		.fs_maskbit = VUL6_MODE_MASK,
		.mono_reg = AFE_VUL6_CON0,
		.mono_shift = VUL6_MONO_SFT,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = VUL6_ON_SFT,
		.hd_reg = AFE_VUL6_CON0,
		.hd_shift = VUL6_HD_MODE_SFT,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.msb_reg = -1,
		.msb_shift = -1,
	},
};

static const struct mtk_base_irq_data irq_data[MT6877_IRQ_NUM] = {
	[MT6877_IRQ_0] = {
		.id = MT6877_IRQ_0,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT0,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON1,
		.irq_fs_shift = IRQ0_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ0_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ0_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ0_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ0_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ0_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_1] = {
		.id = MT6877_IRQ_1,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT1,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON1,
		.irq_fs_shift = IRQ1_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ1_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ1_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ1_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ1_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ1_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_2] = {
		.id = MT6877_IRQ_2,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT2,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON1,
		.irq_fs_shift = IRQ2_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ2_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ2_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ2_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ2_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ2_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_3] = {
		.id = MT6877_IRQ_3,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT3,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON1,
		.irq_fs_shift = IRQ3_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ3_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ3_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ3_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ3_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ3_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_4] = {
		.id = MT6877_IRQ_4,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT4,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON1,
		.irq_fs_shift = IRQ4_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ4_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ4_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ4_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ4_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ4_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_5] = {
		.id = MT6877_IRQ_5,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT5,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON1,
		.irq_fs_shift = IRQ5_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ5_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ5_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ5_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ5_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ5_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_6] = {
		.id = MT6877_IRQ_6,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT6,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON1,
		.irq_fs_shift = IRQ6_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ6_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ6_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ6_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ6_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ6_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_7] = {
		.id = MT6877_IRQ_7,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT7,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON1,
		.irq_fs_shift = IRQ7_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ7_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ7_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ7_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ7_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ7_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_8] = {
		.id = MT6877_IRQ_8,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT8,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON2,
		.irq_fs_shift = IRQ8_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ8_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ8_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ8_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ8_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ8_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_9] = {
		.id = MT6877_IRQ_9,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT9,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON2,
		.irq_fs_shift = IRQ9_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ9_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ9_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ9_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ9_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ9_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_10] = {
		.id = MT6877_IRQ_10,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT10,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON2,
		.irq_fs_shift = IRQ10_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ10_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ10_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ10_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ10_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ10_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_11] = {
		.id = MT6877_IRQ_11,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT11,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON2,
		.irq_fs_shift = IRQ11_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ11_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ11_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ11_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ11_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ11_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_12] = {
		.id = MT6877_IRQ_12,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT12,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON2,
		.irq_fs_shift = IRQ12_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ12_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ12_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ12_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ12_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ12_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_13] = {
		.id = MT6877_IRQ_13,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT13,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON2,
		.irq_fs_shift = IRQ13_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ13_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ13_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ13_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ13_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ13_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_14] = {
		.id = MT6877_IRQ_14,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT14,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON2,
		.irq_fs_shift = IRQ14_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ14_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ14_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ14_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ14_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ14_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_15] = {
		.id = MT6877_IRQ_15,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT15,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON2,
		.irq_fs_shift = IRQ15_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ15_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ15_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ15_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ15_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ15_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_16] = {
		.id = MT6877_IRQ_16,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT16,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON3,
		.irq_fs_shift = IRQ16_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ16_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ16_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ16_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ16_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ16_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_17] = {
		.id = MT6877_IRQ_17,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT17,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON3,
		.irq_fs_shift = IRQ17_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ17_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ17_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ17_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ17_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ17_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_18] = {
		.id = MT6877_IRQ_18,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT18,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON3,
		.irq_fs_shift = IRQ18_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ18_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ18_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ18_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ18_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ18_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_19] = {
		.id = MT6877_IRQ_19,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT19,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON3,
		.irq_fs_shift = IRQ19_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ19_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ19_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ19_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ19_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ19_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_20] = {
		.id = MT6877_IRQ_20,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT20,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON3,
		.irq_fs_shift = IRQ20_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ20_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ20_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ20_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ20_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ20_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_21] = {
		.id = MT6877_IRQ_21,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT21,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON3,
		.irq_fs_shift = IRQ21_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ21_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ21_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ21_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ21_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ21_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_22] = {
		.id = MT6877_IRQ_22,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT22,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON3,
		.irq_fs_shift = IRQ22_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ22_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ22_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ22_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ22_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ22_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_23] = {
		.id = MT6877_IRQ_23,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT23,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON3,
		.irq_fs_shift = IRQ23_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ23_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ23_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ23_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ23_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ23_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_24] = {
		.id = MT6877_IRQ_24,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT24,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON4,
		.irq_fs_shift = IRQ24_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ24_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ24_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ24_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ24_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ24_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_25] = {
		.id = MT6877_IRQ_25,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT25,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON4,
		.irq_fs_shift = IRQ25_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ25_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ25_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ25_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ25_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ25_MCU_SCP_EN_SFT,
	},
	[MT6877_IRQ_26] = {
		.id = MT6877_IRQ_26,
		.irq_cnt_reg = AFE_IRQ_MCU_CNT26,
		.irq_cnt_shift = AFE_IRQ_CNT_SHIFT,
		.irq_cnt_maskbit = AFE_IRQ_CNT_MASK,
		.irq_fs_reg = AFE_IRQ_MCU_CON4,
		.irq_fs_shift = IRQ26_MCU_MODE_SFT,
		.irq_fs_maskbit = IRQ26_MCU_MODE_MASK,
		.irq_en_reg = AFE_IRQ_MCU_CON0,
		.irq_en_shift = IRQ26_MCU_ON_SFT,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = IRQ26_MCU_CLR_SFT,
		.irq_ap_en_reg = AFE_IRQ_MCU_EN,
		.irq_ap_en_shift = IRQ26_MCU_EN_SFT,
		.irq_scp_en_reg = AFE_IRQ_MCU_SCP_EN,
		.irq_scp_en_shift = IRQ26_MCU_SCP_EN_SFT,
	},
};

static const int memif_irq_usage[MT6877_MEMIF_NUM] = {
	[MT6877_MEMIF_DL1] = MT6877_IRQ_0,
	[MT6877_MEMIF_DL2] = MT6877_IRQ_1,
	[MT6877_MEMIF_DL3] = MT6877_IRQ_2,
	[MT6877_MEMIF_DL4] = MT6877_IRQ_3,
	[MT6877_MEMIF_DL5] = MT6877_IRQ_4,
	[MT6877_MEMIF_DL6] = MT6877_IRQ_5,
	[MT6877_MEMIF_DL7] = MT6877_IRQ_6,
	[MT6877_MEMIF_DL8] = MT6877_IRQ_7,
	[MT6877_MEMIF_DL9] = MT6877_IRQ_8,
	[MT6877_MEMIF_DL12] = MT6877_IRQ_9,
	[MT6877_MEMIF_DAI] = MT6877_IRQ_10,
	[MT6877_MEMIF_MOD_DAI] = MT6877_IRQ_11,
	[MT6877_MEMIF_DAI2] = MT6877_IRQ_12,
	[MT6877_MEMIF_VUL12] = MT6877_IRQ_13,
	[MT6877_MEMIF_VUL2] = MT6877_IRQ_14,
	[MT6877_MEMIF_AWB] = MT6877_IRQ_15,
	[MT6877_MEMIF_AWB2] = MT6877_IRQ_16,
	[MT6877_MEMIF_VUL3] = MT6877_IRQ_17,
	[MT6877_MEMIF_VUL4] = MT6877_IRQ_18,
	[MT6877_MEMIF_VUL5] = MT6877_IRQ_19,
	[MT6877_MEMIF_VUL6] = MT6877_IRQ_20,
};


static bool mt6877_is_volatile_reg(struct device *dev, unsigned int reg)
{
	/* these auto-gen reg has read-only bit, so put it as volatile */
	/* volatile reg cannot be cached, so cannot be set when power off */
	switch (reg) {
	case AUDIO_TOP_CON0:	/* reg bit controlled by CCF */
	case AUDIO_TOP_CON1:	/* reg bit controlled by CCF */
	case AUDIO_TOP_CON2:
	case AUDIO_TOP_CON3:
	case AFE_DL1_CUR_MSB:
	case AFE_DL1_CUR:
	case AFE_DL1_END:
	case AFE_DL2_CUR_MSB:
	case AFE_DL2_CUR:
	case AFE_DL2_END:
	case AFE_DL3_CUR_MSB:
	case AFE_DL3_CUR:
	case AFE_DL3_END:
	case AFE_DL4_CUR_MSB:
	case AFE_DL4_CUR:
	case AFE_DL4_END:
	case AFE_DL12_CUR_MSB:
	case AFE_DL12_CUR:
	case AFE_DL12_END:
	case AFE_ADDA_SRC_DEBUG_MON0:
	case AFE_ADDA_SRC_DEBUG_MON1:
	case AFE_ADDA_UL_SRC_MON0:
	case AFE_ADDA_UL_SRC_MON1:
	case AFE_SRAM_BOUND:
	case AFE_VUL_CUR_MSB:
	case AFE_VUL_CUR:
	case AFE_VUL_END:
	case AFE_ADDA_3RD_DAC_DL_SDM_FIFO_MON:
	case AFE_ADDA_3RD_DAC_DL_SRC_LCH_MON:
	case AFE_ADDA_3RD_DAC_DL_SRC_RCH_MON:
	case AFE_ADDA_3RD_DAC_DL_SDM_OUT_MON:
	case AFE_SIDETONE_MON:
	case AFE_SIDETONE_CON0:
	case AFE_SIDETONE_COEFF:
	case AFE_VUL2_CUR_MSB:
	case AFE_VUL2_CUR:
	case AFE_VUL2_END:
	case AFE_VUL3_CUR_MSB:
	case AFE_VUL3_CUR:
	case AFE_VUL3_END:
	case AFE_I2S_MON:
	case AFE_DAC_MON:
	case AFE_IRQ0_MCU_CNT_MON:
	case AFE_IRQ6_MCU_CNT_MON:
	case AFE_VUL4_CUR_MSB:
	case AFE_VUL4_CUR:
	case AFE_VUL4_END:
	case AFE_VUL12_CUR_MSB:
	case AFE_VUL12_CUR:
	case AFE_VUL12_END:
	case AFE_IRQ3_MCU_CNT_MON:
	case AFE_IRQ4_MCU_CNT_MON:
	case AFE_IRQ_MCU_STATUS:
	case AFE_IRQ_MCU_CLR:
	case AFE_IRQ_MCU_MON2:
	case AFE_IRQ1_MCU_CNT_MON:
	case AFE_IRQ2_MCU_CNT_MON:
	case AFE_IRQ5_MCU_CNT_MON:
	case AFE_IRQ7_MCU_CNT_MON:
	case AFE_IRQ_MCU_MISS_CLR:
	case AFE_GAIN1_CUR:
	case AFE_GAIN2_CUR:
	case AFE_SRAM_DELSEL_CON1:
	case PCM_INTF_CON2:
	case AUDIO_TOP_DBG_MON0:
	case AUDIO_TOP_DBG_MON1:
	case AFE_IRQ8_MCU_CNT_MON:
	case AFE_IRQ11_MCU_CNT_MON:
	case AFE_IRQ12_MCU_CNT_MON:
	case AFE_IRQ9_MCU_CNT_MON:
	case AFE_IRQ10_MCU_CNT_MON:
	case AFE_IRQ13_MCU_CNT_MON:
	case AFE_IRQ14_MCU_CNT_MON:
	case AFE_IRQ15_MCU_CNT_MON:
	case AFE_IRQ16_MCU_CNT_MON:
	case AFE_IRQ17_MCU_CNT_MON:
	case AFE_IRQ18_MCU_CNT_MON:
	case AFE_IRQ19_MCU_CNT_MON:
	case AFE_IRQ20_MCU_CNT_MON:
	case AFE_IRQ21_MCU_CNT_MON:
	case AFE_IRQ22_MCU_CNT_MON:
	case AFE_IRQ23_MCU_CNT_MON:
	case AFE_IRQ24_MCU_CNT_MON:
	case AFE_IRQ25_MCU_CNT_MON:
	case AFE_IRQ26_MCU_CNT_MON:
	case AFE_IRQ31_MCU_CNT_MON:
	case AFE_CBIP_MON0:
	case AFE_CBIP_SLV_MUX_MON0:
	case AFE_CBIP_SLV_DECODER_MON0:
	case AFE_ADDA6_MTKAIF_MON0:
	case AFE_ADDA6_MTKAIF_MON1:
	case AFE_AWB_CUR_MSB:
	case AFE_AWB_CUR:
	case AFE_AWB_END:
	case AFE_AWB2_CUR_MSB:
	case AFE_AWB2_CUR:
	case AFE_AWB2_END:
	case AFE_DAI_CUR_MSB:
	case AFE_DAI_CUR:
	case AFE_DAI_END:
	case AFE_DAI2_CUR_MSB:
	case AFE_DAI2_CUR:
	case AFE_DAI2_END:
	case AFE_ADDA6_SRC_DEBUG_MON0:
	case AFE_ADD6A_UL_SRC_MON0:
	case AFE_ADDA6_UL_SRC_MON1:
	case AFE_MOD_DAI_CUR_MSB:
	case AFE_MOD_DAI_CUR:
	case AFE_MOD_DAI_END:
	case AFE_AWB_RCH_MON:
	case AFE_AWB_LCH_MON:
	case AFE_VUL_RCH_MON:
	case AFE_VUL_LCH_MON:
	case AFE_VUL12_RCH_MON:
	case AFE_VUL12_LCH_MON:
	case AFE_VUL2_RCH_MON:
	case AFE_VUL2_LCH_MON:
	case AFE_DAI_DATA_MON:
	case AFE_MOD_DAI_DATA_MON:
	case AFE_DAI2_DATA_MON:
	case AFE_AWB2_RCH_MON:
	case AFE_AWB2_LCH_MON:
	case AFE_VUL3_RCH_MON:
	case AFE_VUL3_LCH_MON:
	case AFE_VUL4_RCH_MON:
	case AFE_VUL4_LCH_MON:
	case AFE_VUL5_RCH_MON:
	case AFE_VUL5_LCH_MON:
	case AFE_VUL6_RCH_MON:
	case AFE_VUL6_LCH_MON:
	case AFE_DL1_RCH_MON:
	case AFE_DL1_LCH_MON:
	case AFE_DL2_RCH_MON:
	case AFE_DL2_LCH_MON:
	case AFE_DL12_RCH1_MON:
	case AFE_DL12_LCH1_MON:
	case AFE_DL12_RCH2_MON:
	case AFE_DL12_LCH2_MON:
	case AFE_DL3_RCH_MON:
	case AFE_DL3_LCH_MON:
	case AFE_DL4_RCH_MON:
	case AFE_DL4_LCH_MON:
	case AFE_DL5_RCH_MON:
	case AFE_DL5_LCH_MON:
	case AFE_DL6_RCH_MON:
	case AFE_DL6_LCH_MON:
	case AFE_DL7_RCH_MON:
	case AFE_DL7_LCH_MON:
	case AFE_DL8_RCH_MON:
	case AFE_DL8_LCH_MON:
	case AFE_VUL5_CUR_MSB:
	case AFE_VUL5_CUR:
	case AFE_VUL5_END:
	case AFE_VUL6_CUR_MSB:
	case AFE_VUL6_CUR:
	case AFE_VUL6_END:
	case AFE_ADDA_DL_SDM_FIFO_MON:
	case AFE_ADDA_DL_SRC_LCH_MON:
	case AFE_ADDA_DL_SRC_RCH_MON:
	case AFE_ADDA_DL_SDM_OUT_MON:
	case AFE_CONNSYS_I2S_MON:
	case AFE_ASRC_2CH_CON0:
	case AFE_ASRC_2CH_CON2:
	case AFE_ASRC_2CH_CON3:
	case AFE_ASRC_2CH_CON4:
	case AFE_ASRC_2CH_CON5:
	case AFE_ASRC_2CH_CON7:
	case AFE_ASRC_2CH_CON8:
	case AFE_ASRC_2CH_CON12:
	case AFE_ASRC_2CH_CON13:
	case AFE_DL9_CUR_MSB:
	case AFE_DL9_CUR:
	case AFE_DL9_END:
	case AFE_ADDA_MTKAIF_MON0:
	case AFE_ADDA_MTKAIF_MON1:
	case AFE_AUD_PAD_TOP:
	case AFE_DL_NLE_R_MON0:
	case AFE_DL_NLE_R_MON1:
	case AFE_DL_NLE_R_MON2:
	case AFE_DL_NLE_L_MON0:
	case AFE_DL_NLE_L_MON1:
	case AFE_DL_NLE_L_MON2:
	case AFE_GENERAL1_ASRC_2CH_CON0:
	case AFE_GENERAL1_ASRC_2CH_CON2:
	case AFE_GENERAL1_ASRC_2CH_CON3:
	case AFE_GENERAL1_ASRC_2CH_CON4:
	case AFE_GENERAL1_ASRC_2CH_CON5:
	case AFE_GENERAL1_ASRC_2CH_CON7:
	case AFE_GENERAL1_ASRC_2CH_CON8:
	case AFE_GENERAL1_ASRC_2CH_CON12:
	case AFE_GENERAL1_ASRC_2CH_CON13:
	case AFE_GENERAL2_ASRC_2CH_CON0:
	case AFE_GENERAL2_ASRC_2CH_CON2:
	case AFE_GENERAL2_ASRC_2CH_CON3:
	case AFE_GENERAL2_ASRC_2CH_CON4:
	case AFE_GENERAL2_ASRC_2CH_CON5:
	case AFE_GENERAL2_ASRC_2CH_CON7:
	case AFE_GENERAL2_ASRC_2CH_CON8:
	case AFE_GENERAL2_ASRC_2CH_CON12:
	case AFE_GENERAL2_ASRC_2CH_CON13:
	case AFE_DL9_RCH_MON:
	case AFE_DL9_LCH_MON:
	case AFE_DL5_CUR_MSB:
	case AFE_DL5_CUR:
	case AFE_DL5_END:
	case AFE_DL6_CUR_MSB:
	case AFE_DL6_CUR:
	case AFE_DL6_END:
	case AFE_DL7_CUR_MSB:
	case AFE_DL7_CUR:
	case AFE_DL7_END:
	case AFE_DL8_CUR_MSB:
	case AFE_DL8_CUR:
	case AFE_DL8_END:
	case AFE_PROT_SIDEBAND_MON:
	case AFE_DOMAIN_SIDEBAND0_MON:
	case AFE_DOMAIN_SIDEBAND1_MON:
	case AFE_DOMAIN_SIDEBAND2_MON:
	case AFE_DOMAIN_SIDEBAND3_MON:
	case AFE_APLL1_TUNER_CFG:	/* [20:31] is monitor */
	case AFE_APLL2_TUNER_CFG:	/* [20:31] is monitor */
	/* these reg would change in scp/adsp */
	case AFE_DAC_CON0:
	case AFE_IRQ_MCU_CON0:
	case AFE_IRQ_MCU_EN:
	case AFE_IRQ_MCU_DSP_EN:
	case AFE_IRQ_MCU_SCP_EN:
		return true;
	default:
		return false;
	}
}

/* Only touched registers enter the cache. Never cache a live DMA pointer,
 * ACK or start bit. A later open always supplies fresh DMA addresses.
 */
static bool afe_volatile(struct device *dev, unsigned int reg)
{
	unsigned int i;

	if (mt6877_is_volatile_reg(dev, reg) || reg == PCM2_INTF_CON)
		return true;
	for (i = 0; i < MT6877_MEMIF_NUM; ++i) {
		const struct mtk_base_memif_data *m = &memif_data[i];

		if (reg == m->reg_ofs_base || reg == m->reg_ofs_end ||
		    reg == m->reg_ofs_base_msb || reg == m->reg_ofs_end_msb ||
		    reg == m->reg_ofs_cur || reg == m->reg_ofs_cur_msb)
			return true;
	}
	return false;
}

static const struct regmap_config mt6877_afe_regmap_config = {
	.reg_bits = 32,
	.reg_stride = 4,
	.val_bits = 32,
	.fast_io = true,
	.volatile_reg = afe_volatile,
	.max_register = AFE_MAX_REGISTER,
	.cache_type = REGCACHE_RBTREE,
};

int mt6877_open_stream(struct mtk_base_afe *afe)
{
	int ret = 0;

	/* soc_pcm_open acquired the component PM reference. In 4.19 it
	 * does not check pm_runtime_get_sync() for failure.
	 */
	mutex_lock(&afe->lock);
	if (afe->sleeping || !READ_ONCE(afe->powered))
		ret = -EBUSY;
	else
		afe->users++;
	mutex_unlock(&afe->lock);
	return ret;
}

void mt6877_close_stream(struct mtk_base_afe *afe)
{
	mutex_lock(&afe->lock);
	if (afe->users)
		afe->users--;
	mutex_unlock(&afe->lock);
}

static int init_sram(struct mtk_base_afe *afe)
{
	struct device_node *np;
	struct resource mem;
	u32 sizes[2], mode, block;
	int ret;

	np = of_find_compatible_node(NULL, NULL, "mediatek,audio_sram");
	if (!np)
		return -ENODEV;
	ret = of_address_to_resource(np, 0, &mem);
	if (!ret)
		ret = of_property_read_u32(np, "prefer_mode", &mode);
	if (!ret)
		ret = of_property_read_u32_array(np, "mode_size", sizes, 2);
	if (!ret)
		ret = of_property_read_u32(np, "block_size", &block);
	if (!of_device_is_available(np))
		ret = -ENODEV;
	of_node_put(np);
	if (ret)
		return ret;
	if (mem.start != 0x11212000 || resource_size(&mem) != SRAM_TOTAL ||
	    mode || block != SRAM_BLOCK || sizes[0] != SRAM_NORMAL ||
	    sizes[1] != SRAM_TOTAL)
		return -EINVAL;
	if (!devm_request_mem_region(afe->dev, mem.start, SRAM_TOTAL,
				     dev_name(afe->dev)))
		return -EBUSY;
	afe->sram = devm_ioremap_wc(afe->dev, mem.start, SRAM_TOTAL);
	if (!afe->sram)
		return -ENOMEM;
	afe->sram_base = mem.start;
	afe->sram_blocks = SRAM_NORMAL / SRAM_BLOCK;
	return 0;
}

/* Normal mode is shared by S16/S24/S32 on this board. Leave compact
 * mode unused. A write to the global mode must not repack another stream.
 */
static int set_sram_mode(struct mtk_base_afe *afe)
{
	unsigned int i;
	int ret;

	for (i = 0; i < MT6877_MEMIF_NUM; ++i) {
		ret = regmap_update_bits(afe->regmap, memif_data[i].hd_reg,
					 BIT(5), BIT(5));
		if (ret)
			return ret;
	}
	/* The extra VUL port is outside the MEMIF array (+0xef1e7c). */
	ret = regmap_update_bits(afe->regmap, AFE_VUL_CON0,
				 VUL_NORMAL_MODE_MASK_SFT, VUL_NORMAL_MODE_MASK_SFT);
	if (ret)
		return ret;
	return regmap_update_bits(afe->regmap, AFE_MEMIF_CON0,
				  CPU_COMPACT_MODE_MASK_SFT, 0);
}

static int alloc_ring(struct mtk_base_afe *afe, struct mt6877_stream *stream,
		      struct snd_pcm_substream *substream,
		      struct snd_pcm_hw_params *params)
{
	struct snd_dma_buffer *buf = &stream->buffer;
	size_t bytes = params_buffer_bytes(params);
	unsigned int blocks = DIV_ROUND_UP(bytes, SRAM_BLOCK);
	unsigned long start;
	int ret;

	if (!bytes || (bytes & 15) || bytes > mt6877_afe_hardware.buffer_bytes_max)
		return -EINVAL;
	if (stream->allocated)
		return -EBUSY;

	if (params_access(params) == SNDRV_PCM_ACCESS_RW_INTERLEAVED &&
	    blocks <= afe->sram_blocks) {
		start = bitmap_find_next_zero_area(&afe->sram_used,
						  afe->sram_blocks, 0, blocks, 0);
		if (start + blocks <= afe->sram_blocks) {
			bitmap_set(&afe->sram_used, start, blocks);
			stream->first = start;
			stream->blocks = blocks;
			buf->bytes = blocks * SRAM_BLOCK;
			buf->addr = afe->sram_base + start * SRAM_BLOCK;
			buf->area = (unsigned char __force *)
				    (afe->sram + start * SRAM_BLOCK);
			memset_io(afe->sram + start * SRAM_BLOCK, 0, buf->bytes);
			goto ready;
		}
	}

	/* The generic coherent allocator owns DRAM, including mmap pages. */
	ret = mt6877_afe_dram_request(afe->dev);
	if (ret)
		return ret;
	ret = snd_dma_alloc_pages(SNDRV_DMA_TYPE_DEV, afe->dev,
				  PAGE_ALIGN(bytes), buf);
	if (ret) {
		mt6877_afe_dram_release(afe->dev);
		return ret;
	}
	memset(buf->area, 0, buf->bytes);
ready:
	snd_pcm_set_runtime_buffer(substream, buf);
	substream->runtime->dma_bytes = bytes;
	stream->allocated = true;
	return 0;
}

static int release_ring(struct mtk_base_afe *afe, struct mt6877_stream *stream,
			struct snd_pcm_substream *substream)
{
	struct snd_dma_buffer *buf = &stream->buffer;
	int ret = 0;

	if (!stream->allocated)
		return 0;
	snd_pcm_set_runtime_buffer(substream, NULL);
	if (stream->blocks) {
		memset_io(afe->sram + stream->first * SRAM_BLOCK, 0, buf->bytes);
		bitmap_clear(&afe->sram_used, stream->first, stream->blocks);
		stream->first = 0;
		stream->blocks = 0;
	} else {
		memzero_explicit(buf->area, buf->bytes);
		snd_dma_free_pages(buf);
		ret = mt6877_afe_dram_release(afe->dev);
	}
	memset(buf, 0, sizeof(*buf));
	stream->allocated = false;
	return ret;
}

/* Base and end have independent high words, including a 4 GiB crossing. */
static int program_ring(struct mtk_base_afe *afe, unsigned int id,
			struct snd_pcm_substream *substream,
			struct snd_pcm_hw_params *params)
{
	const struct mtk_base_memif_data *m = &memif_data[id];
	struct regmap *map = afe->regmap;
	dma_addr_t start = substream->runtime->dma_addr;
	dma_addr_t end = start + params_buffer_bytes(params) - 1;
	unsigned int channels = params_channels(params);
	unsigned int fs = mt6877_rate_transform(afe->dev, params_rate(params), id);
	unsigned int mono, hd;
	int ret;

	if ((start & 15) || end < start || end > DMA_BIT_MASK(34) ||
	    fs > m->fs_maskbit || !channels ||
	    (channels > 2 && !(m->quad_ch_mask_shift && channels == 4)))
		return -EINVAL;
	switch (params_format(params)) {
	case SNDRV_PCM_FORMAT_S16_LE:
		hd = 0;
		break;
	case SNDRV_PCM_FORMAT_S24_LE:
		hd = 1;
		break;
	case SNDRV_PCM_FORMAT_S32_LE:
		hd = 2;
		break;
	default:
		return -EINVAL;
	}
	ret = regmap_write(map, m->reg_ofs_base, lower_32_bits(start));
	if (!ret)
		ret = regmap_write(map, m->reg_ofs_end, lower_32_bits(end));
	if (!ret)
		ret = regmap_write(map, m->reg_ofs_base_msb, upper_32_bits(start));
	if (!ret)
		ret = regmap_write(map, m->reg_ofs_end_msb, upper_32_bits(end));
	if (!ret && m->quad_ch_mask_shift)
		ret = regmap_update_bits(map, m->quad_ch_reg, m->quad_ch_mask_shift,
					 (channels == 4) ? BIT(m->quad_ch_shift) : 0);
	mono = (channels == 1) ^ m->mono_invert;
	if (!ret && m->mono_shift >= 0)
		ret = regmap_update_bits(map, m->mono_reg, BIT(m->mono_shift),
					 mono << m->mono_shift);
	if (!ret)
		ret = regmap_update_bits(map, m->fs_reg,
					 (u32)m->fs_maskbit << m->fs_shift,
					 fs << m->fs_shift);
	if (!ret)
		ret = regmap_update_bits(map, m->hd_reg, 3U << m->hd_shift,
					 hd << m->hd_shift);
	return ret;
}

static int mt6877_fe_startup(struct snd_pcm_substream *substream,
			     struct snd_soc_dai *dai)
{
	static const unsigned int widths[] = { 1, 2, 4 };
	static const struct snd_pcm_hw_constraint_list channels = {
		.count = ARRAY_SIZE(widths), .list = widths,
	};
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct snd_pcm_runtime *runtime = substream->runtime;
	int ret;

	if ((unsigned int)dai->id >= MT6877_MEMIF_NUM)
		return -EINVAL;
	ret = snd_soc_set_runtime_hwparams(substream, &mt6877_afe_hardware);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_step(runtime, 0, SNDRV_PCM_HW_PARAM_BUFFER_BYTES, 16);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_integer(runtime, SNDRV_PCM_HW_PARAM_PERIODS);
	if (ret < 0)
		return ret;
	if (memif_data[dai->id].quad_ch_mask_shift) {
		ret = snd_pcm_hw_constraint_list(runtime, 0,
						 SNDRV_PCM_HW_PARAM_CHANNELS, &channels);
		if (ret < 0)
			return ret;
	}
	/* 4.19 snd_pcm_lib_default_mmap consults the substream descriptor. */
	substream->dma_buffer.dev.type = SNDRV_DMA_TYPE_DEV;
	substream->dma_buffer.dev.dev = afe->dev;
	return mt6877_open_stream(afe);
}

static int mt6877_fe_hw_params(struct snd_pcm_substream *substream,
			       struct snd_pcm_hw_params *params,
			       struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	unsigned int id = dai->id;
	struct mt6877_stream *stream = &afe->streams[id];
	int ret;

	mutex_lock(&afe->lock);
	if (afe->sleeping || !READ_ONCE(afe->powered)) {
		ret = -EBUSY;
		goto out;
	}
	ret = alloc_ring(afe, stream, substream, params);
	if (!ret) {
		ret = program_ring(afe, id, substream, params);
		if (ret)
			release_ring(afe, stream, substream);
	}
out:
	mutex_unlock(&afe->lock);
	return ret;
}

static int mt6877_fe_prepare(struct snd_pcm_substream *substream,
			     struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	const struct mtk_base_memif_data *m = &memif_data[dai->id];
	struct snd_pcm_runtime *runtime = substream->runtime;
	unsigned int value;
	int ret;

	if (!afe->streams[dai->id].allocated || !runtime->rate)
		return -EINVAL;
	if (!m->pbuf_mask_shift || !m->minlen_mask_shift)
		return 0;
	value = (runtime->period_size * 1000 / runtime->rate > 10) ? 3 : 0;
	ret = regmap_update_bits(afe->regmap, m->pbuf_reg,
				 m->pbuf_mask_shift, value << m->pbuf_shift);
	if (ret)
		return ret;
	return regmap_update_bits(afe->regmap, m->minlen_reg,
				  m->minlen_mask_shift, value << m->minlen_shift);
}

static int stop_memif(struct mtk_base_afe *afe, unsigned int id)
{
	const struct mtk_base_irq_data *irq = &irq_data[memif_irq_usage[id]];
	const struct mtk_base_memif_data *m = &memif_data[id];
	struct mt6877_stream *stream = &afe->streams[id];
	int ret, off, clear, restore = 0;

	ret = regmap_update_bits(afe->regmap, m->enable_reg, BIT(m->enable_shift), 0);
	off = regmap_update_bits(afe->regmap, irq->irq_en_reg, BIT(irq->irq_en_shift), 0);
	clear = regmap_write(afe->regmap, irq->irq_clr_reg, BIT(irq->irq_clr_shift));
	if (stream->routed_here) {
		restore = regmap_update_bits(afe->regmap, irq->irq_ap_en_reg,
					     BIT(irq->irq_ap_en_shift), 0);
		if (!restore)
			stream->routed_here = false;
	}
	stream->substream = NULL;
	stream->running = !!ret;
	return ret ?: off ?: clear ?: restore;
}

static int start_memif(struct mtk_base_afe *afe, unsigned int id,
		       struct snd_pcm_substream *substream)
{
	const struct mtk_base_irq_data *irq = &irq_data[memif_irq_usage[id]];
	const struct mtk_base_memif_data *m = &memif_data[id];
	struct mt6877_stream *stream = &afe->streams[id];
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct regmap *map = afe->regmap;
	unsigned int fs = mt6877_general_rate_transform(afe->dev, runtime->rate);
	int ret;

	if (!stream->allocated || !runtime->period_size || !runtime->rate ||
	    runtime->period_size > irq->irq_cnt_maskbit || fs > irq->irq_fs_maskbit)
		return -EINVAL;
	if (stream->running)
		return -EBUSY;
	if (READ_ONCE(afe->route_error))
		return -EIO;
	ret = regmap_write(map, irq->irq_clr_reg, BIT(irq->irq_clr_shift));
	if (ret)
		return ret;
	/* Publish the cleared ring and format before starting the bus master. */
	wmb();
	ret = regmap_update_bits(map, m->enable_reg, BIT(m->enable_shift),
				 BIT(m->enable_shift));
	if (ret)
		return ret;
	if (substream->stream == SNDRV_PCM_STREAM_CAPTURE &&
	    runtime->period_size * 1000 / runtime->rate <= 10)
		udelay(300);
	ret = regmap_update_bits(map, irq->irq_cnt_reg,
				 (u32)irq->irq_cnt_maskbit << irq->irq_cnt_shift,
				 runtime->period_size << irq->irq_cnt_shift);
	if (!ret)
		ret = regmap_update_bits(map, irq->irq_fs_reg,
					 (u32)irq->irq_fs_maskbit << irq->irq_fs_shift,
					 fs << irq->irq_fs_shift);
	if (!ret)
		ret = regmap_update_bits_check(map, irq->irq_ap_en_reg,
					       BIT(irq->irq_ap_en_shift),
					       BIT(irq->irq_ap_en_shift),
					       &stream->routed_here);
	if (!ret)
		ret = regmap_update_bits(map, irq->irq_en_reg,
					 BIT(irq->irq_en_shift), BIT(irq->irq_en_shift));
	if (ret) {
		stop_memif(afe, id);
		return ret;
	}
	stream->substream = substream;
	stream->running = true;
	return 0;
}

static int mt6877_fe_trigger(struct snd_pcm_substream *substream, int cmd,
			     struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	unsigned int id = dai->id;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&afe->irq_lock, flags);
	if (!afe->powered) {
		ret = -EIO;
		goto out;
	}
	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
		ret = start_memif(afe, id, substream);
		break;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		ret = afe->streams[id].running ? stop_memif(afe, id) : 0;
		break;
	default:
		ret = -EINVAL;
		break;
	}
out:
	spin_unlock_irqrestore(&afe->irq_lock, flags);
	return ret;
}

static int mt6877_fe_hw_free(struct snd_pcm_substream *substream,
			     struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt6877_stream *stream = &afe->streams[dai->id];
	const struct mtk_base_memif_data *m = &memif_data[dai->id];
	unsigned int value;
	unsigned long flags;
	int ret = 0;

	mutex_lock(&afe->lock);
	if (!stream->allocated)
		goto out;

	spin_lock_irqsave(&afe->irq_lock, flags);
	if (stream->running)
		ret = stop_memif(afe, dai->id);
	/* Flush the stop before retiring the DMA mapping. */
	if (!ret)
		ret = regmap_read(afe->regmap, m->enable_reg, &value);
	if (!ret && (value & BIT(m->enable_shift)))
		ret = -EBUSY;
	spin_unlock_irqrestore(&afe->irq_lock, flags);

	/* A handler may have already sampled the substream under irq_lock. */
	synchronize_irq(afe->irq);
	if (!ret)
		ret = release_ring(afe, stream, substream);
out:
	mutex_unlock(&afe->lock);
	return ret;
}

static void mt6877_fe_shutdown(struct snd_pcm_substream *substream,
				struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);

	if (mt6877_fe_hw_free(substream, dai))
		dev_err(afe->dev, "cannot retire MEMIF %d\n", dai->id);
	mt6877_close_stream(afe);
}

static irqreturn_t mt6877_afe_irq_handler(int irq, void *arg)
{
	struct mtk_base_afe *afe = arg;
	struct snd_pcm_substream *elapsed[MT6877_MEMIF_NUM];
	unsigned int pending, routed, id, count = 0;
	irqreturn_t handled = IRQ_NONE;

	spin_lock(&afe->irq_lock);
	if (!afe->powered ||
	    regmap_read(afe->regmap, AFE_IRQ_MCU_EN, &routed) ||
	    regmap_read(afe->regmap, AFE_IRQ_MCU_STATUS, &pending))
		goto out;
	pending &= routed & AFE_AP_IRQS;
	if (!pending)
		goto out;

	for (id = 0; id < MT6877_MEMIF_NUM; ++id) {
		struct mt6877_stream *stream = &afe->streams[id];

		if ((pending & BIT(memif_irq_usage[id])) && stream->substream)
			elapsed[count++] = stream->substream;
	}
	regmap_write(afe->regmap, AFE_IRQ_MCU_CLR, pending);
	handled = IRQ_HANDLED;
out:
	spin_unlock(&afe->irq_lock);
	/* ALSA may call .pointer and .trigger from period_elapsed. */
	for (id = 0; id < count; ++id)
		snd_pcm_period_elapsed(elapsed[id]);
	return handled;
}

static const struct snd_soc_dai_ops mt6877_memif_dai_ops = {
	.startup = mt6877_fe_startup,
	.shutdown = mt6877_fe_shutdown,
	.hw_params = mt6877_fe_hw_params,
	.hw_free = mt6877_fe_hw_free,
	.prepare = mt6877_fe_prepare,
	.trigger = mt6877_fe_trigger,
};


#define MTK_PCM_RATES (SNDRV_PCM_RATE_8000_48000 |\
		       SNDRV_PCM_RATE_88200 |\
		       SNDRV_PCM_RATE_96000 |\
		       SNDRV_PCM_RATE_176400 |\
		       SNDRV_PCM_RATE_192000)

#define MTK_PCM_DAI_RATES (SNDRV_PCM_RATE_8000 |\
			   SNDRV_PCM_RATE_16000 |\
			   SNDRV_PCM_RATE_32000 |\
			   SNDRV_PCM_RATE_48000)

#define MTK_PCM_FORMATS (SNDRV_PCM_FMTBIT_S16_LE |\
			 SNDRV_PCM_FMTBIT_S24_LE |\
			 SNDRV_PCM_FMTBIT_S32_LE)

static struct snd_soc_dai_driver mt6877_memif_dai_driver[] = {
	/* FE DAIs: memory intefaces to CPU */
	{
		.name = "DL1",
		.id = MT6877_MEMIF_DL1,
		.playback = {
			.stream_name = "DL1",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
	{
		.name = "DL12",
		.id = MT6877_MEMIF_DL12,
		.playback = {
			.stream_name = "DL12",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
	{
		.name = "DL2",
		.id = MT6877_MEMIF_DL2,
		.playback = {
			.stream_name = "DL2",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
	{
		.name = "DL3",
		.id = MT6877_MEMIF_DL3,
		.playback = {
			.stream_name = "DL3",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
	{
		.name = "DL4",
		.id = MT6877_MEMIF_DL4,
		.playback = {
			.stream_name = "DL4",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
	{
		.name = "DL5",
		.id = MT6877_MEMIF_DL5,
		.playback = {
			.stream_name = "DL5",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
	{
		.name = "DL6",
		.id = MT6877_MEMIF_DL6,
		.playback = {
			.stream_name = "DL6",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
	{
		.name = "DL7",
		.id = MT6877_MEMIF_DL7,
		.playback = {
			.stream_name = "DL7",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
	{
		.name = "DL8",
		.id = MT6877_MEMIF_DL8,
		.playback = {
			.stream_name = "DL8",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
	{
		.name = "DL9",
		.id = MT6877_MEMIF_DL9,
		.playback = {
			.stream_name = "DL9",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
	{
		.name = "UL1",
		.id = MT6877_MEMIF_VUL12,
		.capture = {
			.stream_name = "UL1",
			.channels_min = 1,
			.channels_max = 4,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
	{
		.name = "UL2",
		.id = MT6877_MEMIF_AWB,
		.capture = {
			.stream_name = "UL2",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
	{
		.name = "UL3",
		.id = MT6877_MEMIF_VUL2,
		.capture = {
			.stream_name = "UL3",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
	{
		.name = "UL4",
		.id = MT6877_MEMIF_AWB2,
		.capture = {
			.stream_name = "UL4",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
	{
		.name = "UL5",
		.id = MT6877_MEMIF_VUL3,
		.capture = {
			.stream_name = "UL5",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
	{
		.name = "UL6",
		.id = MT6877_MEMIF_VUL4,
		.capture = {
			.stream_name = "UL6",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
	{
		.name = "UL7",
		.id = MT6877_MEMIF_VUL5,
		.capture = {
			.stream_name = "UL7",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
	{
		.name = "UL8",
		.id = MT6877_MEMIF_VUL6,
		.capture = {
			.stream_name = "UL8",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
	{
		.name = "UL_MONO_1",
		.id = MT6877_MEMIF_MOD_DAI,
		.capture = {
			.stream_name = "UL_MONO_1",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_DAI_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
	{
		.name = "UL_MONO_2",
		.id = MT6877_MEMIF_DAI,
		.capture = {
			.stream_name = "UL_MONO_2",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_DAI_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
	{
		.name = "UL_MONO_3",
		.id = MT6877_MEMIF_DAI2,
		.capture = {
			.stream_name = "UL_MONO_3",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_DAI_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mt6877_memif_dai_ops,
	},
};

/* Hostless FE streams configure a route, never expose a DMA ring. */
static struct mt6877_stream *pcm_stream(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = substream->private_data;
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(rtd->cpu_dai);
	unsigned int id = rtd->cpu_dai->id;

	if (id >= MT6877_MEMIF_NUM || !afe->streams[id].allocated)
		return NULL;
	return &afe->streams[id];
}

static snd_pcm_uframes_t mt6877_pointer(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = substream->private_data;
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(rtd->cpu_dai);
	struct snd_pcm_runtime *runtime = substream->runtime;
	const struct mtk_base_memif_data *m;
	u32 low, high, check;
	u64 current_addr;
	unsigned int i;

	if (!pcm_stream(substream) || !READ_ONCE(afe->powered))
		return 0;
	m = &memif_data[rtd->cpu_dai->id];
	for (i = 0; i < 3; ++i) {
		if (regmap_read(afe->regmap, m->reg_ofs_cur_msb, &high) ||
		    regmap_read(afe->regmap, m->reg_ofs_cur, &low) ||
		    regmap_read(afe->regmap, m->reg_ofs_cur_msb, &check))
			return SNDRV_PCM_POS_XRUN;
		if (high == check)
			break;
	}
	if (i == 3)
		return SNDRV_PCM_POS_XRUN;
	current_addr = ((u64)high << 32) | low;
	if (!current_addr || current_addr < runtime->dma_addr)
		return 0;
	current_addr -= runtime->dma_addr;
	if (current_addr >= runtime->dma_bytes)
		return 0;
	return bytes_to_frames(runtime, current_addr & ~15ULL);
}

static int pcm_copy(struct snd_pcm_substream *substream, unsigned long pos,
		    void *buf, unsigned long bytes, bool user)
{
	struct mt6877_stream *stream = pcm_stream(substream);
	struct snd_pcm_runtime *rt = substream->runtime;
	bool output = substream->stream == SNDRV_PCM_STREAM_PLAYBACK;
	void __user *ubuf = (void __user *)buf;
	unsigned char *area;

	if (!stream || pos > rt->dma_bytes || bytes > rt->dma_bytes - pos)
		return -EINVAL;
	area = rt->dma_area + pos;
	if (stream->blocks) {
		void __iomem *io = (void __force __iomem *)area;

		if (!buf)
			memset_io(io, 0, bytes);
		else if (user)
			return output ? copy_from_user_toio(io, ubuf, bytes) :
					copy_to_user_fromio(ubuf, io, bytes);
		else if (output)
			memcpy_toio(io, buf, bytes);
		else
			memcpy_fromio(buf, io, bytes);
	} else if (!buf) {
		memset(area, 0, bytes);
	} else if (user) {
		if (output)
			return copy_from_user(area, ubuf, bytes) ? -EFAULT : 0;
		return copy_to_user(ubuf, area, bytes) ? -EFAULT : 0;
	} else if (output) {
		memcpy(area, buf, bytes);
	} else {
		memcpy(buf, area, bytes);
	}
	return 0;
}

static int afe_copy_user(struct snd_pcm_substream *substream, int channel,
		     unsigned long pos, void __user *buf, unsigned long bytes)
{
	if (channel || !buf)
		return -EINVAL;
	return pcm_copy(substream, pos, (void __force *)buf, bytes, true);
}

static int afe_copy_kernel(struct snd_pcm_substream *substream, int channel,
		       unsigned long pos, void *buf, unsigned long bytes)
{
	if (channel || !buf)
		return -EINVAL;
	return pcm_copy(substream, pos, buf, bytes, false);
}

static int afe_silence(struct snd_pcm_substream *substream, int channel,
		   unsigned long pos, unsigned long bytes)
{
	if (channel || substream->stream != SNDRV_PCM_STREAM_PLAYBACK)
		return -EINVAL;
	return pcm_copy(substream, pos, NULL, bytes, false);
}

static int pcm_mmap(struct snd_pcm_substream *substream, struct vm_area_struct *vma)
{
	struct mt6877_stream *stream = pcm_stream(substream);

	if (!stream || stream->blocks)
		return -ENXIO;
	return snd_pcm_lib_default_mmap(substream, vma);
}

static const struct snd_pcm_ops afe_ops = {
	.ioctl = snd_pcm_lib_ioctl,
	.pointer = mt6877_pointer,
	.copy_user = afe_copy_user,
	.copy_kernel = afe_copy_kernel,
	.fill_silence = afe_silence,
	.mmap = pcm_mmap,
};

static bool pins_busy(struct mtk_base_afe *afe)
{
	struct mt6877_afe_private *priv = afe->platform_priv;
	unsigned int i;
	bool busy = false;

	mutex_lock(&priv->pins_lock);
	for (i = 0; i < ARRAY_SIZE(priv->pin_users); i++)
		if (priv->pin_users[i])
			busy = true;
	mutex_unlock(&priv->pins_lock);
	return busy;
}

/* The device PM lock serialises runtime callbacks. Gate MMIO in hard IRQ
 * before disabling clocks, and drain a handler which has already run.
 */
static void set_powered(struct mtk_base_afe *afe, bool enabled)
{
	unsigned long flags;

	spin_lock_irqsave(&afe->irq_lock, flags);
	WRITE_ONCE(afe->powered, enabled);
	spin_unlock_irqrestore(&afe->irq_lock, flags);
	if (!enabled)
		synchronize_irq(afe->irq);
}

static int mt6877_afe_runtime_suspend(struct device *dev)
{
	struct mtk_base_afe *afe = dev_get_drvdata(dev);
	unsigned int i, value;
	int ret;

	if (!READ_ONCE(afe->powered))
		return 0;
	mutex_lock(&afe->lock);
	if (afe->users || pins_busy(afe)) {
		ret = -EBUSY;
		goto out;
	}
	for (i = 0; i < MT6877_MEMIF_NUM; ++i)
		if (afe->streams[i].allocated) {
			ret = -EBUSY;
			goto out;
		}

	set_powered(afe, false);
	ret = regmap_update_bits(afe->regmap, AFE_DAC_CON0, BIT(0), 0);
	if (!ret)
		ret = regmap_read_poll_timeout(afe->regmap, AFE_DAC_MON, value,
					       !(value & AFE_ON_RETM_MASK_SFT),
					       20, 1000000);
	if (ret) {
		/* Do not cut power while AFE still reports active. */
		regmap_update_bits(afe->regmap, AFE_DAC_CON0, BIT(0), BIT(0));
		set_powered(afe, true);
		ret = -EBUSY;
		goto out;
	}
	/* Factory requires a double clear. Only retire the AP-owned IRQs. */
	regmap_write(afe->regmap, AFE_IRQ_MCU_CLR, AFE_AP_IRQS);
	regmap_write(afe->regmap, AFE_IRQ_MCU_CLR, AFE_AP_IRQS);
	regcache_cache_only(afe->regmap, true);
	regcache_mark_dirty(afe->regmap);
	mt6877_afe_disable_clock(afe);
out:
	mutex_unlock(&afe->lock);
	return ret;
}

static int mt6877_afe_runtime_resume(struct device *dev)
{
	struct mtk_base_afe *afe = dev_get_drvdata(dev);
	struct regmap *map = afe->regmap;
	unsigned int i, engines, irqs;
	int ret;

	ret = mt6877_afe_enable_clock(afe);
	if (ret)
		return ret;
	regcache_cache_only(map, false);
	/* Never rewrite another owner's live ring or shared SRAM layout. */
	ret = regmap_read(map, AFE_DAC_CON0, &engines);
	if (!ret)
		ret = regmap_read(map, AFE_IRQ_MCU_CON0, &irqs);
	if (ret)
		goto fail;
	for (i = 0; i < MT6877_MEMIF_NUM; ++i)
		if ((engines & BIT(memif_data[i].enable_shift)) ||
		    (irqs & BIT(memif_irq_usage[i]))) {
			ret = -EBUSY;
			goto fail;
		}
	ret = regcache_sync(map);
	if (!ret)
		ret = regmap_update_bits(afe->platform_priv->infracfg_ao,
					 PERI_BUS_DCM_CTRL, BIT(29), BIT(29));
	if (!ret)
		ret = regmap_update_bits(map, AUDIO_TOP_CON0, BIT(29), BIT(29));
	if (!ret)
		ret = regmap_update_bits(map, AFE_MEMIF_CON0,
					 CPU_HD_ALIGN_MASK_SFT, 0);
	if (!ret)
		ret = regmap_write(map, AFE_CONN_24BIT, ~0U);
	if (!ret)
		ret = regmap_write(map, AFE_CONN_24BIT_1, ~0U);
	if (!ret)
		ret = set_sram_mode(afe);
	if (!ret)
		ret = regmap_update_bits(map, AFE_DAC_CON0, BIT(0), BIT(0));
	if (ret)
		goto fail;
	WRITE_ONCE(afe->route_error, 0);
	set_powered(afe, true);
	return 0;
fail:
	regcache_cache_only(map, true);
	regcache_mark_dirty(map);
	mt6877_afe_disable_clock(afe);
	return ret;
}

#ifdef CONFIG_PM_SLEEP
static int mt6877_prepare_sleep(struct device *dev)
{
	struct mtk_base_afe *afe = dev_get_drvdata(dev);
	int ret = 0;

	mutex_lock(&afe->lock);
	WRITE_ONCE(afe->sleeping, true);
	/* device_prepare() holds one PM reference for this transaction.
	 * Any additional owner (including MTKAIF calibration) must finish.
	 */
	if (afe->users || pins_busy(afe) ||
	    atomic_read(&dev->power.usage_count) > 1) {
		WRITE_ONCE(afe->sleeping, false);
		ret = -EBUSY;
	}
	mutex_unlock(&afe->lock);
	return ret;
}

static void mt6877_complete_sleep(struct device *dev)
{
	struct mtk_base_afe *afe = dev_get_drvdata(dev);

	mutex_lock(&afe->lock);
	WRITE_ONCE(afe->sleeping, false);
	mutex_unlock(&afe->lock);
}
#endif

static const struct dev_pm_ops mt6877_pm_ops = {
	SET_RUNTIME_PM_OPS(mt6877_afe_runtime_suspend,
			   mt6877_afe_runtime_resume, NULL)
#ifdef CONFIG_PM_SLEEP
	.prepare = mt6877_prepare_sleep,
	.complete = mt6877_complete_sleep,
	SET_SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend, pm_runtime_force_resume)
#endif
};

/* Linux 4.19 creates DAI widgets before probing their component. Build
 * interconnect widgets first, then add the cross-DAI routes in one pass.
 */
static int mt6877_component_probe(struct snd_soc_component *component)
{
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(component);
	struct snd_soc_dapm_context *dapm = &component->dapm;
	struct mtk_base_afe_dai *block;
	unsigned int value;
	int ret;

	ret = pm_runtime_get_sync(afe->dev);
	if (ret < 0) {
		pm_runtime_put_noidle(afe->dev);
		return ret;
	}
	/* Initialise shadow entries used by idle mixer reads. */
	ret = regmap_read(afe->regmap, AFE_ADDA_DL_SRC2_CON1, &value);
	if (!ret)
		ret = regmap_read(afe->regmap, AFE_SIDETONE_GAIN, &value);
	if (!ret)
		ret = mt6877_add_misc_control(component);
	if (ret)
		goto put;
	list_for_each_entry(block, &afe->sub_dais, list) {
		if (block->num_controls) {
			ret = snd_soc_add_component_controls(component, block->controls,
							     block->num_controls);
			if (ret)
				goto put;
		}
		if (block->num_dapm_widgets) {
			ret = snd_soc_dapm_new_controls(dapm, block->dapm_widgets,
							block->num_dapm_widgets);
			if (ret)
				goto put;
		}
	}
	ret = mt6877_add_memif_routes(component);
	if (ret)
		goto put;
	list_for_each_entry(block, &afe->sub_dais, list) {
		ret = snd_soc_dapm_add_routes(dapm, block->dapm_routes,
					      block->num_dapm_routes);
		if (ret)
			goto put;
	}
	ret = snd_soc_dapm_new_widgets(component->card);
put:
	pm_runtime_put(afe->dev);
	return ret;
}

/* Use a single component so 4.19 only accounts one AFE for each runtime. */
static const struct snd_soc_component_driver mt6877_component = {
	.name = AFE_PCM_NAME,
	.probe = mt6877_component_probe,
	.non_legacy_dai_naming = 1,
	.ops = &afe_ops,
};

static int register_dais(struct mtk_base_afe *afe)
{
	struct snd_soc_dai_driver *drivers;
	struct mtk_base_afe_dai *block;
	unsigned int count = ARRAY_SIZE(mt6877_memif_dai_driver);
	int ret;

	ret = mt6877_dai_adda_register(afe);
	if (!ret)
		ret = mt6877_dai_i2s_register(afe);
	if (!ret)
		ret = mt6877_dai_pcm_register(afe);
	if (!ret)
		ret = mt6877_dai_hostless_register(afe);
	if (ret)
		return ret;

	list_for_each_entry(block, &afe->sub_dais, list)
		count += block->num_dai_drivers;
	drivers = devm_kcalloc(afe->dev, count, sizeof(*drivers), GFP_KERNEL);
	if (!drivers)
		return -ENOMEM;

	/* DL1 has hardware id zero. soc-core assigns the array index for
	 * a zero id, so this descriptor must be the very first DAI.
	 */
	memcpy(drivers, mt6877_memif_dai_driver, sizeof(mt6877_memif_dai_driver));
	count = ARRAY_SIZE(mt6877_memif_dai_driver);
	list_for_each_entry(block, &afe->sub_dais, list) {
		memcpy(&drivers[count], block->dai_drivers,
		       block->num_dai_drivers * sizeof(*drivers));
		count += block->num_dai_drivers;
	}
	return devm_snd_soc_register_component(afe->dev, &mt6877_component,
					       drivers, count);
}

static void mt6877_disable_pm(void *data)
{
	struct mtk_base_afe *afe = data;
	struct device *dev = afe->dev;

	pm_runtime_disable(dev);
	if (!pm_runtime_status_suspended(dev) && mt6877_afe_runtime_suspend(dev))
		dev_err(dev, "AFE was busy at detach\n");
}

static int mt6877_afe_pcm_dev_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mtk_base_afe *afe;
	struct resource *res;
	void __iomem *base;
	unsigned int i;
	int ret;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(34));
	if (ret)
		return ret;
	afe = devm_kzalloc(dev, sizeof(*afe), GFP_KERNEL);
	if (!afe)
		return -ENOMEM;
	afe->platform_priv = devm_kzalloc(dev, sizeof(*afe->platform_priv),
					  GFP_KERNEL);
	if (!afe->platform_priv)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(afe->platform_priv->mtkaif_chosen_phase); ++i)
		afe->platform_priv->mtkaif_chosen_phase[i] = -1;
	afe->dev = dev;
	platform_set_drvdata(pdev, afe);
	mutex_init(&afe->lock);
	spin_lock_init(&afe->irq_lock);
	INIT_LIST_HEAD(&afe->sub_dais);

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || res->start != 0x11210000 || resource_size(res) != 0x2000)
		return -EINVAL;
	ret = mt6877_init_clock(afe);
	if (ret)
		return ret;
	base = devm_ioremap_resource(dev, res);
	if (IS_ERR(base))
		return PTR_ERR(base);

	/* No raw reset snapshot. regcache_init will not read a gated bank. */
	afe->regmap = devm_regmap_init_mmio(dev, base, &mt6877_afe_regmap_config);
	if (IS_ERR(afe->regmap))
		return PTR_ERR(afe->regmap);
	regcache_cache_only(afe->regmap, true);
	ret = mt6877_afe_gpio_init(afe);
	if (!ret)
		ret = init_sram(afe);
	if (ret)
		return ret;
	afe->irq = platform_get_irq(pdev, 0);
	if (afe->irq <= 0)
		return afe->irq ?: -ENXIO;
	ret = devm_request_irq(dev, afe->irq, mt6877_afe_irq_handler,
			       IRQF_TRIGGER_NONE, "Afe_ISR_Handle", afe);
	if (ret)
		return ret;

	pm_runtime_enable(dev);
	ret = devm_add_action_or_reset(dev, mt6877_disable_pm, afe);
	if (ret)
		return ret;
	if (!pm_runtime_enabled(dev))
		return -EOPNOTSUPP;
	ret = pm_runtime_get_sync(dev);
	if (ret < 0) {
		pm_runtime_put_noidle(dev);
		return ret;
	}
	ret = pm_runtime_put_sync(dev);
	if (ret < 0)
		return ret;
	ret = mt6877_audio_init();
	if (ret)
		return ret;
	ret = mt6877_set_local_afe(afe);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, mt6877_clear_local_afe, afe);
	if (ret)
		return ret;
	return register_dais(afe);
}

static const struct of_device_id mt6877_afe_pcm_dt_match[] = {
	{ .compatible = "mediatek,mt6877-sound" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6877_afe_pcm_dt_match);

static struct platform_driver mt6877_afe_pcm_driver = {
	.probe = mt6877_afe_pcm_dev_probe,
	.driver = {
		.name = "mt6877-audio",
		.of_match_table = mt6877_afe_pcm_dt_match,
		.pm = &mt6877_pm_ops,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(mt6877_afe_pcm_driver);

MODULE_DESCRIPTION("MediaTek MT6877 AFE for BL8000");
MODULE_LICENSE("GPL v2");
