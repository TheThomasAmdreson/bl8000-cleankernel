/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __BL8000_PANEL_H
#define __BL8000_PANEL_H

#include <linux/types.h>

/* Internal IDs. Zero deliberately does not select a panel. */
enum bl8000_panel_id {
	BL8000_PANEL_LS = 1,
	BL8000_PANEL_DJ = 2,
};

struct bl8000_panel_mode {
	u32 clock_khz;
	u16 hactive, hfp, hsa, hbp;
	u16 vactive, vfp, vsa, vbp;
	u16 data_rate_mbps;
	u16 hz;
};

/* Logical levels for active-high lines, with touch/pinctrl actions below. */
enum bl8000_panel_control {
	BL8000_PANEL_RESET,
	BL8000_PANEL_AVDD,
	BL8000_PANEL_TP_MASTER, /* hct_lcm_avdd shares the touch reset line */
	BL8000_PANEL_SPI_CS,    /* state_spi_cs_high / state_gpio_cs_low */
	BL8000_PANEL_BIAS0,
	BL8000_PANEL_BIAS1,
	BL8000_PANEL_TOUCH_RESET, /* true: notify the registered touch client */
	BL8000_PANEL_TOUCH_AVDD,  /* includes the touch driver's edge delays */
};

/*
 * Synchronous, sleepable callbacks. Return 0 for a complete operation or a
 * negative errno. The transport must reject short transfers. One write is
 * one DSI packet including its command byte, up to 175 bytes. The buffer
 * may be unaligned. The caller serializes all panel and DSI operations.
 * Install power hooks only when all shared GPIOs, pin states and the bias
 * device have been resolved and the touch driver has granted access.
 */
struct bl8000_panel_ops {
	int (*write)(void *ctx, bool dcs, const u8 *data, size_t len);
	int (*control)(void *ctx, enum bl8000_panel_control ctl, bool on);
	int (*bias_write)(void *ctx, u8 reg, u8 val);
};

const struct bl8000_panel_mode *
bl8000_panel_get_mode(enum bl8000_panel_id id, unsigned int hz);

/* lk_prepared requires a confirmed live handoff. No commands in that case. */
int bl8000_panel_prepare(enum bl8000_panel_id id,
			 const struct bl8000_panel_ops *ops, void *ctx,
			 bool lk_prepared);
int bl8000_panel_unprepare(enum bl8000_panel_id id,
			   const struct bl8000_panel_ops *ops, void *ctx);

/* Change the visible state only, with the controller and link still on. */
int bl8000_panel_display(enum bl8000_panel_id id,
			  const struct bl8000_panel_ops *ops,
			  void *ctx, bool on);

struct kobject;
struct bl8000_video;
int bl8000_dsi_adopt(struct kobject *dir, enum bl8000_panel_id id,
		      struct bl8000_video *video);

/*
 * DCS only. The caller must keep power, reset, panel configuration and the
 * command link intact. Wake replays only the final page of panel init.
 * After reset or power loss a full prepare is required.
 */
int bl8000_panel_sleep(enum bl8000_panel_id id,
		       const struct bl8000_panel_ops *ops, void *ctx);
int bl8000_panel_wake(enum bl8000_panel_id id,
		      const struct bl8000_panel_ops *ops, void *ctx);

#endif
