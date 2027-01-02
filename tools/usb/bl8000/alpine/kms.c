// SPDX-License-Identifier: GPL-2.0
/* Separate tests for the fixed LK copy path and native DSI0 scanout. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include "gpu-prime.h"
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/sysmacros.h>
#endif
#include <time.h>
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
#define DISPLAY_STATUS "/sys/kernel/bl8000_display/status"
#define FRAME_COUNT 4U
#define HOLD_US_KMS 700000
#define ACK_US 1000000
#define COOKIE_BASE UINT64_C(0x424c383030300000)

struct kms_frame {
	uint32_t handle, id;
	uint64_t offset;
};

/* The BL8000 driver registers its primary minor under its own fb0.
 * Verify that relationship and dev_t before opening a DRM device.
 */
static int check_card(struct stat *device)
{
	struct stat parent, fb;

	if (lstat(CARD, device) || stat("/sys/class/drm/card0/device", &parent) ||
	    stat("/sys/class/graphics/fb0", &fb))
		return -errno;
	if (!S_ISCHR(device->st_mode) || major(device->st_rdev) != 226 ||
	    minor(device->st_rdev) != 0 || !S_ISDIR(fb.st_mode) ||
	    parent.st_dev != fb.st_dev || parent.st_ino != fb.st_ino)
		return -ENODEV;
	return 0;
}

/* A software flip completion is possible even if the driver's CPU copy
 * failed. Check the actual handoff owner and copy counter independently.
 */
static int scanout_status(bool active, uint32_t *copies)
{
	static const char prefix[] = "stage=active result=0 link=0 ";
	char text[512], *p;
	int fd, error, preview;
	unsigned int front, count;
	ssize_t n;

	fd = open(DISPLAY_STATUS, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	n = read(fd, text, sizeof(text) - 1);
	error = errno;
	close(fd);
	if (n < 0)
		return -error;
	if (!n || text[n - 1] != '\n')
		return -EPROTO;
	text[n] = 0;
	p = strstr(text, " kms_front=");
	if (strncmp(text, prefix, sizeof(prefix) - 1) || !p ||
	    sscanf(p, " kms_front=%1u kms_copies=%10u kms_error=%d preview=%d",
		   &front, &count, &error, &preview) != 4)
		return -EPROTO;
	if (preview || (!active && front))
		return -EBUSY;
	if (active && (front != 1 || error || count != *copies + 1U))
		return -EIO;
	*copies = count;
	return 0;
}

/* Validate all allowed nominal modes, including the inherited DJ timing.
 * Clock equality in this tree is stricter than drm_mode_equal().
 */
static bool known_mode(const struct drm_mode_modeinfo *m)
{
	uint32_t vfp, nominal;
	bool wide = m->htotal == 1128;
	unsigned int porch = wide ? 22 : 18;

	if (m->vrefresh == 120)
		vfp = 40;
	else if (m->vrefresh == 90)
		vfp = 889;
	else if (m->vrefresh == 60)
		vfp = 2584;
	else
		return false;
	if (m->hdisplay != BL_W || m->vdisplay != BL_H || m->flags ||
	    m->hskew || m->vscan || (!wide && m->htotal != 1120) ||
	    m->hsync_start != BL_W + porch || m->hsync_end != BL_W + porch + 4 ||
	    m->vsync_start != BL_H + vfp || m->vsync_end != BL_H + vfp + 2 ||
	    m->vtotal != BL_H + vfp + 40)
		return false;
	nominal = (m->htotal * (uint32_t)m->vtotal * m->vrefresh + 500U) / 1000U;
	return wide ? (m->clock == 339927 || m->clock == nominal) : m->clock == 341644;
}

static int get_output(int fd, uint32_t *connector, struct drm_mode_crtc *crtc, bool *native)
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
	*native = version.name_len == strlen("bl8000-mt6877") && !strcmp(name, "bl8000-mt6877");
	if (!*native && (version.name_len != strlen("bl8000-lk") || strcmp(name, "bl8000-lk")))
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
	if (con.connection != 1 || con.count_modes != 1 || con.connector_id != *connector ||
	    con.connector_type != DRM_MODE_CONNECTOR_DSI || !known_mode(&mode))
		return -ENOLINK;
	printf("%s DSI %ux%u, table clock %u kHz, CRTC %u, active %u\n",
	       name, (unsigned int)mode.hdisplay, (unsigned int)mode.vdisplay,
	       mode.clock, crtc->crtc_id, crtc->mode_valid);
	if (*native)
		printf("native_mode=1 hz=%u vfp=%u clock_khz=%u\n",
		       (unsigned int)mode.vrefresh,
		       (unsigned int)(mode.vsync_start - BL_H), mode.clock);
	if (crtc->mode_valid || crtc->fb_id)
		return -EBUSY;
	crtc->mode = mode;
	return 0;
}

