// SPDX-License-Identifier: GPL-2.0
/*
 * BL8000 MT6877 "mtk_menu". Reconstructed from Image +0xdaebf8..0xdaf304.
 * There are separate per-CPU predictions for idle with and without I/O.
 */
#include <linux/cpuidle.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/limits.h>
#include <linux/math64.h>
#include <linux/of.h>
#include <linux/percpu.h>
#include <linux/pm_qos.h>
#include <linux/sched/stat.h>
#include <linux/tick.h>

#define MTK_INTERVALS	8
#define MTK_BUCKETS	12
#define MTK_SCALE	1024U
#define MTK_DECAY	8U

struct mtk_menu_cpu {
	unsigned int last_state;
	bool update;
	bool got_tick;
	u32 timer_us;
	u32 predicted_us;
	unsigned int bucket;
	u32 factor[MTK_BUCKETS];
	u32 interval[MTK_INTERVALS];
	unsigned int next;
};

static DEFINE_PER_CPU(struct mtk_menu_cpu, mtk_menu);

static int mtk_menu_enable(struct cpuidle_driver *drv, struct cpuidle_device *dev)
{
	struct mtk_menu_cpu *data = &per_cpu(mtk_menu, dev->cpu);
	unsigned int i;

	memset(data, 0, sizeof(*data));
	for (i = 0; i < MTK_BUCKETS; i++)
		data->factor[i] = MTK_SCALE * MTK_DECAY;
	return 0;
}

static void mtk_menu_reflect(struct cpuidle_device *dev, int index)
{
	struct mtk_menu_cpu *data = this_cpu_ptr(&mtk_menu);

	data->last_state = index;
	data->update = true;
	data->got_tick = tick_nohz_idle_got_tick();
}

static void mtk_menu_update(struct mtk_menu_cpu *data,
			    struct cpuidle_driver *drv,
			    struct cpuidle_device *dev)
{
	u32 latency = drv->states[data->last_state].exit_latency;
	u32 us = dev->last_residency;
	u32 *factor = &data->factor[data->bucket];

	if (data->got_tick && data->timer_us > TICK_USEC)
		us = 45000;
	else if (us > latency * 2)
		us -= latency;
	else
		us /= 2;

	us = min(us, data->timer_us);
	*factor -= *factor / MTK_DECAY;
	if (data->timer_us && us < 50000)
		*factor += us * MTK_SCALE / data->timer_us;
	else
		*factor += MTK_SCALE;
	data->interval[data->next] = us;
	data->next = (data->next + 1) % MTK_INTERVALS;
	data->update = false;
}

static unsigned int mtk_menu_bucket(u32 timer_us, unsigned long waiters)
{
	unsigned int base = waiters ? 6 : 0;

	if (timer_us < 10)
		return base;
	if (timer_us < 100)
		return base + 1;
	if (timer_us < 1000)
		return base + 2;
	if (timer_us < 10000)
		return base + 3;
	if (timer_us < 100000)
		return base + 4;
	return base + 5;
}

/* +0xdaee4c..+0xdaf05c. Reject a long outlier and repeat while at
 * least seven intervals remain. The factory comparisons are unsigned.
 */
static u32 mtk_menu_interval(const struct mtk_menu_cpu *data)
{
	u32 ceiling = U32_MAX;
	unsigned int i;

	for (;;) {
		u64 sum = 0, variance = 0;
		u32 largest = 0, count = 0, mean;

		for (i = 0; i < MTK_INTERVALS; i++) {
			u32 sample = data->interval[i];

			if (sample > ceiling)
				continue;
			sum += sample;
			largest = max(largest, sample);
			count++;
		}
		if (!count)
			return U32_MAX;
		mean = div_u64(sum, count);
		for (i = 0; i < MTK_INTERVALS; i++) {
			u32 sample = data->interval[i];
			u64 delta;

			if (sample > ceiling)
				continue;
			delta = (u64)sample - mean;
			variance += delta * delta;
		}
		variance = div_u64(variance, count);
		if (variance <= 400 ||
		    (count >= 6 && variance <= U64_MAX / 36 &&
		     (u64)mean * mean > 36 * variance))
			return mean;
		if (count < 7 || !largest)
			return U32_MAX;
		ceiling = largest - 1;
	}
}

