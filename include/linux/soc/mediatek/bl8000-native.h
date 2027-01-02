/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _SOC_MTK_BL8000_NATIVE_H
#define _SOC_MTK_BL8000_NATIVE_H

#include <linux/types.h>

/* LK +17ff4..+18066. These describe the primary OVL0_2L plane.
 * Never use the old OVL0 auxiliary pitch to calculate a slot boundary. */
#define BL_NATIVE_WIDTH		1080U
#define BL_NATIVE_HEIGHT	2460U
#define BL_NATIVE_ROWS		2464U
#define BL_NATIVE_PITCH		4352U
#define BL_NATIVE_FRAME		(BL_NATIVE_PITCH * BL_NATIVE_ROWS)
#define BL_NATIVE_SLOTS		3U
#define BL_NATIVE_NONE		BL_NATIVE_SLOTS

struct bl8000_native_pool {
	phys_addr_t base;
	unsigned int home;
	unsigned int hz;
};

/* Internal built-in interfaces. Nothing here is an address-taking ioctl. */
struct kobject;
bool bl8000_native_requested(void);
void bl_direct_files(struct kobject *dir);
int bl8000_native_panel_ready(void);
bool bl8000_native_panel_dark(void);
void bl8000_native_panel_inhibit(bool inhibit);
int bl8000_native_lock(struct bl8000_native_pool *pool, bool owned);
void bl8000_native_unlock(bool retain, int error);
int bl8000_native_route(const struct bl8000_native_pool *pool, unsigned int slot);
int bl8000_native_link(unsigned int hz);
ssize_t bl8000_native_route_format(char *buf, size_t len);

#endif
