/* SPDX-License-Identifier: MIT */
#ifndef _UAPI_BL8000_DRM_H
#define _UAPI_BL8000_DRM_H

#include "drm.h"

/*
 * BL8000 primary XR24 surfaces, ABI 1. Only the DRM master that already
 * owns the handle can request a render session, before PRIME export.
 * Publish accepts a completed fence from this buffer's own JM submission.
 * No addresses, command packets or register values cross this interface.
 */
struct drm_bl8000_stream {
	__u32 handle;
	__u32 op;
	__s32 fence_fd;
	__u32 reserved;
};

#define BL8000_STREAM_ARM	1U
#define BL8000_STREAM_PUBLISH	2U
#define DRM_BL8000_STREAM	0x00
#define DRM_IOCTL_BL8000_STREAM \
	DRM_IOW(DRM_COMMAND_BASE + DRM_BL8000_STREAM, struct drm_bl8000_stream)
#endif
