/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2019 MediaTek Inc.
 * BL8000 / MT6877, 6297 layout from ruby GPL ECCCI mt6853.
 */
#ifndef __CCIF_HIF_PLATFORM_H__
#define __CCIF_HIF_PLATFORM_H__

#include <linux/io.h>
#include <linux/spinlock.h>
#include "ccci_config.h"

extern unsigned int devapc_check_flag;
extern spinlock_t devapc_flag_lock;

/* The CCIF owner controls the clock gate under devapc_flag_lock. */
int ccif_read32(void *base, unsigned long offset);
void ccif_write32(void __iomem *base, unsigned long offset, u32 value);

#define APCCIF_CON		0x00
#define APCCIF_BUSY		0x04
#define APCCIF_START		0x08
#define APCCIF_TCHNUM		0x0c
#define APCCIF_RCHNUM		0x10
#define APCCIF_ACK		0x14
#define APCCIF_CHDATA		0x100

#define RINGQ_BASE		0
#define RINGQ_SRAM		15
#define RINGQ_EXP_BASE		15
#define CCIF_CH_NUM		24
#define AP_MD_CCB_WAKEUP	7

#define H2D_EXCEPTION_ACK		(RINGQ_EXP_BASE + 1)
#define H2D_EXCEPTION_CLEARQ_ACK	(RINGQ_EXP_BASE + 2)
#define H2D_FORCE_MD_ASSERT		(RINGQ_EXP_BASE + 3)
#define H2D_MPU_FORCE_ASSERT		(RINGQ_EXP_BASE + 4)

#define H2D_SRAM	RINGQ_SRAM
#define H2D_RINGQ0	(RINGQ_BASE + 0)
#define H2D_RINGQ1	(RINGQ_BASE + 1)
#define H2D_RINGQ2	(RINGQ_BASE + 2)
#define H2D_RINGQ3	(RINGQ_BASE + 3)
#define H2D_RINGQ4	(RINGQ_BASE + 4)
#define H2D_RINGQ5	(RINGQ_BASE + 5)
#define H2D_RINGQ6	(RINGQ_BASE + 6)
#define H2D_RINGQ7	(RINGQ_BASE + 7)

#define CCIF_HW_CH_RX_RESERVED		(BIT(RINGQ_EXP_BASE) | BIT(RINGQ_EXP_BASE + 5))
#define D2H_EXCEPTION_INIT		(RINGQ_EXP_BASE + 1)
#define D2H_EXCEPTION_INIT_DONE		(RINGQ_EXP_BASE + 2)
#define D2H_EXCEPTION_CLEARQ_DONE	(RINGQ_EXP_BASE + 3)
#define D2H_EXCEPTION_ALLQ_RESET	(RINGQ_EXP_BASE + 4)
#define AP_MD_SEQ_ERROR			(RINGQ_EXP_BASE + 6)
#define AP_MD_PEER_WAKEUP		(RINGQ_EXP_BASE + 5)
#define D2H_SRAM	RINGQ_SRAM
#define D2H_RINGQ0	(RINGQ_BASE + 0)
#define D2H_RINGQ1	(RINGQ_BASE + 1)
#define D2H_RINGQ2	(RINGQ_BASE + 2)
#define D2H_RINGQ3	(RINGQ_BASE + 3)
#define D2H_RINGQ4	(RINGQ_BASE + 4)
#define D2H_RINGQ5	(RINGQ_BASE + 5)
#define D2H_RINGQ6	(RINGQ_BASE + 6)
#define D2H_RINGQ7	(RINGQ_BASE + 7)

#endif
