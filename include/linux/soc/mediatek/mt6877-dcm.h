/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __SOC_MEDIATEK_MT6877_DCM_H
#define __SOC_MEDIATEK_MT6877_DCM_H

/* One immutable classification of the existing late-init EMI reads.
 * This accessor performs no I/O and says nothing about current power.
 */
#ifdef CONFIG_MTK_MT6877_DCM
const char *mt6877_dcm_emi_boot(void);
#else
static inline const char *mt6877_dcm_emi_boot(void)
{
	return "unknown";
}
#endif

#endif
