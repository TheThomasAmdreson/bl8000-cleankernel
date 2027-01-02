// SPDX-License-Identifier: GPL-2.0-only
/* Explicit Alpine tests of Valhall v9 fragment clears. Only the separate
 * native KMS test may hand in a local, freshly allocated PRIME buffer.
 * The legacy preview continues to render exclusively into private storage.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#include "phone.h"
#include "gpu-prime.h"

#if defined(__linux__) && defined(__aarch64__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#include "char-node.h"
#include "gpu-jm.h"
#include "gpu-chart.h"
#include "../../../../drivers/gpu/mediatek/bl8000/jm/include/uapi/gpu/arm/midgard/mali_base_kernel.h"

#define GPU_SYS "/sys/kernel/bl8000_gpu/"
#define LCD_SYS "/sys/kernel/bl8000_display/"
#define PWM_SYS "/sys/class/backlight/bl8000/"
#define PREVIEW_DEV "/dev/bl8000-preview"
#define PREVIEW_SYS "/sys/class/misc/bl8000-preview"
#define FRAME_TAG UINT64_C(0x424c383030304650)
#define FRAME_BUDGET_MS 5000
#define EVENT_BUDGET_MS 1500
#define DISPLAY_MS 5000

_Static_assert(sizeof(void *) == 8 && sizeof(off_t) == 8, "AArch64 userspace");
_Static_assert(BASE_UK_VERSION_MAJOR == 11 && BASE_UK_VERSION_MINOR == 38, "kbase 11.38");
_Static_assert(sizeof(struct base_jd_atom) == 64 &&
	       offsetof(struct base_jd_atom, jc) == 8 &&
	       offsetof(struct base_jd_atom, atom_number) == 48 &&
	       offsetof(struct base_jd_atom, core_req) == 52, "local JM v3 atom");
_Static_assert(sizeof(struct base_jd_event_v2) == 24 &&
	       offsetof(struct base_jd_event_v2, udata) == 8, "JM event");
_Static_assert(sizeof(struct kbase_ioctl_job_submit) == 16 &&
	       sizeof(union kbase_ioctl_mem_alloc) == 32 &&
	       sizeof(struct kbase_ioctl_mem_sync) == 32, "JM requests");
_Static_assert(BASE_SYNCSET_OP_MSYNC == 1 && BASE_SYNCSET_OP_CSYNC == 2,
	       "use kbase_sync_now operation codes");
_Static_assert(BASE_JD_REQ_FS == 1 && BASE_JD_EVENT_DONE == 1, "fragment event");

struct frame_result {
	const char *step;
	unsigned int planned, submitted, completed, event, pixels, guards;
	unsigned int shown, released, slots, match;
	bool in_flight;
	int cleanup;
};

struct screen_state {
	unsigned int shows, preview, match, slots;
};

static int64_t frame_now(void)
{
	struct timespec t;

	if (clock_gettime(CLOCK_BOOTTIME, &t))
		return -1;
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int read_line(const char *path, char *line, size_t cap)
{
	int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	ssize_t n;
	int err;

	if (fd < 0)
		return -errno;
	n = read(fd, line, cap - 1);
	err = errno;
	close(fd);
	if (n < 0)
		return -err;
	if (n < 2 || (size_t)n == cap - 1 || line[n - 1] != '\n' ||
	    memchr(line, 0, n) || memchr(line, '\n', n - 1))
		return -EPROTO;
	line[n - 1] = 0;
	return 0;
}

/* Only an existing minimum-frequency session. The caller acquires power.
 * Never take ownership of another client or change the clock policy.
 */
static int frame_power(bool client)
{
	static const char idle[] = "state=armed mode=min clients=0 ";
	static const char live[] = "state=active mode=min clients=1 ";
	const char *state = client ? live : idle;
	char line[1024];
	int ret = read_line(GPU_SYS "state", line, sizeof(line));

	if (ret)
		return ret;
	if (strncmp(line, state, strlen(state)) ||
	    !strstr(line, " khz=385000 ceiling_khz=385000 ") ||
	    !strstr(line, " error=0 cleanup_error=0 ") ||
	    !strstr(line, " power_step=ready "))
		return -EBUSY;
	ret = read_line(GPU_SYS "limits", line, sizeof(line));
	if (ret)
		return ret;
	if (strncmp(line, "thermal_valid=1 ", sizeof("thermal_valid=1 ") - 1) ||
	    !strstr(line, " inhibit=0 error=0 "))
		return -EHOSTDOWN;
	return 0;
}

