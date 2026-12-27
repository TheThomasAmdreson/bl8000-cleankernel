/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2019 MediaTek Inc.
 * BL8000 subset of the ruby GPL ECCCI mt6853 firmware interface.
 * Power and clock management only. No arbitrary service dispatcher.
 */
#ifndef __MODEM_SECURE_BASE_H__
#define __MODEM_SECURE_BASE_H__

#include <linux/arm-smccc.h>

/* Image +0x922c0c..+0x922c38 and +0x9233f4..+0x923424. */
#ifndef MTK_SIP_KERNEL_CCCI_CONTROL
#define MTK_SIP_KERNEL_CCCI_CONTROL	0xc2000505U
#endif

enum CCCI_SECURE_REQ_ID {
	MD_CLOCK_REQUEST = 5,
	MD_POWER_CONFIG = 6,
	MD_FLIGHT_MODE_SET = 7,
	SCP_CLK_SET_DONE = 13,
};

enum MD_CLOCK_REG_ID {
	MD_REG_AP_MDSRC_REQ = 0,
	MD_REG_AP_MDSRC_ACK = 1,
	MD_REG_AP_MDSRC_SETTLE = 2,
};

enum MD_POWER_CONFIG_ID {
	MD_KERNEL_BOOT_UP = 0,
	MD_CHECK_FLAG = 2,
	MD_CHECK_DONE = 3,
	MD_BOOT_STATUS = 4,
};

#endif
