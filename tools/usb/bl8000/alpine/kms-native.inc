// SPDX-License-Identifier: GPL-2.0
/* Private to kms.c. The fixed direct card alone may use this path. */
#ifdef __linux__
#include <linux/sync_file.h>
#endif
#define DIRECT_SYS "/sys/kernel/bl8000_display/native"
#define DIRECT_BYTES (BL_STRIDE * 2464U)
#define DIRECT_CLOCK_COOKIE (COOKIE_BASE + 0x100U)
#define DIRECT_PROPERTIES 48U

struct direct_frame {
	struct kms_frame fb;
	uint8_t *map;
	int prime;
};

struct direct_status {
	char stage[28], owner[16];
	int home, active, error, cleanup;
	unsigned int qualified, irq, shows, switches, restores, delivered;
	unsigned int cancelled, buffers, maps, unmaps, fences;
	uint64_t vblanks, receipt;
};

static int native_status(struct direct_status *out)
{
	char line[1024] = {0};
	int fd = open(DIRECT_SYS, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	ssize_t n;
	int error, pos = 0;

	if (fd < 0)
		return -errno;
	n = read(fd, line, sizeof(line) - 1);
	error = errno;
	close(fd);
	if (n < 0)
		return -error;
	if (!n || n >= (ssize_t)sizeof(line)-1 || line[n-1] != '\n' ||
	    memchr(line, 0, n) || memchr(line, '\n', n-1))
		return -EPROTO;
	if (strncmp(line, "profile=native ", 15))
		return -EOPNOTSUPP;
	*out = (struct direct_status){0};
	if (sscanf(line, "profile=native stage=%27s failed_at=%*s error=%d cleanup=%d "
		   "qualified=%1u owner=%15s home=%d active=%d hz=%*u irq=%1u probes=%*u "
		   "passes=%*u shows=%u switches=%u restores=%u failures=%*u delivered=%u "
		   "cancelled=%u vblanks=%" SCNu64 " receipt=%" SCNu64
		   " buffers=%u created=%*u freed=%*u flushes=%*u exports=%*u attaches=%*u "
		   "detaches=%*u maps=%u unmaps=%u fences=%u cpu_reads=%*u%n",
		   out->stage, &out->error, &out->cleanup, &out->qualified, out->owner,
		   &out->home, &out->active, &out->irq, &out->shows, &out->switches,
		   &out->restores, &out->delivered, &out->cancelled, &out->vblanks,
		   &out->receipt, &out->buffers, &out->maps, &out->unmaps, &out->fences,
		   &pos) != 19 || pos != n-1 || out->irq > 1 || out->qualified > 1 ||
	    out->buffers > 2 || out->home < -1 || out->home > 2 ||
	    out->active < -1 || out->active > 2)
		return -EPROTO;
	return 0;
}

static bool native_console(const struct direct_status *s)
{
	return !strcmp(s->owner, "console") && !s->irq && !s->buffers &&
	       !s->error && !s->cleanup && (s->home == 0 || s->home == 2) &&
	       s->active == s->home && s->maps == s->unmaps;
}

static int native_probe(enum kms_action action)
{
	const char *word = action == KMS_PATH ? "path" : action == KMS_IRQ ? "irq" : "probe";
	const char *stage = action == KMS_PATH ? "route-ok" :
			    action == KMS_IRQ ? "irq-ok" : "qualified";
	struct direct_status s;
	int fd, ret = native_status(&s);
	ssize_t sent;

	if (ret)
		return ret;
	if (s.cleanup || s.buffers || strcmp(s.owner, "console") || s.irq)
		return -EBUSY;
	fd = open(DIRECT_SYS, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	sent = write(fd, word, strlen(word));
	ret = sent < 0 ? -errno : (size_t)sent != strlen(word) ? -EIO : 0;
	if (close(fd) && !ret)
		ret = -errno;
	if (!native_status(&s)) {
		if (!ret && (!native_console(&s) || strcmp(stage, s.stage) ||
			     s.qualified != (unsigned int)(action == KMS_PROBE)))
			ret = -EPROTO;
		printf("kms_probe=%s test=%s stage=%s error=%d cleanup=%d "
		       "qualified=%u owner=%s result=%d\n", ret ? "failed" : "ok",
		       word, s.stage, s.error, s.cleanup, s.qualified, s.owner, ret);
	} else if (!ret) {
		ret = -EIO;
	}
	return ret;
}

/* A GPU target never has a writable CPU map. Do not prepaint it.
 * The two CPU test frames are distinguishable even with padding. */
static int native_allocate(int fd, struct direct_frame *f, const struct direct_frame *first,
			   bool gpu)
{
	struct drm_mode_create_dumb dumb = { .width = BL_W, .height = BL_H, .bpp = 32 };
	struct drm_mode_map_dumb map = {0};
	struct drm_mode_fb_cmd2 fb = {
		.width = BL_W, .height = BL_H, .pixel_format = DRM_FORMAT_XRGB8888,
		.pitches = { BL_STRIDE },
	};
	uint32_t row[BL_STRIDE / 4] = {0};
	int ret;

	if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb))
		return -errno;
	if (!dumb.handle || (first && first->fb.handle == dumb.handle))
		return -EPROTO;
	f->fb.handle = dumb.handle;
	if (dumb.pitch != BL_STRIDE || dumb.size != DIRECT_BYTES)
		return -EPROTO;
	if (gpu) {
		struct drm_prime_handle prime = {
			.handle = dumb.handle, .flags = DRM_CLOEXEC | DRM_RDWR, .fd = -1,
		};

		if (ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime))
			return -errno;
		if (prime.fd < 3 || prime.fd == fd)
			return -EPROTO;
		f->prime = prime.fd;
	}
	map.handle = fb.handles[0] = dumb.handle;
	if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map))
		return -errno;
	if (!map.offset || map.offset > INT64_MAX - DIRECT_BYTES || map.offset % 4096 ||
	    (first && map.offset < first->fb.offset + DIRECT_BYTES &&
	     first->fb.offset < map.offset + DIRECT_BYTES))
		return -EPROTO;
	f->fb.offset = map.offset;
	f->map = mmap(NULL, DIRECT_BYTES, gpu ? PROT_READ : PROT_READ | PROT_WRITE,
		      MAP_SHARED, fd, (off_t)map.offset);
	if (f->map == MAP_FAILED)
		return -errno;
	if (!gpu) {
		for (unsigned int y = 0; y < BL_H; ++y) {
			ret = pattern_row(row, y, "bars");
			if (ret)
				return ret;
			if (first) {
				for (unsigned int x = 0; x < BL_W / 2; ++x) {
					uint32_t v = row[x];

					row[x] = row[BL_W - 1 - x];
					row[BL_W - 1 - x] = v;
				}
			}
			memcpy(f->map + y * BL_STRIDE, row, BL_STRIDE);
		}
		memset(f->map + BL_H * BL_STRIDE, 0, DIRECT_BYTES - BL_H * BL_STRIDE);
	}
	if (ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &fb))
		return -errno;
	if (!fb.fb_id || (first && first->fb.id == fb.fb_id))
		return -EPROTO;
	f->fb.id = fb.fb_id;
	return 0;
}

