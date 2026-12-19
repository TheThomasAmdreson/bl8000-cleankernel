/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MT6877_AEE_INTERNAL_H
#define __MT6877_AEE_INTERNAL_H

#include <linux/types.h>

void aee_rr_rec_fiq_step(u8 step);
void aee_rr_rec_exp_type(u32 type);
void aee_rr_rec_kick(u32 mask);
void aee_rr_rec_check(u32 mask);
void aee_rr_rec_wdk_ktime(u64 ns);
void aee_rr_rec_wdk_systimer_cnt(u64 count);
void aee_rr_rec_hang_detect_timeout_count(u32 count);

#endif
