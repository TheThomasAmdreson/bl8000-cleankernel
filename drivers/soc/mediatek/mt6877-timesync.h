/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MT6877_TIMESYNC_H
#define __MT6877_TIMESYNC_H

#include <linux/hrtimer.h>
#include <linux/io.h>
#include <linux/spinlock.h>
#include <linux/timecounter.h>
#include <linux/workqueue.h>

struct mtk_fw_time {
	struct cyclecounter cc;
	struct timecounter tc;
	struct hrtimer refresh;
	struct workqueue_struct *wq;
	struct work_struct work;
	spinlock_t lock;
	void __iomem *dest;
	void __iomem *pending;
	ktime_t interval;
	u32 mask;
	u8 version;
	bool ready;
};

int mtk_fw_time_init(struct mtk_fw_time *sync, void __iomem *dest,
		     void __iomem *pending, u32 mask, bool sspm);
void mtk_fw_time_suspend(struct mtk_fw_time *sync);
void mtk_fw_time_resume(struct mtk_fw_time *sync);

#endif
