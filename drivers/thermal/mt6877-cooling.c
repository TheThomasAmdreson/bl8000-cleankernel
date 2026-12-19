// SPDX-License-Identifier: GPL-2.0
/*
 * CPU cooling clients bound by the BL8000 mtktscpu zone.
 * This profile does not bind the GPU, VPU or MDLA drivers. Follow the
 * mtk_gpu_power == NULL and Num_of_GPU_OPP == 0 branches of the Image.
 */
#include <linux/device.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/soc/mediatek/mt6877-cpufreq.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>

#include "mt6877-cooling.h"

#define ATM_TARGET_MC		75000
#define ATM_EXIT_DELTA_MC	10000
#define ATM_CPU_MIN_MW		300
#define ATM_CPU_MAX_MW		3960
#define ATM_GPU_MIN_MW		800
#define ATM_TOTAL_MIN_MW	(ATM_CPU_MIN_MW + ATM_GPU_MIN_MW)
/* +0x7909dc returns zero without GPU data, +0xa49000 adds one. */
#define ATM_TOTAL_MAX_MW	(ATM_CPU_MAX_MW + 1)

enum mt6877_cooler_id {
	DTM_CPU00,
	DTM_CPU03,
	ATM_CPU0,
	CPU_COOLERS,
};

struct mt6877_cooling;

struct mt6877_cooler {
	struct mt6877_cooling *owner;
	struct thermal_cooling_device *cdev;
	enum mt6877_cooler_id id;
	int trip;
	bool active;
};

struct mt6877_cooling {
	struct device *dev;
	struct thermal_zone_device *zone;
	struct mt6877_cooler cooler[CPU_COOLERS];
	struct mutex lock;
	struct delayed_work work;
	bool running;
	bool triggered;
	int previous;
	int total;
	int applied;
	unsigned int delay_ms;
};

/* atm_loop +0xa4b12c. The initial interval is 13 ticks at HZ=250. */
static unsigned int mt6877_atm_delay(int temp)
{
	if (temp >= 55000)
		return 5;
	if (temp >= 45000)
		return 50;
	if (temp >= 40000)
		return 100;
	return 200;
}

/* phpb_calc_total +0xa48a20, default tscpu_atm=3 and ctm_on=0.
 * A negative temperature slope term is doubled after signed division.
 */
static int mt6877_atm_delta(const struct mt6877_sample *sample, int previous)
{
	bool gpu_hotter = sample->gpu > sample->cpu;
	int error = ATM_TARGET_MC - sample->hottest;
	int slope = previous - sample->hottest;
	int p, d;

	if (abs(error) <= 1000 && abs(slope) <= 2000)
		return 0;
	p = error / (error > 0 || !gpu_hotter ? 10 : 80);
	d = slope / (gpu_hotter ? 80 : 50);
	if (d < 0)
		d *= 2;
	return (p + d) / 4;
}

/* +0xa47b20 and +0xa481e4. The trip enables the loop. Its temperature
 * target and exit hysteresis are separate parameters.
 */
static int mt6877_adaptive_power(struct mt6877_cooling *cooling,
				  const struct mt6877_sample *sample)
{
	int cpu_mw, delta;

	if (!cooling->cooler[ATM_CPU0].active &&
	    sample->hottest <= ATM_TARGET_MC) {
		cooling->triggered = false;
		cooling->total = 0;
		return INT_MAX;
	}
	if (!cooling->triggered) {
		cpu_mw = mt6877_cpu_current_power();
		if (cpu_mw < 0)
			return cpu_mw;
		cooling->total = max(cpu_mw + 1, ATM_CPU_MIN_MW) + ATM_GPU_MIN_MW;
		cooling->triggered = true;
	}
	delta = mt6877_atm_delta(sample, cooling->previous);
	if (delta)
		cooling->total = clamp(cooling->total + delta,
				       ATM_TOTAL_MIN_MW, ATM_TOTAL_MAX_MW);

	if (cooling->total <= ATM_TOTAL_MIN_MW)
		return ATM_CPU_MIN_MW;
	if (cooling->total >= ATM_TOTAL_MAX_MW)
		return ATM_CPU_MAX_MW;
	/* +0xa484ac sets the GPU allocation to zero without its table. */
	return min(cooling->total, ATM_CPU_MAX_MW);
}

/* dtm_cpu_set_cur_state +0xa4b250 takes the first active step among
 * cpu00..cpu33. Only 00 and 03 have bindings in this zone.
 */
static int mt6877_static_power(struct mt6877_cooling *cooling)
{
	if (cooling->cooler[DTM_CPU00].active)
		return 700;
	if (cooling->cooler[DTM_CPU03].active)
		return 700 + 3 * 100;
	return INT_MAX;
}

