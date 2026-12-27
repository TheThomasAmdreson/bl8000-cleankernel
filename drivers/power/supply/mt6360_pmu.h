/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _MT6360_PMU_H
#define _MT6360_PMU_H

#include <linux/types.h>

struct mt6360_pmu;

int mt6360_pmu_reg_read(struct mt6360_pmu *pmu, u8 reg);
int mt6360_pmu_reg_update_bits(struct mt6360_pmu *pmu, u8 reg, u8 mask,
			       u8 value);
int mt6360_pmu_drain_attachi(struct mt6360_pmu *pmu);
int mt6360_pmu_suspend_ready(struct mt6360_pmu *pmu);
ssize_t mt6360_pmu_sleep_state(struct mt6360_pmu *pmu, char *buf);

#endif
