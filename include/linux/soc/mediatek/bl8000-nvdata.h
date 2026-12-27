/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __BL8000_NVDATA_H
#define __BL8000_NVDATA_H
#include <linux/types.h>

struct bl_nv_session;
void bl8000_nv_md_request(struct bl_nv_session *session, const u8 *packet,
			   size_t bytes);
long bl8000_nv_md_ioctl(struct bl_nv_session **session, unsigned int cmd,
			unsigned long arg);
int bl8000_nv_md_release(struct bl_nv_session *session);

/* Separate kernel-only Wi-Fi consumer. No user ioctl for this record. */
#define BL8000_WIFI_CAL_SIZE 6144U
int bl8000_nv_wifi_read(void *out, size_t bytes);
#endif