static int frame_visible(void)
{
	char s[32];
	int ret = read_line(PWM_SYS "bl_power", s, sizeof(s));

	if (ret)
		return ret;
	if (strcmp(s, "0"))
		return -EHOSTDOWN;
	ret = read_line(PWM_SYS "actual_brightness", s, sizeof(s));
	if (ret)
		return ret;
	return parse_level(s) > 0 ? 0 : -EHOSTDOWN;
}

/* The console shadow is never opened for writing. The existing preview
 * owner rejects KMS and competing previews under the kernel scan lock.
 */
static int screen_read(struct screen_state *s)
{
	static const char active[] = "stage=active result=0 link=0 ";
	char line[1024], stage[24];
	const char *tail;
	unsigned int front, count, start, write_done, retired, moving, route, rdma;
	int err, ret = read_line(LCD_SYS "status", line, sizeof(line));

	if (ret)
		return ret;
	tail = strstr(line, " kms_front=");
	if (strncmp(line, active, sizeof(active) - 1) || !tail ||
	    sscanf(tail, " kms_front=%1u kms_copies=%10u kms_error=%d preview=%1u shows=%10u match=%x",
		   &front, &count, &err, &s->preview, &s->shows, &s->match) != 6)
		return -EPROTO;
	if (front || err)
		return -EBUSY;
	ret = read_line(LCD_SYS "planes", line, sizeof(line));
	if (ret)
		return ret;
	if (sscanf(line, "stage=%23s err=0 status=live start=%u slots=%x write=%u retired=%u "
		   "motion=%u route=%x rdma=%x", stage, &start, &s->slots, &write_done,
		   &retired, &moving, &route, &rdma) != 8 ||
	    !strstr(line, " dim=1080,2460 ") || (s->slots != 1 && s->slots != 4) ||
	    moving != 1 || route != 9 || rdma != 1)
		return -ENOLINK;
	if ((start == 2 && write_done == 1 && retired == 1 && !strcmp(stage, "linux")) ||
	    (start == 1 && !write_done && !retired && !strcmp(stage, "single")))
		return 0;
	return -ENOLINK;
}

static int frame_sync(int fd, uint8_t *arena, uint8_t type, size_t offset, size_t bytes)
{
	struct kbase_ioctl_mem_sync op = {
		.handle = (uintptr_t)arena, .user_addr = (uintptr_t)(arena + offset),
		.size = bytes, .type = type,
	};
	int ret;

	if (!bytes || offset > CARD_BYTES || bytes > CARD_BYTES - offset ||
	    offset % CARD_PAGE || bytes % CARD_PAGE)
		return -EINVAL;
	ret = ioctl(fd, JM_REQUEST(KBASE_IOCTL_MEM_SYNC), &op);
	return ret < 0 ? -errno : ret ? -EPROTO : 0;
}

static int frame_epoch(int fd, uint32_t *v)
{
	struct kbase_ioctl_disjoint_query op = {0};
	int ret = ioctl(fd, JM_REQUEST(KBASE_IOCTL_DISJOINT_QUERY), &op);

	if (ret)
		return ret < 0 ? -errno : -EPROTO;
	*v = op.counter;
	return 0;
}

static int frame_alloc(int fd, size_t bytes, uint8_t **arena)
{
	const uint64_t needed = BASE_MEM_PROT_CPU_RD | BASE_MEM_PROT_CPU_WR |
		BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR | BASE_MEM_SAME_VA;
	union kbase_ioctl_mem_alloc op = {
		.in = {
			.va_pages = bytes / CARD_PAGE, .commit_pages = bytes / CARD_PAGE,
			.flags = needed | BASE_MEM_CACHED_CPU,
		},
	};
	int ret;
	void *p;

	if (bytes != CARD_BYTES && bytes != CARD_PIXELS)
		return -EINVAL;
	ret = ioctl(fd, JM_REQUEST(KBASE_IOCTL_MEM_ALLOC), &op);
	if (ret)
		return ret < 0 ? -errno : -EPROTO;
	/* Only a native SAME_VA cookie from this context. An unconsumed
	 * cookie is reclaimed on context close. Never map a raw GPU address.
	 */
	if ((op.out.flags & needed) != needed ||
	    (op.out.flags & ~(needed | BASE_MEM_CACHED_CPU | BASE_MEM_NEED_MMAP |
			      BASE_MEM_KERNEL_SYNC)) ||
	    op.out.gpu_va % CARD_PAGE || op.out.gpu_va < BASE_MEM_COOKIE_BASE ||
	    op.out.gpu_va >= BASE_MEM_COOKIE_BASE + 64ULL * CARD_PAGE)
		return -EPROTO;
	p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)op.out.gpu_va);
	if (p == MAP_FAILED)
		return -errno;
	*arena = p;
	return 0;
}

