/* SPDX-License-Identifier: GPL-2.0 */
/*
 * AW88394, BL8000 board implementation. Register fields and ACF format
 * adapted from AW883xx v1.2.0, aw_pid_2049_reg.h and aw_device.h.
 * Copyright (c) 2021 MediaTek Inc.
 */

#ifndef __BL8000_AW88394_INTERNAL_H
#define __BL8000_AW88394_INTERNAL_H

#include <linux/i2c.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>

#include "bl8000-aw88394.h"

#define AW_PID			0x2049
#define AW_RATE			48000U
#define AW_REG_COUNT		46
#define AW_FW_BASE		0x8c00
#define AW_FW_BYTES		0x10d4
#define AW_CFG_BASE		0x9c80
#define AW_CFG_BYTES		0x0594
#define AW_CFG_MONITOR		0x9ce2
#define AW_CFG_VCALB		0x9cf7
#define AW_CFG_RE		0x9d00
#define AW_CFG_RA		0x9d02
#define AW_CFG_TEMP		0x9d71
#define AW_CFG_CRC		0x9f42
#define AW_CFG_FS		0x9f44
#define AW_CFG_OFFSET(addr)	(((addr) - AW_CFG_BASE) * 2U)

#define AW_ID			0x00
#define AW_SYSST		0x01
#define AW_SYSINT		0x02
#define AW_SYSINTM		0x03
#define AW_SYSCTRL		0x04
#define AW_SYSCTRL2		0x05
#define AW_I2SCTRL		0x06
#define AW_I2SCFG1		0x07
#define AW_HAGCCFG7		0x0f
#define AW_I2SCFG3		0x12
#define AW_DBGCTRL		0x13
#define AW_VBAT			0x21
#define AW_TEMP			0x22
#define AW_DSPMADD		0x40
#define AW_DSPMDAT		0x41
#define AW_WDT			0x42
#define AW_PLLCTRL1		0x52
#define AW_EFRH			0x78 /* read-only sense trim */
#define AW_EFRM2		0x79 /* read-only sense trim */

#define AW_PWDN			BIT(0)
#define AW_AMPPD		BIT(1)
#define AW_DSPBY		BIT(2)
#define AW_I2SEN		BIT(6)
#define AW_RCV_MODE		BIT(7)
#define AW_HMUTE		BIT(8)
#define AW_TX_EN		BIT(0)
#define AW_RX_EN		BIT(1)
#define AW_AGC_DSP_CTL		BIT(15)
#define AW_VDSEL		BIT(0)
#define AW_MEM_HCLK		BIT(3)
#define AW_CCO_BYPASS		BIT(14)
#define AW_VOL_MAX		720
#define AW_VOL_STEP		48

struct firmware;
struct snd_pcm_substream;

struct aw_profile {
	const struct firmware *acf;
	const u8 *regs;
	const u8 *fw;
	u8 *cfg;
	u32 re_mohm;
	s16 temp_lo;
	s16 temp_hi;
	s16 mv_lo;
	s16 mv_hi;
	u16 attenuation;
};

struct aw_pa {
	struct i2c_client *client;
	struct mutex lock;
	struct delayed_work monitor;
	struct aw_profile profile;
	enum bl8000_aw_state state;
	struct snd_pcm_substream *playback;
	struct snd_pcm_substream *feedback;
	struct pid *owner;
	unsigned long deadline;
	int reset_gpio;
	int irq_gpio;
	int irq;
	int error;
	bool identified;
	bool format_set;
	bool dapm_ready;
	bool tx_enabled;
	bool suspended;
	bool removing;
};

/* All entry points are called with pa->lock held. */
int aw88394_load(struct aw_pa *pa);
void aw88394_unload(struct aw_pa *pa);
int aw88394_standby(struct aw_pa *pa);
int aw88394_play(struct aw_pa *pa);
int aw88394_feedback(struct aw_pa *pa, bool enable);
int aw88394_check(struct aw_pa *pa);
int aw88394_quiet(struct aw_pa *pa, bool fade);

#endif
