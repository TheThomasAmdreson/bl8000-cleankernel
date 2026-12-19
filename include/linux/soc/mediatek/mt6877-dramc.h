/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __LINUX_SOC_MEDIATEK_MT6877_DRAMC_H
#define __LINUX_SOC_MEDIATEK_MT6877_DRAMC_H

#include <linux/types.h>

/* LK steps and measured rate use the same units. DVFSRC scales by 1000. */
bool mtk_dramc_ready(void);
int mtk_dramc_get_steps_freq(unsigned int step);
int mtk_dramc_get_data_rate(void);
u32 mtk_dramc_get_ddr_type(void);
u32 mtk_dramc_get_mr4(unsigned int channel);

bool mtk_emicen_ready(void);
u32 mtk_emicen_get_ch_cnt(void);
u32 mtk_emicen_get_rk_cnt(void);
/* EMICEN rank sizes are byte counts. */
u64 mtk_emicen_get_rk_size(unsigned int rank);

#endif
