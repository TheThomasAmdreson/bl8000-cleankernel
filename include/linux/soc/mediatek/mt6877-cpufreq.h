/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MT6877_CPUFREQ_H
#define __MT6877_CPUFREQ_H

/* CPU power in mW. A zero thermal budget releases this client's limit. */
int mt6877_cpu_current_power(void);
int mt6877_cpu_thermal_limit(unsigned int budget);

#endif
