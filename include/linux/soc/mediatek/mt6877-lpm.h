/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MT6877_LPM_H
#define __MT6877_LPM_H

#include <linux/types.h>

/* Platform data for the mtk_cpuidle_pm child. Called with IRQs off. */
struct mt6877_cpuidle_pm {
	bool (*idle_allowed)(unsigned int cpu);
};

#ifdef CONFIG_BL8000_SYSTEM_SLEEP
struct platform_s2idle_ops;
int mt6877_s2idle_result(const struct platform_s2idle_ops *ops, int error);
int mt6877_cpuidle_arm_sleep(bool on);
bool mt6877_lvts_sleep_ready(void);
bool mt6877_s2idle_cluster_candidate(void);
void mt6877_s2idle_enter(unsigned int cpu, u32 retention, u32 system, u32 cluster);
#endif

#endif
