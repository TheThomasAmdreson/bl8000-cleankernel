/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MT6877_SIM_H
#define __MT6877_SIM_H

/* Image +0x1ddf1c0, operation 0x4005. The values describe the socket
 * interrupt as seen by MD1, not a Linux IRQ or a card-presence bit.
 */
enum mt6877_sim_eint_type {
	MT6877_SIM_EINT_NUMBER,
	MT6877_SIM_EINT_DEBOUNCE_MS,
	MT6877_SIM_EINT_POLARITY,
	MT6877_SIM_EINT_SENSITIVITY,
	MT6877_SIM_EINT_SOCKET,
	MT6877_SIM_EINT_DEDICATED,
	MT6877_SIM_EINT_SOURCE,
	MT6877_SIM_EINT_COUNT,
};

/* Cached, non-sleeping, exact bounded names, no retained input pointers.
 * EINT lookup returns the factory query errors -11/-12/-13. GPIO lookup
 * returns the MD pin index, never a dynamically allocated Linux GPIO.
 * A failed lookup leaves the output unchanged.
 */
int mt6877_sim_eint_attr(const char *name, unsigned int len,
			  unsigned int type, int *value);
int mt6877_sim_gpio(const char *name, unsigned int len, int *gpio);

/* Process context only. Read the one documented hot-plug input without
 * taking GPIO ownership or changing pinmux. No slot attribution.
 */
int mt6877_sim_hotplug_raw(int *level);

#endif