static int native_property(int fd, uint32_t type, uint32_t id,
			   const char *name, uint32_t *out)
{
	uint32_t ids[DIRECT_PROPERTIES] = {0};
	uint64_t values[DIRECT_PROPERTIES] = {0};
	struct drm_mode_obj_get_properties q = {
		.obj_id = id, .obj_type = type, .count_props = DIRECT_PROPERTIES,
		.props_ptr = (uintptr_t)ids, .prop_values_ptr = (uintptr_t)values,
	};
	uint32_t result = 0;

	if (ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &q))
		return -errno;
	if (!q.count_props || q.count_props > DIRECT_PROPERTIES)
		return -EPROTO;
	for (unsigned int i = 0; i < q.count_props; ++i) {
		struct drm_mode_get_property p = { .prop_id = ids[i] };

		if (!ids[i] || ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &p))
			return !ids[i] ? -EPROTO : -errno;
		if (p.prop_id != ids[i] || !memchr(p.name, 0, sizeof(p.name)))
			return -EPROTO;
		if (!strcmp(name, p.name)) {
			if (result)
				return -EPROTO;
			result = ids[i];
		}
	}
	*out = result;
	return result ? 0 : -ENOTSUP;
}

/* Discover plane/CRTC properties on this exact card. Each atomic attempt
 * carries the input sync_file from the G68 and asks DRM for a second,
 * independent output fence. Never reuse a failed submit. */
