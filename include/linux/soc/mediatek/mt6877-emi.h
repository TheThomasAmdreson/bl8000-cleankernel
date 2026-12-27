/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MT6877_EMI_H
#define __MT6877_EMI_H

#include <linux/kconfig.h>
#include <linux/types.h>
#include <linux/errno.h>

/* Internal expected policy for the BL8000 MD1 bank. Ordered regions
 * 10..16 and 22. No MPU values are returned to the caller.
 */
struct mt6877_md_emi_rule {
	u32 first, last, id, apc[2];
};

struct mt6877_md_emi_bank {
	u32 base;
	struct mt6877_md_emi_rule rules[8];
};

#if defined(CONFIG_MEDIATEK_EMI) && defined(CONFIG_MTK_NET_CCMNI)
int mt6877_emi_verify_md(const struct mt6877_md_emi_bank *bank,
			  const char **reason);
#else
static inline int mt6877_emi_verify_md(const struct mt6877_md_emi_bank *bank,
					const char **reason)
{
	if (reason)
		*reason = "emi-off";
	return -EOPNOTSUPP;
}
#endif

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
