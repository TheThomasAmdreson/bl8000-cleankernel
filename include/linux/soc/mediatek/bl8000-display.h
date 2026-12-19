/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_MEDIATEK_BL8000_DISPLAY_H
#define __SOC_MEDIATEK_BL8000_DISPLAY_H

/* Only the verified, powered main DSI path can have a backlight owner. */
int bl8000_display_ready(void);

#endif
