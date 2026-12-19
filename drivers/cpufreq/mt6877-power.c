// SPDX-License-Identifier: GPL-2.0
/*
 * CPU part of the BL8000 PPM thermal policy. UPower uses the original
 * voltage tables here (no EEM provider). CPUFreq publishes the ceilings
 * before the separate HOTPLUG client is notified.
 */
#include <linux/cpu.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/soc/mediatek/mt6877-cpufreq.h>
#include <linux/soc/mediatek/mt6877-devinfo.h>

#include "mt6877-power.h"
#include "mt6877-power-data.h"

#define LEAKAGE_WORD	(0x218 / 4)
#define LAST_OPP	15

struct mt6877_cobra_entry {
	u16 capacity;
	u16 mw;
};

static const unsigned int cluster_size[] = { 6, 2 };
static struct mt6877_cobra_entry cobra[8][LAST_OPP + 1];
static DEFINE_MUTEX(power_lock);
static bool cobra_ready;
static unsigned int last_budget;
static unsigned int last_online[2];
/* Core_limit +0x1dcd4d0, updated by ppm_cobra_update_core_limit. */
static unsigned int core_limit[2] = { 6, 2 };
static mt6877_hotplug_fn hotplug_client;
static bool hotplug_active;

/* mt_ppm_register_client(1, ...) at +0x89d164. Only the built-in
 * cpuhp-ppm client can register, after its CPUHP hooks are ready.
 */
void mt6877_ppm_register_hotplug(mt6877_hotplug_fn notify)
{
	mutex_lock(&power_lock);
	hotplug_client = notify;
	mutex_unlock(&power_lock);
}

static int mt6877_interpolate(int left, int right, int point, int a, int b)
{
	if (left == right)
		return (a + b) / 2;
	return a + div_s64((s64)(b - a) * (point - left), right - left);
}

/* +0x8752cc, +0x874c0c. Scale each corner at 900 mV, 30 C by the
 * number of CPUs. Interpolate the 45 C row before voltage interpolation.
 */
static void mt6877_leakage_row(unsigned int id, u8 code, int row[14])
{
	const struct mt6877_leakage *corners = leakage[id];
	int target = code ? leakage_codes[code] * 900 / 1000 : 0;
	int ref[3], high, low, j;

	for (j = 0; j < 3; j++)
		ref[j] = (corners[j].reference * cluster_size[id]) >> 10;

	if (!target) {
		/* +0x874c94 selects the middle corner on empty calibration. */
		high = low = 1;
	} else {
		for (low = 0; low < 2 && target < ref[low]; low++)
			;
		high = low && target > ref[low] ? low - 1 : low;
	}
	for (j = 0; j < 14; j++)
		row[j] = mt6877_interpolate(ref[high], ref[low], target,
					     corners[high].row[j],
					     corners[low].row[j]);
}

/* +0x87560c rounds the lookup down by 10 bits. +0x1be1bdc then
 * represents the result in microwatts in UPower's degree slot 4.
 */
static unsigned int mt6877_leakage_uw(const int row[14], unsigned int mv)
{
	unsigned int i;
	int a;

	mv = clamp(mv, 550U, 1200U);
	i = (mv - 550) / 50;
	a = row[i];
	if (i < 13 && mv % 50)
		a = mt6877_interpolate(0, 50, mv % 50, a, row[i + 1]);
	return (a >> 10) * 1000;
}

/* Image +0x891380. Rows 0..5 describe 1..6 A55s, rows 6..7 1..2
 * A76s. Both additional cluster banks have zero power in all four sets.
 */