static int frame_submit(int fd, uint8_t *arena, unsigned int i, int64_t deadline,
			struct frame_result *result)
{
	struct base_jd_atom atom = { 0 };
	struct base_jd_event_v2 event = { 0 };
	struct kbase_ioctl_job_submit submit = {
		.addr = (uintptr_t)&atom, .nr_atoms = 1, .stride = sizeof(atom),
	};
	struct pollfd file = { .fd = fd, .events = POLLIN };
	int64_t now, end;
	int ret;

	if (i >= result->planned || i >= CARD_MAX || result->in_flight)
		return -EINVAL;
	now = frame_now();
	if (now < 0 || now >= deadline)
		return -ETIMEDOUT;
	end = now + EVENT_BUDGET_MS;
	if (end > deadline)
		end = deadline;
	atom.seq_nr = i + 1U;
	atom.jc = (uintptr_t)(arena + CARD_COMMANDS + i * CARD_JOB_BYTES);
	atom.udata.blob[0] = FRAME_TAG;
	atom.udata.blob[1] = i + 1U;
	atom.atom_number = (base_atom_id)(i + 1U);
	atom.prio = BASE_JD_PRIO_LOW;
	atom.core_req = BASE_JD_REQ_FS;
	result->step = "submit";
	result->in_flight = true;
	result->event = 0;
	ret = ioctl(fd, JM_REQUEST(KBASE_IOCTL_JOB_SUBMIT), &submit);
	if (ret)
		return ret < 0 ? -errno : -EPROTO;
	++result->submitted;
	result->step = "wait";
	for (;;) {
		ssize_t n;

		now = frame_now();
		if (now < 0 || now >= end)
			return -ETIMEDOUT;
		ret = poll(&file, 1, (int)(end - now));
		if (ret < 0 && errno == EINTR)
			continue;
		if (ret < 0)
			return -errno;
		if (!ret)
			return -ETIMEDOUT;
		if (!(file.revents & POLLIN) || (file.revents & (POLLHUP | POLLERR | POLLNVAL)))
			return -EIO;
		n = read(fd, &event, sizeof(event));
		if (n < 0 && (errno == EAGAIN || errno == EINTR))
			continue;
		if (n < 0)
			return -errno;
		if (n != (ssize_t)sizeof(event))
			return -EPROTO;
		break;
	}
	result->step = "event";
	if (event.atom_number != atom.atom_number || event.udata.blob[0] != FRAME_TAG ||
	    event.udata.blob[1] != i + 1U)
		return -EPROTO;
	result->event = event.event_code;
	result->in_flight = false;
	if (event.event_code != BASE_JD_EVENT_DONE)
		return -EIO;
	now = frame_now();
	if (now < 0 || now >= end)
		return -ETIMEDOUT;
	++result->completed;
	return 0;
}

static void record_cleanup(struct frame_result *result, int ret)
{
	if (ret && !result->cleanup)
		result->cleanup = ret;
}

