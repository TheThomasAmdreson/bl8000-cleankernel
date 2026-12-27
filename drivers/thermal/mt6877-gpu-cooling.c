// SPDX-License-Identifier: GPL-2.0
/*
 * MT6877 LVTS to BL8000 GPU session limits.
 * GPU leakage data derived from GPL-2.0 mtk_spower_data_mt6877.h.
 * Copyright (c) 2019 MediaTek Inc.
 */
#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/mfd/mt6359p-lbat.h>
#include <linux/soc/mediatek/mt6877-gpu.h>
#include <linux/spinlock.h>
#include <linux/timekeeping.h>

#include "mt6877-cooling.h"

/*
 * Image +1dc8708: GPU has three 14 x 22 curves and one instance.
 * Maxima over all three corners and 550..800 mV up to each temperature
 * row. All enabled OPPs are in 550..781.25 mV. Temperatures start at
 * 20 C in 5 C steps. Clamp below 20 C as +875684 does. Round up here
 * for the cap; the original scalar estimate uses >> 10 (+875698).
 */
static const u32 gpu_leakage_upper[] = {
	36950, 43863, 52070, 61811, 73375,
	87103, 103398, 122742, 145706, 172965,
	205324, 243737, 289336, 343467, 407724,
	484003, 574552, 682042, 809641, 961112,
	1140921, 1354369,
};

static DEFINE_SPINLOCK(limits_lock);
static struct bl8000_gpu_limits published;
static unsigned int epoch;

unsigned int mt6877_gpu_epoch(void)
{
	return READ_ONCE(epoch);
}

static void invalidate_locked(enum bl_gpu_thermal_reason reason)
{
	WRITE_ONCE(epoch, epoch + 1);
	published.sample_ns = 0;
	published.thermal_valid = false;
	published.inhibit = true;
	published.leakage_valid = false;
	published.leakage_mw = 0;
	published.thermal_reason = reason;
	if (reason == BL_TH_SLEEP || reason == BL_TH_UNAVAILABLE)
		published.lbat_known = false;
}

/* Also called by the LVTS stage-3 interrupt. No PMIC access or waiting. */
void mt6877_gpu_invalidate(enum bl_gpu_thermal_reason reason)
{
	unsigned long flags;

	spin_lock_irqsave(&limits_lock, flags);
	invalidate_locked(reason);
	spin_unlock_irqrestore(&limits_lock, flags);
	bl8000_gpu_limits_changed();
}

int bl8000_gpu_get_limits(struct bl8000_gpu_limits *out)
{
	unsigned long flags;
	u64 now;

	if (!out)
		return -EINVAL;
	spin_lock_irqsave(&limits_lock, flags);
	*out = published;
	spin_unlock_irqrestore(&limits_lock, flags);

	if (!out->thermal_valid || !out->sample_ns)
		return -EAGAIN;
	now = ktime_get_boot_ns();
	if (now < out->sample_ns || now - out->sample_ns > BL_GPU_MAX_AGE_NS) {
		out->thermal_valid = false;
		out->leakage_valid = false;
		out->inhibit = true;
		out->thermal_reason = BL_TH_STALE;
		return -ESTALE;
	}
	return 0;
}

static bool changed(const struct bl8000_gpu_limits *a,
		    const struct bl8000_gpu_limits *b)
{
	return a->inhibit != b->inhibit ||
	       a->thermal_valid != b->thermal_valid ||
	       a->thermal_reason != b->thermal_reason ||
	       a->thermal_mw != b->thermal_mw ||
	       a->leakage_mw != b->leakage_mw ||
	       a->leakage_valid != b->leakage_valid ||
	       (a->hottest_mc >= BL_GPU_TARGET_MC) !=
	       (b->hottest_mc >= BL_GPU_TARGET_MC);
}

