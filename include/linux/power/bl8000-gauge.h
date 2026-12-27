/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_POWER_BL8000_GAUGE_H
#define _LINUX_POWER_BL8000_GAUGE_H

#include <linux/types.h>

/* Private, board-checked samples. The retained values are hints, not
 * measurements made at at_ns. Never assign them a fresh timestamp.
 */
struct bl8000_fg_raw {
	u32 car;
	u32 ticks;
	u16 con0;
	u16 chip;
	u16 rtc0;
	u16 rtc_ui;
	u16 pon;
	u16 zcv;
	u16 initialized;
	u16 nag[10];
	int nag_error;
	int uv;
	int ua;
	int decic;
	u64 at_ns;
};

int bl8000_fg_capture(struct bl8000_fg_raw *out);
int bl8000_gauge_publish(int hundredths, u64 at_ns);
int bl8000_gauge_soc(int *percent, u64 *sample_ns);
#endif
