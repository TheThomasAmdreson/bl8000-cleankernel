/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MT6877_SLEEP_WDT_H
#define __MT6877_SLEEP_WDT_H

#include <linux/types.h>

/*
 * Between device prepare and complete. Zero means that TOPRGU is off,
 * U64_MAX means there is no validated handoff, otherwise the absolute
 * CLOCK_BOOTTIME deadline of the alarm queued by the boot watchdog.
 */
#if defined(CONFIG_BL8000_SYSTEM_SLEEP) && defined(CONFIG_MEDIATEK_WATCHDOG)
#define MT6877_SLEEP_WDT
u64 mt6877_wdt_sleep_deadline(void);
#else
static inline u64 mt6877_wdt_sleep_deadline(void) { return ~0ULL; }
#endif

#endif
