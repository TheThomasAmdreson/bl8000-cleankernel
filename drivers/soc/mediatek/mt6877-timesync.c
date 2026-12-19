// SPDX-License-Identifier: GPL-2.0
/*
 * MCUPM +0x873a48 / +0x1be1480 and SSPM +0x873bd8 / +0x1beb5c0.
 * A version shared by both high words lets firmware detect a torn sample.
 */
#include <linux/clocksource.h>
#include <linux/math64.h>
#include <linux/sched/clock.h>
#include <clocksource/arm_arch_timer.h>
#include <asm/sysreg.h>

#include "mt6877-timesync.h"

static u64 timesync_tick_read(const struct cyclecounter *cc)
{
	return arch_timer_read_counter();
}

static void timesync_sync_base(struct mtk_fw_time *sync, bool suspend)
{
	unsigned long flags;
	u64 ns, ticks;
	u32 tag;

	spin_lock_irqsave(&sync->lock, flags);
	if (sync->pending && (readl(sync->pending) & sync->mask))
		goto out;
	ns = timecounter_read(&sync->tc);
	ticks = sync->tc.cycle_last;
	sync->version = (sync->version + 1) & 7;
	tag = ((u32)sync->version << 28) | (suspend ? BIT(31) : 0);

	/* Firmware consumes high tick, low tick, low ns, high ns, in order. */
	writel(tag | upper_32_bits(ticks), sync->dest);
	mb();
	writel(lower_32_bits(ticks), sync->dest + 4);
	mb();
	writel(lower_32_bits(ns), sync->dest + 12);
	mb();
	writel(tag | upper_32_bits(ns), sync->dest + 8);
	mb();
out:
	spin_unlock_irqrestore(&sync->lock, flags);
}

static void timesync_ws(struct work_struct *work)
{
	struct mtk_fw_time *sync = container_of(work, struct mtk_fw_time, work);

	timesync_sync_base(sync, false);
}

static enum hrtimer_restart timesync_refresh(struct hrtimer *timer)
{
	struct mtk_fw_time *sync = container_of(timer, struct mtk_fw_time,
						refresh);

	hrtimer_forward_now(timer, sync->interval);
	queue_work(sync->wq, &sync->work);
	return HRTIMER_RESTART;
}

int mtk_fw_time_init(struct mtk_fw_time *sync, void __iomem *dest,
		     void __iomem *pending, u32 mask, bool sspm)
{
	u32 rate = read_sysreg(cntfrq_el0);
	u64 cycles;

	if (!rate || !dest)
		return -EINVAL;
	sync->wq = alloc_ordered_workqueue(sspm ? "sspm-ts" : "mcupm-ts",
					    WQ_MEM_RECLAIM);
	if (!sync->wq)
		return -ENOMEM;
	spin_lock_init(&sync->lock);
	INIT_WORK(&sync->work, timesync_ws);
	sync->dest = dest;
	sync->pending = pending;
	sync->mask = mask;
	sync->cc.read = timesync_tick_read;
	sync->cc.mask = CLOCKSOURCE_MASK(56);
	clocks_calc_mult_shift(&sync->cc.mult, &sync->cc.shift, rate,
			       NSEC_PER_SEC, 3600);
	if (sspm) {
		sync->interval = ns_to_ktime(4000000000000ULL);
	} else {
		cycles = min_t(u64, div_u64(U64_MAX, sync->cc.mult),
			       sync->cc.mask);
		sync->interval = ns_to_ktime(((cycles * sync->cc.mult)
					     >> sync->cc.shift) >> 1);
	}
	timecounter_init(&sync->tc, &sync->cc, sched_clock());
	hrtimer_init(&sync->refresh, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	sync->refresh.function = timesync_refresh;
	hrtimer_start(&sync->refresh, sync->interval, HRTIMER_MODE_REL);
	timesync_sync_base(sync, false);
	smp_store_release(&sync->ready, true);
	return 0;
}

void mtk_fw_time_suspend(struct mtk_fw_time *sync)
{
	if (!smp_load_acquire(&sync->ready))
		return;
	hrtimer_cancel(&sync->refresh);
	cancel_work_sync(&sync->work);
	timesync_sync_base(sync, true);
}

void mtk_fw_time_resume(struct mtk_fw_time *sync)
{
	if (!smp_load_acquire(&sync->ready))
		return;
	timecounter_init(&sync->tc, &sync->cc, sched_clock());
	hrtimer_start(&sync->refresh, sync->interval, HRTIMER_MODE_REL);
	timesync_sync_base(sync, false);
}
