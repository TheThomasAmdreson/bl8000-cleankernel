/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MT6877_EMI_H
#define __MT6877_EMI_H

#include <linux/kconfig.h>
#include <linux/types.h>

int mt6877_emi_protect_scp(phys_addr_t start, size_t size);
#ifdef CONFIG_MTK_BL8000_CONNINFRA
int mt6877_emi_protect_conn(phys_addr_t start, size_t size);
#endif

/* Called from process context after the firmware accepted its share. */
#ifdef CONFIG_MEDIATEK_EMI
void mt6877_emi_sspm_ready(void);
void mt6877_emi_mcupm_ready(void);
#else
static inline void mt6877_emi_sspm_ready(void) {}
static inline void mt6877_emi_mcupm_ready(void) {}
#endif

#endif
