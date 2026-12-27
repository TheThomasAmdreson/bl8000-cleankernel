/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __BL8000_AW88394_H
#define __BL8000_AW88394_H

#include <linux/types.h>

#define BL8000_AW_DAI_NAME	"aw883xx-aif"
#define BL8000_AW_CTL_NAME	"AW88394 State"
#define BL8000_AW_SESSION	"AW88394 Session"

/* Read-only ALSA integer. Never return the speaker calibration. */
enum bl8000_aw_state {
	BL_AW_OFF,
	BL_AW_ARMED,
	BL_AW_PLAYING,
	BL_AW_PANEL,
	BL_AW_ACF,
	BL_AW_CALIBRATION,
	BL_AW_PINS,
	BL_AW_ID,
	BL_AW_TRANSFER,
	BL_AW_SRAM,
	BL_AW_DSP_IMAGE,
	BL_AW_TRIM,
	BL_AW_CLOCK,
	BL_AW_POWER,
	BL_AW_DSP_CRC,
	BL_AW_WATCHDOG,
	BL_AW_MONITOR,
	BL_AW_EXPIRED,
	BL_AW_SHUTDOWN,
};

#endif