static int mt6877_build_cobra(unsigned int level)
{
	unsigned int id, n, i, uw;
	struct mt6877_cobra_entry *entry;
	const struct mt6877_cpu_power *p;
	int row[14];
	u32 word;

	if (level >= ARRAY_SIZE(cpu_power) || devinfo_get_size() <= LEAKAGE_WORD)
		return -ENODATA;
	word = get_devinfo_with_index(LEAKAGE_WORD);
	for (id = 0; id < 2; id++) {
		mt6877_leakage_row(id, word >> (id ? 24 : 16), row);
		for (i = 0; i <= LAST_OPP; i++) {
			p = &cpu_power[level][id][i];
			uw = p->dyn_uw + mt6877_leakage_uw(row, p->mv);
			for (n = 1; n <= cluster_size[id]; n++) {
				entry = &cobra[id * 6 + n - 1][i];
				entry->capacity = p->capacity * n;
				entry->mw = uw * n / 1000;
			}
		}
	}
	cobra_ready = true;
	return 0;
}

static int mt6877_sample_power(struct mt6877_cpu_status *status)
{
	unsigned int id, n, i, mw = 0;
	int ret = mt6877_cpu_status(status);

	if (ret)
		return ret;
	if (!cobra_ready) {
		ret = mt6877_build_cobra(status->level);
		if (ret)
			return ret;
	}

	for (id = 0; id < 2; id++) {
		n = status->online[id];
		i = status->index[id];
		if (n > cluster_size[id] || i > LAST_OPP)
			return -EINVAL;
		if (n)
			mw += cobra[id * 6 + n - 1][i].mw;
	}
	return mw ? mw : -EAGAIN;
}

int mt6877_cpu_current_power(void)
{
	struct mt6877_cpu_status status;
	int mw;

	cpus_read_lock();
	mutex_lock(&power_lock);
	mw = mt6877_sample_power(&status);
	mutex_unlock(&power_lock);
	cpus_read_unlock();
	return mw;
}

/* +0x890dc8 and +0x891140. At the bottom OPP the next step represents
 * one fewer core. Its efficiency multiplier is 1000 rather than 100.
 */
static int mt6877_delta(unsigned int id, unsigned int n, unsigned int i,
			 int *eff)
{
	const struct mt6877_cobra_entry *a = &cobra[id * 6 + n - 1][i];
	const struct mt6877_cobra_entry *b = NULL;
	int power, capacity;

	if (i < LAST_OPP)
		b = a + 1;
	else if (n > 1)
		b = &cobra[id * 6 + n - 2][i];

	power = a->mw - (b ? b->mw : 0);
	capacity = a->capacity - (b ? b->capacity : 0);
	*eff = power > 0 ? (s16)(capacity * (i == LAST_OPP ? 1000 : 100) /
				  power) : 0;
	return power;
}

/* +0x8902dc. The default is_perf_fist flag is zero. When there is room
 * to increase frequency, choose the most efficient affordable step,
 * preferring the little cluster for an equal return.
 */
static void mt6877_raise_opp(unsigned int n[2], unsigned int idx[2],
			     unsigned int cores[2], int spare)
{
	int best, best_score, best_cost, cost, score, id;

	for (;;) {
		if (!idx[0] && !n[1]) {
			cost = cobra[6][LAST_OPP].mw;
			if (cost <= spare) {
				n[1] = 1;
				idx[1] = LAST_OPP;
				spare -= cost;
			}
		}
		best = -1;
		best_score = 0;
		best_cost = 0;
		for (id = 1; id >= 0; id--) {
			if (!n[id] || !idx[id])
				continue;
			cost = mt6877_delta(id, n[id], idx[id] - 1, &score);
			if (cost > spare || score < best_score)
				continue;
			best = id;
			best_score = score;
			best_cost = cost;
		}
		if (best < 0)
			break;
		idx[best]--;
		spare -= best_cost;
	}

	/* +0x890574, +0x8906e4, +0x890ce8. Core_limit is separate from
	 * the working counts above. With the little cluster at OPP0,
	 * restore little cores first, charging each at OPP15.
	 */
	if (idx[0])
		return;
	for (id = 0; id < 2; id++) {
		while (cores[id] < cluster_size[id]) {
			cost = mt6877_delta(id, cores[id] + 1, LAST_OPP, &score);
			if (cost > spare)
				break;
			cores[id]++;
			spare -= cost;
		}
	}
}

