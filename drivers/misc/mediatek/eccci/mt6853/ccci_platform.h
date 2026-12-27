/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2019 MediaTek Inc.
 * Adapted from ruby GPL ECCCI mt6853 for BL8000.
 */
#ifndef __CCCI_PLATFORM_H__
#define __CCCI_PLATFORM_H__

#include <linux/io.h>
#include "ccci_config.h"
#include "modem_reg_base.h"

struct ccci_modem;
struct md_ccif_ctrl;

struct ccci_plat_val {
	void __iomem *infra_ao_base;
	unsigned int md_gen;
	unsigned long offset_epof_md1;
	void __iomem *md_plat_info;
};

int ccci_platform_init(struct ccci_modem *md);
int ccci_reset_ccif_hw(unsigned char md_id, int ccif_id,
		       void __iomem *base_a, void __iomem *base_b,
		       struct md_ccif_ctrl *ctl);
int ccci_notify_set_scpmem(void);

#endif