static int make_frame(int fd, struct kms_frame *f, const struct kms_frame *other)
{
	struct drm_mode_create_dumb dumb = { .width = BL_W, .height = BL_H, .bpp = 32 };
	struct drm_mode_map_dumb map = {0};
	struct drm_mode_fb_cmd2 fb = {
		.width = BL_W, .height = BL_H, .pixel_format = DRM_FORMAT_XRGB8888,
		.pitches = { PITCH },
	};
	uint32_t row[BL_STRIDE / 4];
	unsigned char *dst;
	int ret = 0;
	unsigned int y;

	if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb))
		return -errno;
	if (!dumb.handle || (other && dumb.handle == other->handle))
		return -EPROTO;
	f->handle = dumb.handle;
	if (dumb.pitch != PITCH || dumb.size != DUMB_BYTES)
		return -EPROTO;
	fb.handles[0] = map.handle = dumb.handle;
	if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map))
		return -errno;
	if (!map.offset || map.offset > INT64_MAX - DUMB_BYTES || (map.offset & 4095))
		return -EPROTO;
	if (other && map.offset < other->offset + DUMB_BYTES &&
	    other->offset < map.offset + DUMB_BYTES)
		return -EPROTO;
	f->offset = map.offset;
	dst = mmap(NULL, DUMB_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED,
		   fd, (off_t)map.offset);
	if (dst == MAP_FAILED)
		return -errno;
	for (y = 0; y < BL_H; y++) {
		ret = pattern_row(row, y, "bars");
		if (ret)
			break;
		if (other) {
			/* Mirror horizontally. Keep brightness and colors unchanged. */
			for (unsigned int x = 0; x < BL_W / 2; x++) {
				uint32_t old = row[x];

				row[x] = row[BL_W - x - 1];
				row[BL_W - x - 1] = old;
			}
		}
		/* The console shadow has 32 extra bytes per row. GEM does not. */
		memcpy(dst + y * PITCH, row, PITCH);
	}
	if (munmap(dst, DUMB_BYTES) && !ret)
		ret = -errno;
	if (ret)
		return ret;
	if (ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &fb))
		return -errno;
	if (!fb.fb_id || (other && fb.fb_id == other->id))
		return -EPROTO;
	f->id = fb.fb_id;
	return 0;
}

static int check_front(int fd, uint32_t crtc_id, uint32_t expected)
{
	struct drm_mode_crtc current = { .crtc_id = crtc_id };

	if (ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &current))
		return -errno;
	if (current.crtc_id != crtc_id || !!current.mode_valid != !!expected ||
	    current.fb_id != expected ||
	    (expected && (current.x || current.y || !known_mode(&current.mode))))
		return -EIO;
	return 0;
}

static int flip_caps(int fd)
{
	static const uint64_t required[] = {
		DRM_CAP_DUMB_BUFFER, DRM_CAP_TIMESTAMP_MONOTONIC, DRM_CAP_CRTC_IN_VBLANK_EVENT
	};

	for (unsigned int i = 0; i < sizeof(required) / sizeof(*required); ++i) {
		struct drm_get_cap cap = { .capability = required[i] };

		if (ioctl(fd, DRM_IOCTL_GET_CAP, &cap))
			return -errno;
		if (cap.value != 1)
			return -EOPNOTSUPP;
	}
	return 0;
}