/* +0x8907e8. Shed the least efficient step first. At equal scores the
 * big cluster goes first. +0x89096c allows zero big CPUs, while
 * +0x8909a4 keeps the last little CPU.
 */
static void mt6877_lower_opp(unsigned int n[2], unsigned int idx[2],
			     unsigned int cores[2], int spare)
{
	int best, best_score, best_cost, cost, score, id;

	while (spare < 0) {
		best = -1;
		best_score = 10000;
		best_cost = 0;
		for (id = 1; id >= 0; id--) {
			if (!n[id])
				continue;
			cost = mt6877_delta(id, n[id], idx[id], &score);
			if (!id && score >= best_score)
				continue;
			best = id;
			best_score = score;
			best_cost = cost;
		}
		if (best < 0)
			return;
		if (idx[best] < LAST_OPP) {
			idx[best]++;
		} else if (best || n[best] > 1) {
			n[best]--;
			cores[best] = min(cores[best], n[best]);
		} else {
			return;
		}
		spare += best_cost;
	}
}

int mt6877_cpu_thermal_limit(unsigned int budget)
{
	struct mt6877_cpu_status status;
	unsigned int n[2], idx[2] = {};
	unsigned int cores[2] = { cluster_size[0], cluster_size[1] };
	int mw, maximum, ret = 0;
	unsigned int id;
	bool hotplug;

	/* A cluster coming online changes both the table row and its cost.
	 * Never apply limits computed for an already obsolete online mask.
	 */
	cpus_read_lock();
	mutex_lock(&power_lock);
	if (!budget && !last_budget)
		goto out;
	mw = mt6877_sample_power(&status);
	if (mw < 0) {
		ret = mw;
		goto out;
	}
	hotplug = hotplug_client && READ_ONCE(system_state) == SYSTEM_RUNNING;
	if (hotplug == hotplug_active && budget == last_budget &&
	    last_online[0] == status.online[0] &&
	    last_online[1] == status.online[1])
		goto out;

	maximum = cobra[5][0].mw + cobra[7][0].mw;
	if (budget && budget < maximum) {
		for (id = 0; id < 2; id++) {
			/* Keep charging for CPUs still online while a request
			 * is in flight or an offline operation failed.
			 */
			cores[id] = core_limit[id];
			n[id] = status.online[id];
			idx[id] = n[id] ? status.index[id] : LAST_OPP;
		}
		if (budget >= mw)
			mt6877_raise_opp(n, idx, cores, (int)budget - mw);
		else
			mt6877_lower_opp(n, idx, cores, (int)budget - mw);

		/* Do not release the floor of a departing cluster merely
		 * because a new ATM sample arrived before CPUHP completed.
		 */
		for (id = 0; id < 2; id++)
			if (!cores[id] || cores[id] < status.online[id])
				idx[id] = LAST_OPP;

		if (!hotplug && (n[0] < status.online[0] ||
				 n[1] < status.online[1]))
			pr_warn_ratelimited("mt-cpufreq: %u mW would require fewer active CPUs\n",
					    budget);
	}
	ret = mt6877_cpu_apply_limits(idx);
	if (!ret) {
		/* mt_ppm_main +0x8872bc..+0x887358 sets the first N bits in
		 * each cluster. The factory exclusive mask is initially zero.
		 */
		if (hotplug && (cores[0] != core_limit[0] ||
				cores[1] != core_limit[1])) {
			unsigned int mask = (BIT(cores[0]) - 1) |
					    ((BIT(cores[1]) - 1) << 6);

			core_limit[0] = cores[0];
			core_limit[1] = cores[1];
			hotplug_client(mask);
		}
		hotplug_active = hotplug;
		last_budget = budget;
		last_online[0] = status.online[0];
		last_online[1] = status.online[1];
	}
out:
	mutex_unlock(&power_lock);
	cpus_read_unlock();
	return ret;
}