static void mt6877_thermal_work(struct work_struct *work)
{
	struct mt6877_cooling *cooling = container_of(to_delayed_work(work),
						      struct mt6877_cooling, work);
	struct mt6877_sample sample;
	int ret, budget;

	ret = mt6877_lvts_sample(cooling->zone->devdata, &sample);
	mutex_lock(&cooling->lock);
	if (!cooling->running)
		goto out;
	budget = mt6877_static_power(cooling);
	if (!ret) {
		int adaptive;

		cooling->delay_ms = mt6877_atm_delay(sample.hottest);
		adaptive = mt6877_adaptive_power(cooling, &sample);
		cooling->previous = sample.hottest;
		if (adaptive < 0)
			ret = adaptive;
		else
			budget = min(adaptive, budget);
	}
	/* A confirmed DTM trip does not depend on a second ATM sample.
	 * Never relax a previous ceiling on an incomplete reading.
	 */
	if (ret && budget >= cooling->applied)
		goto report;
	/* apthermolmt_set_cpu_power_limit +0xa2ab78 maps INT_MAX to 0. */
	ret = mt6877_cpu_thermal_limit(budget == INT_MAX ? 0 : budget);
	if (!ret)
		cooling->applied = budget;
report:
	if (ret && ret != -EAGAIN)
		dev_warn_ratelimited(cooling->dev, "CPU power budget failed (%d)\n",
				     ret);
	queue_delayed_work(system_freezable_wq, &cooling->work,
			   msecs_to_jiffies(cooling->delay_ms));
out:
	mutex_unlock(&cooling->lock);
}

static int mt6877_cooler_max(struct thermal_cooling_device *cdev,
			     unsigned long *state)
{
	*state = 1;
	return 0;
}

static int mt6877_cooler_get(struct thermal_cooling_device *cdev,
			     unsigned long *state)
{
	struct mt6877_cooler *cooler = cdev->devdata;

	*state = READ_ONCE(cooler->active);
	return 0;
}

static int mt6877_cooler_set(struct thermal_cooling_device *cdev,
			     unsigned long state)
{
	struct mt6877_cooler *cooler = cdev->devdata;
	struct mt6877_cooling *cooling = cooler->owner;
	int temp = READ_ONCE(cooling->zone->temperature);

	if (state > 1)
		return -EINVAL;
	if (temp == THERMAL_TEMP_INVALID)
		return -EAGAIN;
	/* Do not allow a direct cur_state write to override the zone. */
	if (state != (temp >= cooler->trip))
		return -EPERM;

	mutex_lock(&cooling->lock);
	if (cooler->id == ATM_CPU0 && !state && cooler->active &&
	    cooler->trip - temp < ATM_EXIT_DELTA_MC)
		goto out;
	if (state != cooler->active) {
		WRITE_ONCE(cooler->active, !!state);
		if (cooling->running)
			mod_delayed_work(system_freezable_wq, &cooling->work, 0);
	}
out:
	mutex_unlock(&cooling->lock);
	return 0;
}

static const struct thermal_cooling_device_ops mt6877_cooler_ops = {
	.get_max_state = mt6877_cooler_max,
	.get_cur_state = mt6877_cooler_get,
	.set_cur_state = mt6877_cooler_set,
};

static void mt6877_cooling_release(void *data)
{
	struct mt6877_cooling *cooling = data;
	unsigned int i;

	mutex_lock(&cooling->lock);
	cooling->running = false;
	mutex_unlock(&cooling->lock);
	cancel_delayed_work_sync(&cooling->work);
	for (i = 0; i < CPU_COOLERS; i++)
		if (cooling->cooler[i].cdev)
			thermal_cooling_device_unregister(cooling->cooler[i].cdev);
}

int mt6877_cooling_init(struct device *dev, struct thermal_zone_device *zone,
			const char * const *names, const int *trips)
{
	static const enum mt6877_cooler_id order[] = {
		ATM_CPU0, DTM_CPU00, DTM_CPU03,
	};
	struct mt6877_cooling *cooling;
	struct thermal_cooling_device *cdev;
	struct mt6877_cooler *cooler;
	unsigned int i, trip, bound = 0;
	int ret;

	cooling = devm_kzalloc(dev, sizeof(*cooling), GFP_KERNEL);
	if (!cooling)
		return -ENOMEM;
	cooling->dev = dev;
	cooling->zone = zone;
	cooling->delay_ms = 50;
	cooling->applied = INT_MAX;
	mutex_init(&cooling->lock);
	INIT_DELAYED_WORK(&cooling->work, mt6877_thermal_work);

	for (i = 0; i < ARRAY_SIZE(order); i++) {
		cooler = &cooling->cooler[order[i]];
		cooler->owner = cooling;
		cooler->id = order[i];
		trip = order[i] + 1;
		cooler->trip = trips[trip];
		cdev = thermal_cooling_device_register(names[trip], cooler,
						       &mt6877_cooler_ops);
		ret = PTR_ERR_OR_ZERO(cdev);
		if (!ret && !get_thermal_instance(zone, cdev, trip)) {
			thermal_cooling_device_unregister(cdev);
			ret = -ENODEV;
		}
		if (ret) {
			dev_err(dev, "cannot bind %s to trip %u (%d)\n",
				names[trip], trip, ret);
			continue;
		}
		bound++;
		cooler->cdev = cdev;
	}
	if (!bound)
		return -ENODEV;
	ret = devm_add_action_or_reset(dev, mt6877_cooling_release, cooling);
	if (ret)
		return ret;
	mutex_lock(&cooling->lock);
	cooling->running = true;
	queue_delayed_work(system_freezable_wq, &cooling->work,
			   msecs_to_jiffies(cooling->delay_ms));
	mutex_unlock(&cooling->lock);
	return 0;
}