/* drm_vblank.c sends ktime_get() with sequence zero on this fixed-mode
 * driver's fake vblank path. Keep timestamps in that same clock domain.
 */
static int stamp(int64_t *us)
{
	struct timespec t;
	int64_t value;

	if (clock_gettime(CLOCK_MONOTONIC, &t))
		return -errno;
	if (t.tv_sec < 0 || (uint64_t)t.tv_sec > UINT32_MAX ||
	    t.tv_nsec < 0 || t.tv_nsec >= 1000000000L)
		return -ERANGE;
	value = (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
	if (value < *us)
		return -EIO;
	*us = value;
	return 0;
}

/* Only one flip may be pending on this private nonblocking fd. An extra
 * event during a hold, a duplicate, an unexpected owner or a malformed
 * record is a test failure. Signals never reset the absolute deadline.
 */
static int wait_event(int fd, uint32_t crtc_id, uint64_t cookie, int64_t *now,
		      uint32_t type, uint32_t *sequence)
{
	const int64_t begin = *now;
	const int64_t deadline = begin + (cookie ? ACK_US : HOLD_US_KMS);
	struct pollfd p = { .fd = fd, .events = POLLIN };
	struct drm_event_vblank event;
	unsigned char data[4096];
	int64_t when;
	ssize_t n;
	int ret;

	for (unsigned int tries = 0; tries < 128; tries++) {
		ret = stamp(now);
		if (ret)
			return ret;
		if (*now >= deadline)
			return cookie ? -ETIMEDOUT : 0;
		p.revents = 0;
		ret = poll(&p, 1, (int)((deadline - *now + 999) / 1000));
		if (ret < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (!ret)
			continue;
		if (p.revents != POLLIN)
			return -EIO;
		if (!cookie)
			return -EPROTO;
		n = read(fd, data, sizeof(data));
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			return -errno;
		}
		if (n != (ssize_t)sizeof(event))
			return -EPROTO;
		memcpy(&event, data, sizeof(event));
		if (event.base.type != type ||
		    event.base.length != sizeof(event) || event.user_data != cookie ||
		    event.crtc_id != crtc_id || event.tv_usec >= 1000000U)
			return -EPROTO;
		ret = stamp(now);
		if (ret)
			return ret;
		if (*now >= deadline)
			return -ETIMEDOUT;
		when = (int64_t)event.tv_sec * 1000000 + event.tv_usec;
		if (when < begin || when > *now)
			return -EPROTO;
		if (sequence) {
			if (!event.sequence || (*sequence && (int32_t)(event.sequence - *sequence) <= 0))
				return -ESTALE;
			*sequence = event.sequence;
		}
		return 0;
	}
	return -EAGAIN;
}

static int wait_flip(int fd, uint32_t crtc_id, uint64_t cookie, int64_t *now)
{
	return wait_event(fd, crtc_id, cookie, now, DRM_EVENT_FLIP_COMPLETE, NULL);
}

static int alternate(int fd, uint32_t crtc_id, const struct kms_frame *f,
		     uint32_t copies, unsigned int *done)
{
	int64_t now = 0;
	int ret = scanout_status(true, &copies);

	if (!ret)
		ret = stamp(&now);
	for (unsigned int i = 1; !ret && i <= FRAME_COUNT; ++i) {
		struct drm_mode_crtc_page_flip req = {
			.crtc_id = crtc_id,
			.fb_id = f[i & 1].id,
			.flags = DRM_MODE_PAGE_FLIP_EVENT,
			.user_data = COOKIE_BASE + i,
		};

		ret = wait_flip(fd, crtc_id, 0, &now);
		if (ret)
			break;
		if (ioctl(fd, DRM_IOCTL_MODE_PAGE_FLIP, &req))
			return -errno;
		ret = wait_flip(fd, crtc_id, COOKIE_BASE + i, &now);
		if (!ret)
			ret = check_front(fd, crtc_id, f[i & 1].id);
		if (!ret)
			ret = scanout_status(true, &copies);
		if (!ret)
			*done = i;
	}
	return ret ? ret : wait_flip(fd, crtc_id, 0, &now);
}

static int run_test(int fd, uint32_t connector, struct drm_mode_crtc *crtc,
		    bool flip, unsigned int *done)
{
	struct drm_mode_crtc stop = { .crtc_id = crtc->crtc_id };
	struct drm_mode_fb_dirty_cmd dirty = {0};
	struct kms_frame frames[2] = {0};
	uint32_t copies = 0;
	int ret = 0;

	if (flip) {
		ret = flip_caps(fd);
		if (!ret)
			ret = scanout_status(false, &copies);
		if (ret)
			return ret;
	}
	ret = make_frame(fd, &frames[0], NULL);
	if (!ret && flip)
		ret = make_frame(fd, &frames[1], &frames[0]);
	if (ret)
		goto release;

	crtc->set_connectors_ptr = (uintptr_t)&connector;
	crtc->count_connectors = 1;
	crtc->fb_id = dirty.fb_id = frames[0].id;
	crtc->mode_valid = 1;
	if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, crtc)) {
		ret = -errno;
		goto release;
	}
	ret = check_front(fd, crtc->crtc_id, frames[0].id);
	if (!ret && flip)
		ret = alternate(fd, crtc->crtc_id, frames, copies, done);
	else if (!ret) {
		if (ioctl(fd, DRM_IOCTL_MODE_DIRTYFB, &dirty))
			ret = -errno;
		else {
			puts("KMS bars submitted for 3 seconds. Check the main screen.");
			sleep(3);
		}
	}
	/* Always attempt to release the CRTC, even on timeout or bad events.
	 * The file also owns the IDs. Last close is the final fallback.
	 */
	if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &stop)) {
		if (!ret)
			ret = -errno;
	} else if (!ret) {
		ret = check_front(fd, crtc->crtc_id, 0);
		if (!ret && flip)
			ret = scanout_status(false, &copies);
	}