static int native_atomic(int fd, uint32_t crtc, uint32_t old_fb,
			 uint32_t fb, int fence, int *completion, uint64_t cookie)
{
	struct drm_set_client_cap cap = { .capability = DRM_CLIENT_CAP_ATOMIC, .value = 1 };
	uint32_t objects[2] = {0, crtc}, counts[2] = {2, 2}, props[4] = {0};
	uint64_t values[4] = { fb, (uint64_t)fence, 1, (uintptr_t)completion };
	struct drm_mode_get_plane_res res = {
		.plane_id_ptr = (uintptr_t)objects, .count_planes = 1,
	};
	struct drm_mode_get_plane plane = {0};
	struct drm_mode_atomic q = {
		.flags = DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK, .count_objs = 2,
		.objs_ptr = (uintptr_t)objects, .count_props_ptr = (uintptr_t)counts,
		.props_ptr = (uintptr_t)props, .prop_values_ptr = (uintptr_t)values,
		.user_data = cookie,
	};
	int ret;

	if (fence < 3 || *completion != -1)
		return -EINVAL;
	if (ioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &cap) ||
	    ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &res))
		return -errno;
	if (res.count_planes != 1 || !objects[0] || objects[0] == crtc)
		return -EPROTO;
	plane.plane_id = objects[0];
	if (ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &plane))
		return -errno;
	if (plane.plane_id != objects[0] || plane.crtc_id != crtc ||
	    plane.fb_id != old_fb || !(plane.possible_crtcs & 1))
		return -ESTALE;
	ret = native_property(fd, DRM_MODE_OBJECT_PLANE, objects[0], "FB_ID", &props[0]);
	if (!ret)
		ret = native_property(fd, DRM_MODE_OBJECT_PLANE, objects[0], "IN_FENCE_FD", &props[1]);
	if (!ret)
		ret = native_property(fd, DRM_MODE_OBJECT_CRTC, crtc, "ACTIVE", &props[2]);
	if (!ret)
		ret = native_property(fd, DRM_MODE_OBJECT_CRTC, crtc, "OUT_FENCE_PTR", &props[3]);
	if (ret)
		return ret;
	if (props[0] == props[1] || props[2] == props[3])
		return -EPROTO;
	if (ioctl(fd, DRM_IOCTL_MODE_ATOMIC, &q))
		return -errno;
	return *completion >= 3 && *completion != fd && *completion != fence ? 0 : -EPROTO;
}

static int native_out_fence(int fd)
{
#ifdef __linux__
	struct sync_fence_info point = {0};
	struct sync_file_info f = { .num_fences = 1, .sync_fence_info = (uintptr_t)&point };
	struct pollfd p = { .fd = fd, .events = POLLIN };
	int ret = poll(&p, 1, 250);

	if (ret < 0)
		return -errno;
	if (ret != 1 || p.revents != POLLIN)
		return -ETIMEDOUT;
	if (ioctl(fd, SYNC_IOC_FILE_INFO, &f))
		return -errno;
	return f.num_fences == 1 && f.status == 1 && point.status == 1 &&
	       point.timestamp_ns ? 0 : -EIO;
#else
	(void)fd;
	return -EOPNOTSUPP;
#endif
}

static int native_vblank(int fd, uint32_t crtc, int64_t *now, uint32_t *seq)
{
	union drm_wait_vblank v = { .request = {
		.type = _DRM_VBLANK_RELATIVE | _DRM_VBLANK_EVENT, .sequence = 2,
		.signal = (unsigned long)DIRECT_CLOCK_COOKIE,
	} };
	int ret = stamp(now);

	if (ret)
		return ret;
	if (ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &v))
		return -errno;
	return wait_event(fd, crtc, DIRECT_CLOCK_COOKIE, now, DRM_EVENT_VBLANK, seq);
}

