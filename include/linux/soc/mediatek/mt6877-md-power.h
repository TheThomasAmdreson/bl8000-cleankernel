/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MT6877_MD_POWER_H
#define __MT6877_MD_POWER_H

#include <linux/types.h>

struct clk;
struct device;
struct regulator_dev;

/* No setters. The platform owner borrows a rail only while the
 * provider's device lock is held. Match the physical provider first.
 */
struct mt6877_md_rail {
	struct regulator_dev *rdev;
	unsigned int boot;
};

int mt6315_md1_rails(struct device *dev, struct mt6877_md_rail *sram,
		     struct mt6877_md_rail *modem);
int mt6359p_md1_vrf(struct device *dev, struct mt6877_md_rail *rf);
int mt6359p_md1_boot_selector(struct device *dev, unsigned int *selector);
int mt6877_md1_clkbuf_ready(void);
int mt6877_md1_pg_state(struct clk *clk, bool *on);

#ifdef CONFIG_MTK_BL8000_CONNINFRA
int mt6877_conn_clkbuf_ctrl(bool on);
#endif

#endif
