// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2021 MediaTek Inc.
 * BL8000 adaptation of MT6877 gpufreq v1 and the GED load-step policy.
 * The board owner's cooling and battery limits have unconditional priority.
 */

#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/timekeeping.h>
#include <linux/soc/mediatek/mt6877-devinfo.h>

#include "bl-gpu.h"
#include "opp.h"

static bool bl_table_valid(const struct bl_gpu_opp *table)
{
	unsigned int i;

	if (table[BL_GPU_FLOOR_IDX].khz != BL_GPU_FLOOR_KHZ)
		return false;
	for (i = 0; i < BL_GPU_MAX_OPPS; i++) {
		const struct bl_gpu_opp *p = table + i;

		if (p->divider != 2 || p->khz > 950000 ||
		    p->khz < BL_GPU_FLOOR_KHZ || p->khz % 100 ||
		    p->core_uv < 550000 || p->core_uv > 781250 ||
		    p->core_uv % 6250 || p->sram_uv % 6250 ||
		    p->sram_uv != max(750000U, p->core_uv) ||
		    p->sram_uv - p->core_uv > 200000)
			return false;
		if (i && (p->khz >= p[-1].khz ||
			  p->core_uv > p[-1].core_uv ||
			  p[-1].sram_uv - p->core_uv > 200000))
			return false;
	}
	return true;
}

int bl_gpu_policy_init(struct bl_gpu_policy *policy)
{
	struct bl_gpu_policy next = { };
	u32 seg, bin;

	/* A refused new start must not publish the previous table. */
	*policy = next;
	BUILD_BUG_ON(ARRAY_SIZE(bl_table_1) != BL_GPU_MAX_OPPS);
	BUILD_BUG_ON(ARRAY_SIZE(bl_table_2) != BL_GPU_MAX_OPPS);
	BUILD_BUG_ON(ARRAY_SIZE(bl_table_3) != BL_GPU_MAX_OPPS);
	if (!devinfo_ready() || devinfo_get_size() <= 183)
		return -ENODATA;

	/* +792420..+792450, +792464..+7924fc. Keep raw fields private. */
	bin = get_devinfo_with_index(183);
	seg = get_devinfo_with_index(7);
	if (bin == ~0U || seg == ~0U)
		return -ENODATA;
	switch (seg & 0xff) {
	case 1:
		next.top = 4;
		break;
	case 2:
	case 3:
	case 4:
		next.top = 0;
		break;
	default:
		return -ENODEV;
	}
	switch ((bin >> 14) & 3) {
	case 0:
	case 3:
		/* The fourth encoding is explicit, not a fourth pointer.
		 * +792428..+792444 selects +1da3fb0 directly. The optional
		 * debug branch at +792bcc rejoins at +79243c (+792be8).
		 */
		next.opp = bl_table_1;
		next.table_id = 1;
		break;
	case 1:
		next.opp = bl_table_3;
		next.table_id = 3;
		break;
	case 2:
		next.opp = bl_table_2;
		next.table_id = 2;
		break;
	default:
		return -ENODEV;
	}
	if (!bl_table_valid(next.opp))
		return -EINVAL;
	*policy = next;
	return 0;
}

/* Match the Image's integer percentages before multiplication. */
u32 bl_gpu_dynamic_mw(const struct bl_gpu_opp *opp)
{
	u32 f = opp->khz * 100 / 950000;
	u32 v = opp->core_uv * 100 / 781250;

	return 1223 * f * v * v / 1000000;
}

int bl_gpu_limit(struct bl_gpu_policy *policy, bool dynamic, unsigned int *cap)
{
	struct bl8000_gpu_limits l = { };
	u64 now;
	u32 budget = U32_MAX;
	unsigned int i;
	int ret;

	ret = bl8000_gpu_get_limits(&l);
	if (ret)
		return ret;
	now = ktime_get_boot_ns();
	if (!l.thermal_valid || !l.sample_ns || l.sample_ns > now ||
	    now - l.sample_ns > BL_GPU_MAX_AGE_NS)
		return -ESTALE;
	if (l.inhibit)
		return -ESHUTDOWN;
	if (l.gpu_mc < -20000 || l.gpu_mc > 125000 ||
	    l.hottest_mc < l.gpu_mc || l.hottest_mc > 125000)
		return -ERANGE;
	if (l.thermal_mw)
		budget = l.thermal_mw;
	if (l.pbm_mw) {
		if (!l.pbm_valid)
			return -ENODATA;
		budget = min(l.pbm_mw, budget);
	}
	if (budget != U32_MAX && (!l.leakage_valid || !l.leakage_mw))
		return -ENODATA;
	if (!l.pbm_valid || !l.leakage_valid || !l.leakage_mw ||
	    !l.battery_valid || l.hottest_mc >= BL_GPU_TARGET_MC)
		dynamic = false;
	for (i = dynamic ? max(policy->top, policy->rail_top) : BL_GPU_FLOOR_IDX;
	     i < BL_GPU_MAX_OPPS; i++) {
		const struct bl_gpu_opp *p = &policy->opp[i];

		if ((l.low_battery || l.battery_oc) &&
		    p->khz > BL_GPU_BATT_CAP_KHZ)
			continue;
		if (budget != U32_MAX && (budget <= l.leakage_mw ||
		    bl_gpu_dynamic_mw(p) > budget - l.leakage_mw))
			continue;
		*cap = i;
		WRITE_ONCE(policy->valid_until, l.sample_ns + BL_GPU_MAX_AGE_NS);
		return 0;
	}
	return -ENOSPC;
}

/* Timer-based branch at +79bb10, +79bb54, +79bb60, +79bbac,
 * +79bc44 and +79be3c. The Android vsync/frame policy is not used.
 */
int bl_gpu_next(struct bl_gpu_policy *policy, int old, int load, int cap)
{
	int next = old;
	int prev = policy->prev_util;

	if (load < 0 || load > 100)
		return BL_GPU_FLOOR_IDX;
	if (load >= 99)
		next = 0;
	else if (load <= 1)
		next = BL_GPU_FLOOR_IDX;
	else if (load >= 85)
		next -= 2;
	else if (load <= 30)
		next += 2;
	else if (load >= 70)
		next--;
	else if (load <= 50)
		next++;
	if (next < old && prev * 17 / 10 < load)
		next--;
	else if (next > old && load * 17 / 10 < prev)
		next++;
	policy->prev_util = load;
	return clamp(next, cap, BL_GPU_FLOOR_IDX);
}