/* Each presentation has its own receipt, independent from GETCRTC. */
static int native_presented(int fd, uint32_t crtc, uint32_t fb,
			    const struct direct_status *before, struct direct_status *after,
			    unsigned int frame, uint32_t sequence, bool gpu)
{
	unsigned int count = frame + 1;
	uint32_t copies = 0;
	int ret = check_front(fd, crtc, fb);

	if (!ret)
		ret = native_status(after);
	if (ret)
		return ret;
	if (strcmp(after->owner, "drm") || strcmp(after->stage, "active") ||
	    after->error || after->cleanup || !after->irq || !after->qualified ||
	    after->home != before->home || after->active < 0 || after->active > 2 ||
	    after->active == before->home ||
	    after->shows != before->shows + count ||
	    after->switches != before->switches + count ||
	    after->restores != before->restores ||
	    after->cancelled != before->cancelled ||
	    after->delivered != before->delivered + frame ||
	    after->vblanks < before->vblanks + 2U * count ||
	    after->receipt < before->receipt + 2U * count ||
	    (frame && (int32_t)(sequence - (uint32_t)after->receipt) < 0))
		return -EIO;
	if (gpu && frame && (after->maps != before->maps + 1U ||
	    after->unmaps != before->unmaps + 1U || after->fences != before->fences + 1U))
		return -EIO;
	/* The legacy display attribute is the independent fbdev owner. */
	{
		char text[512], *p;
		int owner, error, preview;
		int status = open(DISPLAY_STATUS, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
		ssize_t n;

		if (status < 0)
			return -errno;
		n = read(status, text, sizeof(text) - 1);
		close(status);
		if (n <= 0 || text[n-1] != '\n')
			return -EIO;
		text[n] = 0;
		p = strstr(text, " kms_front=");
		if (!p || sscanf(p, " kms_front=%1d kms_copies=%10u kms_error=%d preview=%1d",
				 &owner, &copies, &error, &preview) != 4 ||
		    owner != 1 || copies || error || preview)
			return -EIO;
	}
	return 0;
}

static int native_cleanup(int fd, struct direct_frame *f)
{
	struct drm_mode_destroy_dumb arg = { .handle = f->fb.handle };
	int ret = 0;

	if (f->map != MAP_FAILED && munmap(f->map, DIRECT_BYTES))
		ret = -errno;
	if (f->prime >= 0 && close(f->prime) && !ret)
		ret = -errno;
	if (f->fb.id && ioctl(fd, DRM_IOCTL_MODE_RMFB, &f->fb.id) && !ret)
		ret = -errno;
	if (arg.handle && ioctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &arg) && !ret)
		ret = -errno;
	return ret;
}

static int native_test(int fd, uint32_t connector, struct drm_mode_crtc *crtc,
		       enum kms_action action)
{
	struct direct_status begin = {0}, last = {0}, end = {0};
	struct direct_frame f[2] = {
		{ .map = MAP_FAILED, .prime = -1 }, { .map = MAP_FAILED, .prime = -1 },
	};
	struct drm_mode_crtc stop = { .crtc_id = crtc->crtc_id };
	bool gpu = action == KMS_MALI;
	unsigned int total = action == KMS_FLIP ? FRAME_COUNT : gpu ? 1 : 0;
	unsigned int done = 0;
	uint32_t seq = 0, copies = 0;
	int64_t now = 0;
	int fence = -1, output = -1;
	int release = 0, cleanup = 0, ret;
	const char *phase = "baseline";

