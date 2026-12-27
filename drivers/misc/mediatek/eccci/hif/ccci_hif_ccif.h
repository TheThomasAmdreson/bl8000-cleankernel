/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2016 MediaTek Inc.
 */

#ifndef __MODEM_CCIF_H__
#define __MODEM_CCIF_H__

#include <linux/device.h>
#include <linux/pm_wakeup.h>
#include <linux/dmapool.h>
#include <linux/atomic.h>
#include "mt-plat/mtk_ccci_common.h"
#include "ccci_config.h"
#include "ccci_ringbuf.h"
#include "ccci_core.h"
#include "ccci_modem.h"
#include "ccci_hif_internal.h"

#define QUEUE_NUM   16

/* Special wakeup bit in the FS service's data[0]. */
#define CCCI_FS_AP_CCCI_WAKEUP (0x40000000)
#define RX_BUDGET 16

struct ccci_hif_ccif_val {
	struct regmap *infra_ao_base;
	unsigned int md_gen;
};

struct ccif_sram_layout {
	struct ccci_header dl_header;
	struct md_query_ap_feature md_rt_data;
	struct ccci_header up_header;
	struct ap_query_md_feature ap_rt_data;
};

enum ringbuf_id {
	RB_NORMAL,
	RB_EXP,
	RB_MAX,
};

enum hifccif_state {
	HIFCCIF_STATE_MIN  = 0,
	HIFCCIF_STATE_PWROFF,
	HIFCCIF_STATE_PWRON,
	HIFCCIF_STATE_EXCEPTION,
	HIFCCIF_STATE_MAX,
};
struct md_ccif_ctrl {
	enum hifccif_state ccif_state;
	unsigned int total_smem_size;
	unsigned int sram_size;
	void __iomem *ccif_ap_base;
	void __iomem *ccif_md_base;
	void __iomem *md_ccif4_base;
	void __iomem *md_ccif5_base;
	unsigned int ap_ccif_irq0_id;
	unsigned int ap_ccif_irq1_id;
	atomic_t wakeup_src;
	unsigned char md_id;
	unsigned char hif_id;
	struct ccci_hif_traffic traffic_info;
	struct ccci_hif_ops *ops;
	struct platform_device *plat_dev;
	struct ccci_hif_ccif_val plat_val;
};

int md_fsm_exp_info(int md_id, unsigned int channel_id);
#endif /* __MODEM_CCIF_H__ */
