/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (c) 2020 MediaTek Inc. */
#ifndef __BL8000_CONN_MT6877_H
#define __BL8000_CONN_MT6877_H

#include <linux/clk.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/notifier.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/workqueue.h>

#include "include/conninfra.h"

#define CN_CMD_OFFSET	0x2bcc00
#define CN_CMD_LEN	(8 + 4 * 1600)

/* The index is part of the BL8000 consys@18000000 reg ABI. */
enum mt6877_bank {
	CN_RGU, CN_CFG, CN_CK, CN_BUS, CN_HOST, CN_INFRA, CN_GPIO,
	CN_SPM, CN_TOPRGU, CN_SLEEP, CN_SW, CN_AFE, CN_SEMA, CN_SPI,
	CN_IO, CN_THERM, CN_BCRM, CN_BANKS
};

enum mt6877_supply {
	CN_V18, CN_V13, CN_WF1, CN_WF2, CN_VFE, CN_NR_RAILS
};

struct cn_rail {
	struct regulator *reg;
	bool enabled;
	bool claimed;
	u16 lp, mode, en, cfg, mask;
};

struct mt6877_conn {
	struct device *dev;
	struct clk *pg;
	struct regmap *map;
	struct regmap *toprgu;
	struct cn_rail rail[CN_NR_RAILS];
	struct notifier_block overcurrent;
	struct workqueue_struct *queue;
	void __iomem *base[CN_BANKS];
	void __iomem *sysram;
	void __iomem *src;
	void __iomem *timeout;
	void __iomem *commands;
	unsigned int commands_offset;
	phys_addr_t emi;
	unsigned int size;
	unsigned int fw_step;
	bool fw_eea;
	bool rc;
	bool voted;
	bool pins;
	bool gate;
	bool gate_failed;
	bool suspended;
	bool active;
	bool fault;
	bool oc;
	bool closing;
	int gpio;
	unsigned int requested;
	u32 pin_dir, pin_out, drive;
};

void mt6877_conn_overcurrent(struct mt6877_conn *c);
int mt6877_conn_pmic_probe(struct mt6877_conn *c);
int mt6877_conn_common_on(struct mt6877_conn *c);
int mt6877_conn_common_lp(struct mt6877_conn *c);
int mt6877_conn_wifi_on(struct mt6877_conn *c);
int mt6877_conn_wifi_off(struct mt6877_conn *c);
int mt6877_conn_common_off(struct mt6877_conn *c);
int mt6877_conn_vfe(struct mt6877_conn *c, bool on);
int mt6877_conn_map(struct mt6877_conn *c);
int mt6877_conn_bus_status(struct mt6877_conn *c);
int mt6877_conn_emi_claim(struct mt6877_conn *c);
int mt6877_conn_copy_fw(struct mt6877_conn *c, unsigned int offset,
			 const void *data, size_t len);
int mt6877_conn_start(struct mt6877_conn *c);
int mt6877_conn_stop(struct mt6877_conn *c);

#endif
