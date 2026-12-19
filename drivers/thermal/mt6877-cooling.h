/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MT6877_COOLING_H
#define __MT6877_COOLING_H

struct device;
struct mt6877_lvts;
struct thermal_zone_device;

struct mt6877_sample {
	int cpu;
	int gpu;
	int hottest;
};

#ifdef CONFIG_MTK_MT6877_CPU_COOLING
int mt6877_lvts_sample(struct mt6877_lvts *lvts, struct mt6877_sample *sample);
int mt6877_cooling_init(struct device *dev, struct thermal_zone_device *zone,
			const char * const *names, const int *trips);
#endif

#endif
