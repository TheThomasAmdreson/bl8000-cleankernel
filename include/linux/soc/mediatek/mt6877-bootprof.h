/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MT6877_BOOTPROF_H
#define __MT6877_BOOTPROF_H

#include <linux/init.h>
#include <linux/types.h>

struct device;
struct device_driver;
struct platform_device;

#ifdef CONFIG_MTPROF
#include <linux/sched/clock.h>

void bootprof_initcall(initcall_t fn, u64 duration);
void bootprof_probe(u64 duration, struct device *dev, struct device_driver *drv);
void bootprof_pdev_register(u64 duration, struct platform_device *pdev);

static inline u64 bootprof_now(void)
{
	return sched_clock();
}
#else
static inline u64 bootprof_now(void) { return 0; }
static inline void bootprof_initcall(initcall_t fn, u64 duration) {}
static inline void bootprof_probe(u64 duration, struct device *dev,
				  struct device_driver *drv) {}
static inline void bootprof_pdev_register(u64 duration,
					  struct platform_device *pdev) {}
#endif

#endif
