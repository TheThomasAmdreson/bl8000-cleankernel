/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MT6877_LPM_H
#define __MT6877_LPM_H

#include <linux/types.h>

/* Platform data for the mtk_cpuidle_pm child. Called with IRQs off. */
struct mt6877_cpuidle_pm {
	bool (*idle_allowed)(unsigned int cpu);
};

#endif
