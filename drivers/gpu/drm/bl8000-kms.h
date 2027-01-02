/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_SHARED_KMS_H
#define BL8000_SHARED_KMS_H
#include <linux/mutex.h>
#include <drm/drm_simple_kms_helper.h>

struct bl8000_kms {
	struct drm_simple_display_pipe pipe;
	struct drm_connector connector;
	struct drm_display_mode mode;
	/* Serialize front-buffer changes, DIRTYFB and restoration of fbdev. */
	struct mutex lock;
	struct drm_framebuffer *front;
};

#endif
