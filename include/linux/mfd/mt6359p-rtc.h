/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __LINUX_MFD_MT6359P_RTC_H
#define __LINUX_MFD_MT6359P_RTC_H

#include <linux/mutex.h>

struct device;
struct regmap;

#define MT6359P_RTC_BASE	0x580
#define MT6359P_RTC_BBPU	0x08
#define MT6359P_RTC_WRTGR	0x42
#define MT6359P_RTC_TIMEOUT_NS	500000000ULL

/* Calendar, wake alarms and the shutdown oscillator share a latch. */
struct mt6359p_rtc_bus {
	struct regmap *map;
	struct mutex lock;
};

struct mt6359p_rtc_bus *mt6359p_rtc_get_bus(struct device *pmic);
int mt6359p_rtc_trigger(struct mt6359p_rtc_bus *bus, u32 base);

#endif