static bool mtk_menu_disabled(struct cpuidle_driver *drv,
			      struct cpuidle_device *dev, int index)
{
	return drv->states[index].disabled || dev->states_usage[index].disable;
}

static int mtk_menu_select(struct cpuidle_driver *drv,
			   struct cpuidle_device *dev, bool *stop_tick)
{
	struct mtk_menu_cpu *data = this_cpu_ptr(&mtk_menu);
	u32 latency = pm_qos_request(PM_QOS_CPU_DMA_LATENCY);
	unsigned long waiters, load;
	ktime_t delta;
	u32 next_us, predicted;
	u64 scaled;
	int i, best = -1;

	if (data->update)
		mtk_menu_update(data, drv, dev);
	if (!latency) {
		*stop_tick = false;
		return 0;
	}

	data->timer_us = ktime_to_us(tick_nohz_get_sleep_length(&delta));
	next_us = ktime_to_us(delta);
	get_iowait_load(&waiters, &load);
	data->bucket = mtk_menu_bucket(data->timer_us, waiters);
	scaled = (u64)data->factor[data->bucket] * data->timer_us;
	predicted = DIV_ROUND_CLOSEST_ULL(scaled, MTK_SCALE * MTK_DECAY);
	/* Both optional all-CPU and screen-off hints return zero in Image. */
	predicted = min(predicted, data->timer_us);
	predicted = min(predicted, mtk_menu_interval(data));

	i = 0;
	if ((drv->states[0].flags & CPUIDLE_FLAG_POLLING) &&
	    drv->state_count > 1 &&
	    data->timer_us > max(20U, drv->states[1].target_residency) &&
	    latency > drv->states[1].exit_latency &&
	    !mtk_menu_disabled(drv, dev, 1))
		i = 1;

	if (tick_nohz_tick_stopped()) {
		if (predicted < TICK_USEC)
			predicted = min_t(u32, next_us, TICK_USEC);
	} else {
		u32 divisor = 1 + (u32)waiters * 10;

		latency = min(latency, predicted / divisor);
	}
	data->predicted_us = predicted;

	for (; i < drv->state_count; i++) {
		struct cpuidle_state *state = &drv->states[i];

		if (mtk_menu_disabled(drv, dev, i))
			continue;
		if (best < 0)
			best = i;
		if (state->target_residency > predicted)
			break;
		if (state->exit_latency > latency) {
			predicted = drv->states[best].target_residency;
			break;
		}
		best = i;
	}
	if (best < 0)
		best = 0;
	if (predicted < TICK_USEC ||
	    (drv->states[best].flags & CPUIDLE_FLAG_POLLING)) {
		*stop_tick = false;
		if (!tick_nohz_tick_stopped() &&
		    drv->states[best].target_residency > next_us) {
			for (i = best - 1; i >= 0; i--) {
				if (mtk_menu_disabled(drv, dev, i))
					continue;
				best = i;
				if (drv->states[i].target_residency <= next_us)
					break;
			}
		}
	}
	data->last_state = best;
	return best;
}

static struct cpuidle_governor mtk_menu_governor = {
	.name = "mtk_menu",
	.rating = 100,
	.enable = mtk_menu_enable,
	.select = mtk_menu_select,
	.reflect = mtk_menu_reflect,
};

static int __init mtk_menu_init(void)
{
	if (!of_machine_is_compatible("mediatek,MT6877"))
		return 0;
	return cpuidle_register_governor(&mtk_menu_governor);
}
postcore_initcall(mtk_menu_init);
