/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_POWER_MT6360_BC12_H
#define _LINUX_POWER_MT6360_BC12_H

#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/types.h>

struct device;

/* Values passed in CHARGE_TYPE to the MediaTek "charger" power supply.
 * These are distinct from the power_supply_usb_type enum.
 */
enum mt6360_charger_type {
	MT6360_CHARGER_UNKNOWN = 0,
	MT6360_STANDARD_HOST = 1,
	MT6360_CHARGING_HOST = 2,
	MT6360_NONSTANDARD_CHARGER = 3,
	MT6360_STANDARD_CHARGER = 4,
};

/* dev is the parent of the supply referenced by extcon_usb/charger.
 * Call from a sleepable Type-C attach/detach notification.
 */
#if IS_ENABLED(CONFIG_MT6360_PMU_CHARGER_TYPE_DETECT)
int mt6360_enable_chg_type_det(struct device *dev, bool enable);
int mt6360_bc12_suspend_ready(struct device *dev);
#else
static inline int mt6360_enable_chg_type_det(struct device *dev, bool enable)
{
	return -ENODEV;
}
#endif

#endif
