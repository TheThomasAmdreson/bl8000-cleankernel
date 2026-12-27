// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2016 MediaTek Inc.
 * Image +8fb920 / +9074c8. Keep counts, never addresses or radio data.
 */
#include <linux/atomic.h>
#include <linux/kernel.h>
#include <linux/ratelimit.h>
#include "ccif_hif_platform.h"
#include "ccci_debug_info.h"

static atomic64_t counts[CCIF_CH_NUM], last_irq;

void ccif_debug_info_init(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(counts); i++)
		atomic64_set(&counts[i], 0);
	atomic64_set(&last_irq, 0);
}

void ccif_debug_save_irq(u8 qno, u64 ns)
{
	if (qno >= ARRAY_SIZE(counts))
		return;
	atomic64_inc(&counts[qno]);
	atomic64_set(&last_irq, ns);
}

void bl_ccif_stats(void)
{
	s64 total = 0;
	int i;

	for (i = 0; i < ARRAY_SIZE(counts); i++)
		total += atomic64_read(&counts[i]);
	pr_info_ratelimited("BL8000 CCIF: channels=%lld last_ns=%lld\n",
			    (long long)total, (long long)atomic64_read(&last_irq));
}
