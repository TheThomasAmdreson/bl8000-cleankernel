/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (C) 2016 MediaTek Inc. */
#ifndef BL8000_CCIF_DEBUG_INFO_H
#define BL8000_CCIF_DEBUG_INFO_H

#include <linux/types.h>

void ccif_debug_info_init(void);
void ccif_debug_save_irq(u8 qno, u64 ns);
void bl_ccif_stats(void);

#endif
