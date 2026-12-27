/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MT6360_BC12_INTERNAL_H
#define _MT6360_BC12_INTERNAL_H

#include <linux/mutex.h>
#include <linux/power/mt6360-bc12.h>
#include <linux/power_supply.h>
#include <linux/workqueue.h>

struct mt6360_bc12 {
	struct device *dev;
	struct mt6360_pmu *pmu;
	struct phy *usb2;
	struct power_supply *psy;
	struct power_supply_desc desc;
	struct mutex lock;
	struct delayed_work ready_work;
	unsigned int checks;
	bool attach;
	bool online;
	bool usbchgen;
	bool reset_failed;
	bool chrdet_ext;
	int detected;
	bool removing;
	enum mt6360_charger_type type;
#ifdef CONFIG_BL8000_POWER
	/* Protected by lock. The generation changes even for quick bounces. */
	u32 generation;
	bool claimed;
	bool sleeping;
	u64 last_treg_ns;
#endif
};

#endif
