// SPDX-License-Identifier: GPL-2.0
/* Optional local test for the fixed, CPU-backed BL8000 KMS path. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include "phone.h"
#include "pixels.h"

/* Use this kernel's DRM ABI without requiring libdrm in the initramfs. */
#ifndef __user
#define __user
#endif
#include "../../../../include/uapi/drm/drm_fourcc.h"

#define CARD "/dev/dri/card0"
#define PITCH (4U * BL_W)
#define DUMB_BYTES ((PITCH * BL_H + 4095U) & ~4095U)

static int get_output(int fd, uint32_t *connector, struct drm_mode_crtc *crtc)
{
	char name[32] = {0};
	struct drm_version version = { .name_len = sizeof(name) - 1, .name = name };
	struct drm_mode_card_res res = {
		.count_connectors = 1, .count_crtcs = 1,
		.connector_id_ptr = (uintptr_t)connector,
		.crtc_id_ptr = (uintptr_t)&crtc->crtc_id,
	};
	struct drm_mode_get_connector con = {0};
	struct drm_mode_modeinfo mode = {0};

	if (ioctl(fd, DRM_IOCTL_VERSION, &version))
		return -errno;
	if (version.name_len != strlen("bl8000-lk") || strcmp(name, "bl8000-lk"))
		return -ENODEV;
	if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res))
		return -errno;
	if (res.count_connectors != 1 || res.count_crtcs != 1 ||
	    !*connector || !crtc->crtc_id)
		return -ENODEV;
	con.connector_id = *connector;
	if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &con))
		return -errno;
	if (con.connection != 1 || con.connector_type != DRM_MODE_CONNECTOR_DSI ||
	    con.count_modes != 1)
		return -ENOLINK;
	/* Never reuse returned counts for arrays we have not allocated. */
	con = (struct drm_mode_get_connector){
		.connector_id = *connector, .count_modes = 1, .modes_ptr = (uintptr_t)&mode,
	};
	if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &con) ||
	    ioctl(fd, DRM_IOCTL_MODE_GETCRTC, crtc))
		return -errno;
	if (con.connection != 1 || con.count_modes != 1 || mode.hdisplay != BL_W ||
	    mode.vdisplay != BL_H || !mode.clock)
		return -ENOLINK;
	printf("bl8000-lk DSI %ux%u, table clock %u kHz, CRTC %u, active %u\n",
	       (unsigned int)mode.hdisplay, (unsigned int)mode.vdisplay,
	       mode.clock, crtc->crtc_id, crtc->mode_valid);
	if (crtc->mode_valid || crtc->fb_id)
		return -EBUSY;
	crtc->mode = mode;
	return 0;
}

static int show_bars(int fd, uint32_t connector, struct drm_mode_crtc *crtc)
{
	struct drm_mode_create_dumb dumb = { .width = BL_W, .height = BL_H, .bpp = 32 };
	struct drm_mode_map_dumb map = {0};
	struct drm_mode_fb_cmd2 fb = {
		.width = BL_W, .height = BL_H, .pixel_format = DRM_FORMAT_XRGB8888,
		.pitches = { PITCH },
	};
	struct drm_mode_crtc stop = { .crtc_id = crtc->crtc_id };
	struct drm_mode_crtc current = { .crtc_id = crtc->crtc_id };
	struct drm_mode_fb_dirty_cmd dirty = {0};
	uint32_t row[BL_STRIDE / 4];
	unsigned char *dst;
	int ret = 0;
	unsigned int y;

	/* All handles and framebuffer IDs are local to this one fd. Its close
	 * releases them on all exits, including signals or an ioctl failure.
	 */
	if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb))
		return -errno;
	if (!dumb.handle || dumb.pitch != PITCH || dumb.size != DUMB_BYTES)
		return -EPROTO;
	fb.handles[0] = map.handle = dumb.handle;
	if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map))
		return -errno;
	if (!map.offset || map.offset > INT64_MAX || (map.offset & 4095))
		return -EPROTO;
	dst = mmap(NULL, DUMB_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED,
		   fd, (off_t)map.offset);
	if (dst == MAP_FAILED)
		return -errno;
	for (y = 0; y < BL_H; y++) {
		ret = pattern_row(row, y, "bars");
		if (ret)
			break;
		/* The console shadow has 32 extra bytes per row. GEM does not. */
		memcpy(dst + y * PITCH, row, PITCH);
	}
	if (munmap(dst, DUMB_BYTES) && !ret)
		ret = -errno;
	if (ret)
		return ret;
	if (ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &fb))
		return -errno;
	crtc->set_connectors_ptr = (uintptr_t)&connector;
	crtc->count_connectors = 1;
	crtc->fb_id = dirty.fb_id = fb.fb_id;
	crtc->mode_valid = 1;
	if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, crtc))
		return -errno;
	if (ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &current) ||
	    ioctl(fd, DRM_IOCTL_MODE_DIRTYFB, &dirty))
		ret = -errno;
	else if (!current.mode_valid || current.fb_id != fb.fb_id)
		ret = -EIO;
	else {
		puts("KMS bars submitted for 3 seconds. Check the main screen.");
		sleep(3);
	}
	if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &stop) && !ret)
		ret = -errno;
	if (!ret)
		puts("KMS released. Check that the Linux console returned.");
	return ret;
}

int kms_cmd(bool bars)
{
	struct drm_mode_crtc crtc = {0};
	uint32_t connector = 0;
	int fd, ret;

	if (geteuid())
		return -EPERM;
	fd = open(CARD, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	ret = get_output(fd, &connector, &crtc);
	if (!ret && bars)
		ret = show_bars(fd, connector, &crtc);
	else if (!bars && ret == -EBUSY)
		ret = 0;
	close(fd);
	return ret;
}
