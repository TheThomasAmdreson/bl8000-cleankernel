/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MT6877_POWER_H
#define __MT6877_POWER_H

struct mt6877_cpu_status {
	unsigned int level;
	unsigned int online[2];
	unsigned int index[2];
};

/* Keep cpus_read_lock() from the online snapshot through the CSRAM update. */
int mt6877_cpu_status(struct mt6877_cpu_status *status);
int mt6877_cpu_apply_limits(const unsigned int limit[2]);

/* Built-in PPM client 1 receives a copy of the eight-bit CPU mask. */
typedef void (*mt6877_hotplug_fn)(unsigned int mask);
void mt6877_ppm_register_hotplug(mt6877_hotplug_fn notify);

#endif
