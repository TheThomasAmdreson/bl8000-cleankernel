// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2016 MediaTek Inc.
 * Count bytes at the same two HIF completion boundaries. This target has
 * no vendor frequency or RPS policy. Never vote a clock from a traffic log.
 */
#include <linux/atomic.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include "bl8000-hif.h"

static atomic64_t down_bytes, up_bytes;
static u64 started;
static bool verbose;

int mtk_ccci_speed_monitor_init(void)
{
	if (READ_ONCE(started))
		return -EBUSY;
	atomic64_set(&down_bytes, 0);
	atomic64_set(&up_bytes, 0);
	WRITE_ONCE(started, ktime_get_ns());
	return 0;
}

void mtk_ccci_add_dl_pkt_size(int size)
{
	if (size > 0)
		atomic64_add(size, &down_bytes);
}

void mtk_ccci_add_ul_pkt_size(int size)
{
	if (size > 0)
		atomic64_add(size, &up_bytes);
}

int mtk_ccci_toggle_net_speed_log(void)
{
	if (!READ_ONCE(started))
		return -ENOLINK;
	WRITE_ONCE(verbose, !READ_ONCE(verbose));
	return READ_ONCE(verbose);
}

void bl_dpmaif_traffic_stop(void)
{
	u64 begin = READ_ONCE(started);
	u64 elapsed;

	if (!begin)
		return;
	elapsed = div_u64(ktime_get_ns() - begin, NSEC_PER_MSEC);
	WRITE_ONCE(started, 0);
	if (READ_ONCE(verbose))
		pr_info("MD1 DPMAIF duration_ms=%llu rx_bytes=%lld tx_bytes=%lld\n",
			(unsigned long long)elapsed, (long long)atomic64_read(&down_bytes),
			(long long)atomic64_read(&up_bytes));
}