static int frame_render(struct frame_result *result, uint8_t *out)
{
	struct card_plan plan;
	void *tracking = MAP_FAILED;
	uint8_t *arena = MAP_FAILED;
	uint32_t before = 0, after = 0;
	int64_t begin;
	int ret, fd;

	result->step = "plan";
	ret = card_plan_build(&plan);
	if (ret)
		return ret;
	result->planned = plan.count;
	fd = gpu_frame_context(&result->step);
	if (fd < 0)
		return fd;
	result->step = "tracking";
	tracking = mmap(NULL, CARD_PAGE, PROT_NONE, MAP_SHARED, fd, BASE_MEM_MAP_TRACKING_HANDLE);
	if (tracking == MAP_FAILED) {
		ret = -errno;
		goto done;
	}
	result->step = "allocation";
	ret = frame_alloc(fd, CARD_BYTES, &arena);
	if (ret)
		goto done;
	result->step = "descriptors";
	ret = card_encode(arena, &plan);
	if (ret)
		goto done;
	result->step = "upload";
	ret = frame_sync(fd, arena, BASE_SYNCSET_OP_MSYNC, 0, CARD_BYTES);
	if (ret)
		goto done;
	result->step = "epoch";
	ret = frame_epoch(fd, &before);
	if (ret)
		goto done;
	begin = frame_now();
	if (begin < 0) {
		ret = -EIO;
		goto done;
	}
	for (unsigned int i = 0; i < plan.count; ++i) {
		if (!(i % 8U)) {
			result->step = "guard";
			ret = frame_power(true);
			if (!ret)
				ret = frame_visible();
			if (ret)
				goto done;
		}
		ret = frame_submit(fd, arena, i, begin + FRAME_BUDGET_MS, result);
		if (ret)
			goto done;
		if (!i) {
			/* The top band is a complete, page-aligned, disjoint
			 * region. Do not submit any more jobs if it failed.
			 */
			unsigned int rows = plan.rect[0].h * CARD_TILE;

			result->step = "first-band";
			ret = frame_sync(fd, arena, BASE_SYNCSET_OP_CSYNC,
					 CARD_PIXELS, rows * BL_STRIDE);
			if (!ret)
				ret = card_pixels(arena, &plan, rows);
			if (ret)
				goto done;
		}
	}
	result->step = "download";
	ret = frame_sync(fd, arena, BASE_SYNCSET_OP_CSYNC, 0, CARD_BYTES);
	if (ret)
		goto done;
	result->step = "epoch";
	ret = frame_epoch(fd, &after);
	if (!ret && before != after)
		ret = -ESTALE;
	if (ret)
		goto done;
	result->step = "borders";
	ret = card_guards(arena);
	if (ret)
		goto done;
	result->guards = 1;
	result->step = "pixels";
	ret = card_pixels(arena, &plan, CARD_HEIGHT);
	if (ret)
		goto done;
	result->pixels = 1;
	/* Only copy the GPU result. No generated reference image, CPU
	 * renderer, or substitution of another display path on failure.
	 */
	memcpy(out, arena + CARD_PIXELS, CARD_VISIBLE);
	result->step = "release";
done:
	if (result->in_flight) {
		/* A lost submit reply or unmatched event leaves ownership
		 * uncertain. Do not munmap active buffers. This is the last
		 * action of a dedicated command. Use the PF_EXITING teardown
		 * in kbase_cpu_vm_close and let kbase destroy the context.
		 */
		record_cleanup(result, -EINPROGRESS);
	} else {
		if (arena != MAP_FAILED && munmap(arena, CARD_BYTES))
			record_cleanup(result, -errno);
		if (tracking != MAP_FAILED && munmap(tracking, CARD_PAGE))
			record_cleanup(result, -errno);
	}
	if (close(fd))
		record_cleanup(result, -errno);
	return ret ? ret : result->cleanup;
}

static int frame_show(struct frame_result *result, int fd, const uint8_t *picture,
		      unsigned int initial)
{
	struct screen_state s = { 0 };
	int64_t start, now;
	int ret;
	ssize_t n;

	result->step = "pre-present";
	ret = frame_power(false);
	if (!ret)
		ret = frame_visible();
	if (!ret)
		ret = screen_read(&s);
	if (ret)
		return ret;
	if (s.preview || s.shows != initial || s.slots != result->slots)
		return -ESTALE;
	result->step = "present";
	n = write(fd, picture, CARD_VISIBLE);
	if (n != (ssize_t)CARD_VISIBLE)
		return n < 0 ? -errno : -EIO;
	result->shown = 1;
	result->step = "preview";
	ret = screen_read(&s);
	if (ret)
		return ret;
	if (s.preview != 1 || s.shows != initial + 1 || s.slots != result->slots)
		return -EPROTO;
	start = frame_now();
	if (start < 0)
		return -EIO;
	while ((now = frame_now()) >= start && now - start < DISPLAY_MS) {
		int ms = (int)(DISPLAY_MS - (now - start));

		if (poll(NULL, 0, ms < 250 ? ms : 250) < 0)
			return -errno;
		ret = frame_visible();
		if (!ret)
			ret = frame_power(false);
		if (ret)
			return ret;
	}
	return now < start ? -EIO : 0;
}

