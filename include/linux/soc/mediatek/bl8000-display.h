/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_MEDIATEK_BL8000_DISPLAY_H
#define __SOC_MEDIATEK_BL8000_DISPLAY_H

#include <linux/types.h>

struct drm_display_mode;
struct device;

/* Only the verified, powered main DSI path can have a backlight owner. */
int bl8000_display_ready(void);
#ifdef CONFIG_SND_SOC_AW88394
int bl8000_pa_panel_permit(void);
#endif
int bl8000_backlight_register(void);
#ifdef CONFIG_BACKLIGHT_BL8000
int bl8000_light_begin(void);
void bl8000_light_end(void);
#endif
#if defined(CONFIG_TOUCHSCREEN_BL8000_ILI) || \
	defined(CONFIG_TOUCHSCREEN_BL8000_ILI_LEGACY)
void bl8000_touch_screen(bool lit);
#endif
int bl8000_display_clocked(void);
int bl8000_dsi_screen(bool on);
bool bl8000_dsi_screen_off_safe(void);
int bl8000_display_mode(struct drm_display_mode *mode);
int bl8000_display_present(const void *src, size_t size, u32 pitch);
void bl8000_display_restore(void);
int bl8000_kms_register(struct device *parent);
#ifdef CONFIG_DRM_BL8000_LK
int bl8000_kms_rate_begin(void);
int bl8000_kms_rate_end(bool changed, bool blocked);
#endif

#ifdef CONFIG_BL8000_SYSTEM_SLEEP
/* Called from the board s2idle begin/end hooks, with tasks frozen.
 * Never call a sleepable device operation from a noirq callback.
 */
int bl8000_display_suspend(int *restore);
int bl8000_display_resume(void);
bool bl8000_display_power_collapse_ready(void);
#ifdef CONFIG_BACKLIGHT_BL8000
int bl8000_light_suspend(unsigned int *level);
int bl8000_light_resume(bool retained);
#endif
#if defined(CONFIG_TOUCHSCREEN_BL8000_ILI) || \
	defined(CONFIG_TOUCHSCREEN_BL8000_ILI_LEGACY)
int bl8000_touch_suspend(bool *active);
#endif
#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_LEGACY
int bl8000_touch_resume(bool retained);
#endif
#ifdef CONFIG_DRM_BL8000_LK
int bl8000_kms_suspend(bool *active);
int bl8000_kms_resume(bool retained);
#endif
#endif

#endif
