/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_SCANOUT_H
#define BL8000_SCANOUT_H

#include <linux/io.h>

#include "bl8000-panel.h"

struct bl8000_layout;
struct clk;

/* Owned by the built-in DSI driver. No user-supplied MMIO addresses. */
struct bl8000_video {
	void __iomem *rdma;
	const struct bl8000_panel_mode *timing;
	bool confirmed;
};

void __iomem *bl8000_map_block(const char *compatible, phys_addr_t expected);
void bl8000_unmap_block(void __iomem *addr, phys_addr_t base);
void bl8000_clock_vote(struct clk *mm);
void bl8000_bandwidth_init(struct kobject *dir,
			   const struct bl8000_panel_mode *mode,
			   unsigned int layers);
void bl8000_scanout_init(struct kobject *dir,
			 const struct bl8000_layout *layout,
			 struct clk **gates, const struct bl8000_video *video);
void bl8000_scanout_first_frame(void);
void bl8000_touch_status_init(struct kobject *dir);
unsigned int bl8000_scanout_slots(void);
#ifdef CONFIG_DRM_BL8000_NATIVE
unsigned int bl8000_native_rate_hz(void);
phys_addr_t bl8000_rate_bank(void);
#endif
void bl8000_scanout_pace(unsigned int first, unsigned int last);

/* A mode transaction owns the idle DRM pipe, PWM, console worker, link
 * and planes in this order. Never wait for the global console lock.
 */
int bl8000_console_begin(void);
int bl8000_console_match(void);
void bl8000_console_end(void);
void bl8000_refresh_register(struct kobject *dir);
int bl8000_rate_bandwidth(const struct bl8000_panel_mode *mode);
int bl8000_rate_planes_begin(unsigned int hz);
int bl8000_rate_planes_check(void);
void bl8000_rate_planes_end(unsigned int hz);

#if defined(CONFIG_DRM_BL8000_NATIVE) && defined(CONFIG_BACKLIGHT_BL8000) && \
	defined(CONFIG_BL8000_DSI_BLANK)
#define BL8000_PANEL_DCS
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
int bl8000_panel_pm_enter(bool *slept);
int bl8000_panel_pm_exit(void);
#endif
#endif

#ifdef CONFIG_BL8000_SYSTEM_SLEEP
/* A retained scanout still needs MM. The mask records the observed
 * clients plus missing prerequisites for a destructive power cycle.
 */
#define BL8000_KEEP_RDMA	BIT(0)
#define BL8000_KEEP_VIDEO	BIT(1)
#define BL8000_KEEP_CLOCKS	BIT(2)
#define BL8000_KEEP_PANEL	BIT(3)
#define BL8000_KEEP_TOUCH	BIT(4)
#define BL8000_KEEP_BIAS	BIT(5)

struct bl8000_pm_video {
	u32 vfp, vm, dsi_irq, rdma_irq, measured_mhz;
	unsigned int hz, state, keep;
};

int bl8000_dsi_retention(struct bl8000_pm_video *sample,
			 const struct bl8000_pm_video *before);
#endif

#endif
