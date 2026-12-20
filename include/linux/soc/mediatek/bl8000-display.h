/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_MEDIATEK_BL8000_DISPLAY_H
#define __SOC_MEDIATEK_BL8000_DISPLAY_H

#include <linux/types.h>

struct drm_display_mode;
struct device;

/* Only the verified, powered main DSI path can have a backlight owner. */
int bl8000_display_ready(void);
int bl8000_backlight_register(void);
#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI
void bl8000_touch_screen(bool lit);
#endif
int bl8000_display_clocked(void);
int bl8000_dsi_screen(bool on);
int bl8000_display_mode(struct drm_display_mode *mode);
int bl8000_display_present(const void *src, size_t size, u32 pitch);
void bl8000_display_restore(void);
int bl8000_kms_register(struct device *parent);

#endif
