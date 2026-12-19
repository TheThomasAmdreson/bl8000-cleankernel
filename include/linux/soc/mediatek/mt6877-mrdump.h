/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __LINUX_MT6877_MRDUMP_H
#define __LINUX_MT6877_MRDUMP_H

#include <linux/types.h>

#ifdef CONFIG_MTK_AEE_IPANIC
bool mt6877_mrdump_reset_pending(void);
#else
static inline bool mt6877_mrdump_reset_pending(void) { return false; }
#endif

#endif
