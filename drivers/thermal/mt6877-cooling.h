/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MT6877_COOLING_H
#define __MT6877_COOLING_H

struct device;
struct mt6877_lvts;
struct thermal_zone_device;

#ifdef CONFIG_BL8000_GPU_POWER
#include <linux/soc/mediatek/mt6877-gpu.h>

struct mt6877_gpu_sample {
	u64 at_ns;
	unsigned int epoch;
	int gpu;
	int hottest;
	int read_error;
	int cpu_error;
	u32 cpu_mw;
	u32 reserve_mw;
	bool outside;
	bool bound;
	bool shutdown;
	bool adaptive;
	bool static_limit;
	bool enabled;
};

unsigned int mt6877_gpu_epoch(void);
void mt6877_gpu_invalidate(enum bl_gpu_thermal_reason reason);
void mt6877_gpu_publish(const struct mt6877_gpu_sample *s);
#ifdef CONFIG_MT635X_AUXADC
void mt6877_gpu_lbat_init(struct device *dev);
#endif
#endif

struct mt6877_sample {
	int cpu;
	int gpu;
	int hottest;
#ifdef CONFIG_BL8000_GPU_POWER
	struct mt6877_gpu_sample limit;
#endif
};

#ifdef CONFIG_MTK_MT6877_CPU_COOLING
int mt6877_lvts_sample(struct mt6877_lvts *lvts, struct mt6877_sample *sample);
int mt6877_cooling_init(struct device *dev, struct thermal_zone_device *zone,
			const char * const *names, const int *trips);
#endif

#endif