int gpu_frame(void)
{
	struct utsname u;
	struct stat before, current;
	struct frame_result r = { .step = "profile" };
	struct screen_state s = { 0 };
	uint8_t *picture = NULL;
	unsigned int initial = 0;
	int lock = -1, preview = -1, ret = -ENODEV;

	if (getuid() || geteuid())
		return 2;
	if (uname(&u) || strcmp(u.release, BL8000_KERNEL) ||
	    strcmp(u.machine, "aarch64") || sysconf(_SC_PAGESIZE) != CARD_PAGE)
		goto end;
	if (prctl(PR_SET_DUMPABLE, 0)) {
		ret = -errno;
		goto end;
	}
	r.step = "lock";
	lock = open(RUN "preview.lock", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB)) {
		ret = -errno;
		goto end;
	}
	r.step = "screen";
	ret = frame_visible();
	if (!ret)
		ret = screen_read(&s);
	if (ret)
		goto end;
	if (s.preview || s.shows == UINT32_MAX) {
		ret = -EBUSY;
		goto end;
	}
	initial = s.shows;
	r.slots = s.slots;
	r.step = "preview-node";
	ret = bl_wait_char_node(PREVIEW_DEV, PREVIEW_SYS, 1000, &before);
	if (ret)
		goto end;
	preview = open(PREVIEW_DEV, O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
	if (preview < 0) {
		ret = -errno;
		goto end;
	}
	if (fstat(preview, &current) || before.st_dev != current.st_dev ||
	    before.st_ino != current.st_ino || before.st_rdev != current.st_rdev ||
	    current.st_uid || current.st_gid || (current.st_mode & 07777) != 0600) {
		ret = -ESTALE;
		goto end;
	}
	r.step = "power";
	ret = frame_power(false);
	if (ret)
		goto end;
	r.step = "staging";
	picture = malloc(CARD_VISIBLE);
	if (!picture) {
		ret = -ENOMEM;
		goto end;
	}
	ret = frame_render(&r, picture);
	if (!ret)
		ret = frame_show(&r, preview, picture, initial);
end:
	if (preview >= 0 && close(preview))
		record_cleanup(&r, -errno);
	if (r.shown) {
		int post = screen_read(&s);

		if (!post && (s.preview || s.shows != initial + 1 || s.slots != r.slots))
			post = -ESTALE;
		if (post)
			record_cleanup(&r, post);
		else {
			r.released = 1;
			r.match = s.match;
			if (!ret && r.match != r.slots) {
				r.step = "readback";
				ret = -EILSEQ;
			}
		}
	}
	free(picture);
	if (lock >= 0 && close(lock))
		record_cleanup(&r, -errno);
	if (!ret && r.cleanup) {
		r.step = "cleanup";
		ret = r.cleanup;
	}
	if (!ret && (!r.planned || r.submitted != r.planned || r.completed != r.planned ||
		     !r.pixels || !r.guards || !r.shown || !r.released || r.match != r.slots))
		ret = -EPROTO;
	printf("gpu_frame=%s stage=%s result=%d renderer=jm-fragment planned=%u "
	       "submitted=%u completed=%u event=%u pending=%u pixels=%u guards=%u "
	       "shown=%u released=%u slots=%u match=%u cleanup=%d\n",
	       ret ? "failed" : "ok", ret ? r.step : "verified", ret, r.planned,
	       r.submitted, r.completed, r.event, r.in_flight ? 1U : 0U, r.pixels, r.guards,
	       r.shown, r.released, r.slots, r.match, r.cleanup);
	return ret ? 1 : 0;
}

#include "gpu-prime.inc"
#else
int bl8000_gpu_render_prime(int prime_fd, void *drm_map, size_t bytes,
			    uint32_t pitch, int *out_fence)
{
	(void)prime_fd;
	(void)drm_map;
	(void)bytes;
	(void)pitch;
	if (out_fence)
		*out_fence = -1;
	return -EOPNOTSUPP;
}

int gpu_frame(void)
{
	fputs("The Mali frame requires little-endian AArch64 Linux.\n", stderr);
	return 1;
}
#endif