void mt6877_gpu_publish(const struct mt6877_gpu_sample *s)
{
	struct bl8000_gpu_limits next = { .inhibit = true };
	unsigned long flags;
	bool notify;
	unsigned int row;

	next.cpu_error = s->cpu_error;
	next.cpu_mw = s->cpu_mw;
	next.thermal_mw = s->adaptive ? s->reserve_mw : 0;
	if (s->read_error || !s->at_ns) {
		next.thermal_reason = BL_TH_SENSOR;
	} else if (s->outside) {
		next.thermal_reason = BL_TH_RANGE;
	} else {
		next.sample_ns = s->at_ns;
		next.thermal_valid = true;
		next.gpu_mc = s->gpu;
		next.hottest_mc = s->hottest;
		if (s->gpu >= -20000 && s->gpu <= 125000) {
			row = DIV_ROUND_UP(max(s->gpu, 20000) - 20000, 5000);
			next.leakage_mw = DIV_ROUND_UP(gpu_leakage_upper[row],
						      1024);
			next.leakage_valid = true;
		}
		if (!s->bound)
			next.thermal_reason = BL_TH_UNBOUND;
		else if (s->shutdown)
			next.thermal_reason = BL_TH_CRITICAL;
		else if (s->cpu_error)
			next.thermal_reason = BL_TH_CPU_ERROR;
		else if (s->static_limit)
			next.thermal_reason = BL_TH_STATIC;
		else if (!next.leakage_valid || s->hottest > 125000)
			next.thermal_reason = BL_TH_RANGE;
		else if (s->adaptive && !s->enabled)
			next.thermal_reason = BL_TH_WARM_START;
		else {
			next.inhibit = false;
			next.thermal_reason = s->adaptive ? BL_TH_ADAPTIVE :
							      BL_TH_NORMAL;
		}
	}

	/* PBM needs DLPT, CPU/GPU leakage and modem transmit power. None
	 * of these can be replaced by the charger input limit. The primary
	 * LBAT event is independent of the FG_CUR battery OC interrupts.
	 * Without both event services a full battery clearance is unknown.
	 */
	spin_lock_irqsave(&limits_lock, flags);
	if (s->epoch != epoch) {
		spin_unlock_irqrestore(&limits_lock, flags);
		return;
	}
	next.lbat_known = published.lbat_known;
	next.lbat_level = published.lbat_level;
	next.low_battery = published.low_battery;
	notify = changed(&published, &next);
	published = next;
	spin_unlock_irqrestore(&limits_lock, flags);
	if (notify)
		bl8000_gpu_limits_changed();
}

#if IS_BUILTIN(CONFIG_MT635X_AUXADC)
static int gpu_low_battery(struct notifier_block *nb, unsigned long event,
			   void *unused)
{
	unsigned long flags;

	spin_lock_irqsave(&limits_lock, flags);
	published.lbat_known = event <= MT6359P_LBAT_LOW2;
	if (published.lbat_known) {
		published.lbat_level = event;
		/* +791040: the frequency cap applies only at primary level 2. */
		published.low_battery = event == MT6359P_LBAT_LOW2;
	}
	spin_unlock_irqrestore(&limits_lock, flags);
	bl8000_gpu_limits_changed();
	return NOTIFY_OK;
}

static struct notifier_block gpu_lbat_nb = {
	.notifier_call = gpu_low_battery,
};

static void gpu_lbat_remove(void *unused)
{
	mt6359p_lbat_unregister_notifier(&gpu_lbat_nb, false);
	mt6877_gpu_invalidate(BL_TH_UNAVAILABLE);
}

void mt6877_gpu_lbat_init(struct device *dev)
{
	int ret;

	ret = mt6359p_lbat_register_notifier(&gpu_lbat_nb, false);
	if (!ret)
		ret = devm_add_action_or_reset(dev, gpu_lbat_remove, NULL);
	if (ret)
		dev_warn(dev, "GPU primary LBAT events unavailable (%d)\n", ret);
}
#endif
