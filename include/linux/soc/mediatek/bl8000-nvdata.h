/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __BL8000_NVDATA_H
#define __BL8000_NVDATA_H
#include <linux/types.h>

struct bl_nv_session;
struct bl_nv_failure;
void bl8000_nv_md_request(struct bl_nv_session *session, const u8 *packet,
			   size_t bytes);
long bl8000_nv_md_ioctl(struct bl_nv_session **session, unsigned int cmd,
			unsigned long arg, struct bl_nv_failure *index_error);
int bl8000_nv_md_release(struct bl_nv_session *session);
/* For HS1 only, with a live MD index. No userspace value or setter. */
int bl8000_nv_md_sbp(u32 *value, const char **source);

/* Separate kernel-only Wi-Fi consumer. No user ioctl for this record. */
#define BL8000_WIFI_CAL_SIZE 6144U
/* Immutable tokens only. No volume offsets, file names, transfer contents
 * or command result words leave the reader. The caller owns this value.
 */
struct bl_nv_failure {
	const char *step;
	const char *detail;
	int error;
};

/* The owning layer serializes this first-error latch. */
static inline int bl_nv_fail(struct bl_nv_failure *first, const char *step,
			     const char *detail, int error)
{
	if (error && !first->error) {
		first->step = step;
		first->detail = detail;
		first->error = error;
	}
	return error;
}

int bl8000_nv_wifi_read_status(void *out, size_t bytes, struct bl_nv_failure *first);

static inline int bl8000_nv_wifi_read(void *out, size_t bytes)
{
	struct bl_nv_failure first = {};

	return bl8000_nv_wifi_read_status(out, bytes, &first);
}
#endif