	ret = native_status(&begin);
	if (!ret)
		ret = scanout_status(false, &copies);
	if (!ret && (!native_console(&begin) || !begin.qualified || copies))
		ret = -EAGAIN;
	if (!ret && gpu && (begin.delivered < FRAME_COUNT || !begin.restores))
		ret = -EAGAIN;
	if (!ret)
		ret = flip_caps(fd);
	if (ret)
		goto result;
	if (gpu) {
		struct drm_get_cap cap = { .capability = DRM_CAP_PRIME };

		if (ioctl(fd, DRM_IOCTL_GET_CAP, &cap) || !(cap.value & DRM_PRIME_CAP_EXPORT)) {
			ret = -EOPNOTSUPP;
			goto result;
		}
	}
	phase = "allocate";
	ret = native_allocate(fd, &f[0], NULL, false);
	if (!ret && total)
		ret = native_allocate(fd, &f[1], &f[0], gpu);
	if (ret)
		goto finish;
	phase = "initial";
	crtc->set_connectors_ptr = (uintptr_t)&connector;
	crtc->count_connectors = 1;
	crtc->fb_id = f[0].fb.id;
	crtc->mode_valid = 1;
	if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, crtc)) {
		ret = -errno;
		goto finish;
	}
	ret = native_presented(fd, crtc->crtc_id, f[0].fb.id, &begin, &last, 0, 0, gpu);
	if (ret)
		goto detach;
	phase = "vblank";
	ret = native_vblank(fd, crtc->crtc_id, &now, &seq);
	if (ret)
		goto detach;
	if (!total) {
		puts("Native bars. Confirm a stable full frame on the main screen.");
		sleep(3);
	}
	if (gpu) {
		phase = "gpu";
		ret = bl8000_gpu_render_prime(f[1].prime, f[1].map, DIRECT_BYTES, BL_STRIDE, &fence);
		if (ret)
			goto detach;
		if (fence < 3 || fence == fd || fence == f[1].prime) {
			ret = -EPROTO;
			goto detach;
		}
	}
	for (unsigned int i = 1; i <= total; i++) {
		int previous = last.active;
		struct drm_mode_crtc_page_flip req = {
			.crtc_id = crtc->crtc_id, .fb_id = f[i & 1].fb.id,
			.flags = DRM_MODE_PAGE_FLIP_EVENT, .user_data = COOKIE_BASE + i,
		};

		phase = "idle";
		ret = wait_flip(fd, crtc->crtc_id, 0, &now);
		if (ret)
			goto detach;
		phase = gpu ? "atomic" : "flip";
		if (gpu)
			ret = native_atomic(fd, crtc->crtc_id, f[0].fb.id,
					    f[1].fb.id, fence, &output, req.user_data);
		else if (ioctl(fd, DRM_IOCTL_MODE_PAGE_FLIP, &req))
			ret = -errno;
		if (ret)
			goto detach;
		phase = "event";
		ret = wait_event(fd, crtc->crtc_id, req.user_data, &now,
				 DRM_EVENT_FLIP_COMPLETE, &seq);
		if (!ret && gpu) {
			phase = "out-fence";
			ret = native_out_fence(output);
		}
		if (ret)
			goto detach;
		phase = "latch";
		ret = native_presented(fd, crtc->crtc_id, req.fb_id, &begin, &last, i, seq, gpu);
		if (!ret && last.active == previous)
			ret = -ESTALE;
		if (ret)
			goto detach;
		done++;
	}
	phase = "hold";
	if (gpu)
		sleep(3);
	ret = wait_flip(fd, crtc->crtc_id, 0, &now);
detach:
	if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &stop))
		release = -errno;
	else
		release = check_front(fd, crtc->crtc_id, 0);
	if (!ret && release) {
		ret = release;
		phase = "restore";
	}
finish:
	if (output >= 3 && output != fd && output != fence && output != f[1].prime && close(output))
		cleanup = -errno;
	if (fence >= 3 && fence != fd && fence != f[1].prime && close(fence) && !cleanup)
		cleanup = -errno;
	for (int i = 1; i >= 0; --i) {
		int rc = native_cleanup(fd, &f[i]);
		if (rc && !cleanup)
			cleanup = rc;
	}
	if (!ret && cleanup) {
		ret = cleanup;
		phase = "destroy";
	}
	for (int i = 0; i < 25; i++) {
		int rc = native_status(&end);

		if (rc || !end.buffers || end.error || end.cleanup)
			break;
		usleep(10000);
	}
	if (!ret) {
		phase = "return";
		ret = scanout_status(false, &copies);
		if (!ret && (native_status(&end) || !native_console(&end) ||
			     !end.qualified || strcmp(end.stage, "console") || copies ||
			     end.home != begin.home || end.restores != begin.restores + 1U ||
			     end.cancelled != begin.cancelled ||
			     end.delivered != begin.delivered + total ||
			     end.switches != begin.switches + total + 2U ||
			     end.shows != begin.shows + total + 1U))
			ret = -EIO;
	}
result:
	printf("native_test=%s kind=%s stage=%s result=%d done=%u expected=%u "
	       "sequence=%u copies=%u release=%d cleanup=%d\n",
	       ret ? "failed" : "ok", gpu ? "mali" : total ? "flip" : "bars",
	       ret ? phase : "console", ret, done, total, seq, copies, release, cleanup);
	return ret;
}