release:
	for (int i = 1; i >= 0; --i) {
		struct drm_mode_destroy_dumb destroy = { .handle = frames[i].handle };

		if (frames[i].id && ioctl(fd, DRM_IOCTL_MODE_RMFB, &frames[i].id) && !ret)
			ret = -errno;
		if (destroy.handle && ioctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy) && !ret)
			ret = -errno;
	}
	return ret;
}

#include "kms-native.inc"

int kms_cmd(enum kms_action action)
{
	struct drm_mode_crtc crtc = {0};
	struct stat before, opened;
	uint32_t connector = 0;
	unsigned int done = 0;
	bool native = false;
	int fd, ret;

	if (geteuid())
		return -EPERM;
	if ((unsigned int)action > KMS_MALI)
		return -EINVAL;
	ret = check_card(&before);
	if (ret)
		return ret;
	if (action == KMS_PATH || action == KMS_IRQ || action == KMS_PROBE)
		return native_probe(action);
	if (action == KMS_FLIP) {
		uint32_t ignored;

		ret = scanout_status(false, &ignored);
		if (ret)
			return ret;
	}
	fd = open(CARD, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &opened))
		ret = -errno;
	else if (opened.st_rdev != before.st_rdev || opened.st_dev != before.st_dev ||
		 opened.st_ino != before.st_ino || !S_ISCHR(opened.st_mode))
		ret = -ENODEV;
	else {
		ret = get_output(fd, &connector, &crtc, &native);
		if (!ret && action != KMS_INFO && native)
			ret = native_test(fd, connector, &crtc, action);
		else if (!ret && action == KMS_MALI)
			ret = -EOPNOTSUPP;
		else if (!ret && action != KMS_INFO)
			ret = run_test(fd, connector, &crtc, action == KMS_FLIP, &done);
		else if (action == KMS_INFO && ret == -EBUSY)
			ret = 0;
	}
	if (close(fd) && !ret)
		ret = -errno;
	if (!native && action == KMS_FLIP)
		printf("KMS flip %u/%u confirmed (software events, not physical vblank).\n",
		       done, FRAME_COUNT);
	if (!ret && action != KMS_INFO)
		puts("KMS released. Check that the Linux console returned.");
	return ret;
}
