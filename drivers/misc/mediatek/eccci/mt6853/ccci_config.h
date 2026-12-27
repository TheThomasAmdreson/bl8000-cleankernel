/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2019 MediaTek Inc.
 * MT6877 subset of the ruby GPL ECCCI mt6853/ccci_config.h.
 * BL8000 mddriver: generation 0x1899, platform 0x1add, HIF mask 6.
 */
#ifndef __ECCCI_INTERNAL_OPTION__
#define __ECCCI_INTERNAL_OPTION__

#include "../ccci_common_config.h"

#define MD_GENERATION		6297
#define MD_PLATFORM_INFO	"6297"
#define AP_PLATFORM_INFO	"MT6877"
#define CCCI_DRIVER_VER		0x20110118
#define MT6297

#define CCCI_EE_OFFSET_EPON_MD1	0x2844
#define CCCI_EE_OFFSET_EPOF_MD1	0x2840
#define CCCI_USE_DFD_OFFSET_0

/* No SCP mailbox assumption follows from the presence of a sensor hub. */
#define FEATURE_CLK_BUF
#define _97_REORDER_BAT_PAGE_TABLE_
#define _HW_REORDER_SW_WORKAROUND_
#define REFINE_BAT_OFFSET_REMOVE
#define PIT_USING_CACHE_MEM
#define USING_TX_DONE_KERNEL_THREAD

#endif
