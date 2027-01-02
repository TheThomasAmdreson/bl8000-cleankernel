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

#ifdef CONFIG_MTK_BL8000_WLAN
struct device;
struct reserved_mem;

/* Fixed BL8000 WLAN reservation. The arguments are witnesses from
 * dma_alloc_coherent(), not inputs to select a region or its policy. */
#define MT6877_WLAN_POOL_BYTES 0xf20000U
const struct reserved_mem *mt6877_emi_wlan_reservation(struct device *dev);
int mt6877_emi_bind_wlan(struct device *dev, dma_addr_t base, size_t bytes);
int mt6877_emi_verify_wlan(struct device *dev, dma_addr_t base, size_t bytes);
int mt6877_emi_wlan_status(char *buf, size_t size);
bool mt6877_emi_wlan_faulted(void);
/* One-way fault notification. No address or register data leaves EMI. */
void bl8000_wmt_emi_violation(void);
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
