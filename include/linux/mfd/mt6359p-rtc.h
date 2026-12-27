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
	/* The RTC is a nested interrupt of the PMIC's EINT. */
	bool registered;
	bool alarm_checked;
};

struct mt6359p_rtc_bus *mt6359p_rtc_get_bus(struct device *pmic);
bool mt6359p_irq_matches(struct device *pmic, int virq, unsigned int id,
			 const char *name);
int mt6359p_rtc_trigger(struct mt6359p_rtc_bus *bus, u32 base);

/*
 * Lockless, no register I/O. Valid after dpm_suspend_start(), including
 * platform .prepare and the noirq entry check. A PMIC edge revokes it.
 * This describes permission for this attempt, not proof of sleep.
 */
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
bool mt6359p_wake_ready(void);
#else
static inline bool mt6359p_wake_ready(void) { return false; }
#endif

#endif
