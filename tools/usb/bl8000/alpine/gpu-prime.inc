// SPDX-License-Identifier: GPL-2.0-only
/* Private to gpu-frame.c. One native linear scanout, no intermediate
 * image or CPU paint. See Documentation/bl8000/gpu-prime.rst.
 */
#include <linux/dma-buf.h>
#include <linux/sync_file.h>

#define PRIME_TAG	UINT64_C(0x424c38305052494d)
#define PRIME_SYNC_TAG	UINT64_C(0x424c383046454e43)

_Static_assert(CARD_FRAME == 10723328U && CARD_FRAME / CARD_PAGE == 2618U &&
	       CARD_PIXELS == 90112U && CARD_MAX + 1U < 256U, "native GEM");
_Static_assert(sizeof(union kbase_ioctl_mem_import) == 24 &&
	       sizeof(struct base_external_resource) == 8 &&
	       sizeof(struct base_fence) == 8, "JM UMM interface");
_Static_assert(sizeof(struct dma_buf_sync) == 8 &&
	       sizeof(struct sync_file_info) == 56 &&
	       sizeof(struct sync_fence_info) == 80, "Linux 4.19 sync");
_Static_assert(BASE_JD_REQ_EXTERNAL_RESOURCES == 256 &&
	       BASE_EXT_RES_ACCESS_EXCLUSIVE == 1 && BASE_JD_DEP_TYPE_DATA == 1,
	       "JM resource ABI");

static int prime_cloexec(int fd)
{
	int flags;

	if (fd < 3)
		return -EBADF;
	flags = fcntl(fd, F_GETFD);
	if (flags < 0)
		return -errno;
	return flags & FD_CLOEXEC ? 0 : -EBADF;
}

/* Record CPU access with the exporter even though the existing mapping
 * belongs to the same application's DRM handle. Never request write
 * access. Only the idempotent cache-transition ioctl is restartable.
 */
static int prime_read_sync(int fd, uint64_t phase)
{
	struct dma_buf_sync sync = { .flags = DMA_BUF_SYNC_READ | phase };
	int64_t start = frame_now();

	if (start < 0)
		return -EIO;
	for (;;) {
		int ret = ioctl(fd, JM_REQUEST(DMA_BUF_IOCTL_SYNC), &sync);
		int64_t now;

		if (ret >= 0)
			return ret ? -EPROTO : 0;
		if (errno != EINTR && errno != EAGAIN)
			return -errno;
		now = frame_now();
		if (now < start || now - start >= EVENT_BUDGET_MS)
			return -ETIMEDOUT;
		if (poll(NULL, 0, 1) < 0 && errno != EINTR)
			return -errno;
	}
}

static int prime_pixels(int fd, const uint32_t *pixels, const struct card_plan *plan,
			bool before, struct frame_result *r)
{
	int release, ret = prime_read_sync(fd, DMA_BUF_SYNC_START);

	if (ret)
		return ret;
	if (before) {
		/* Reject stale chart tiles on a recycled or ambiguously owned
		 * frame. The DRM exporter hands out fresh, cleared storage.
		 */
		for (unsigned int y = 0; !ret && y < CARD_ROWS; y++)
			for (unsigned int x = 0; x < CARD_COLS; x++)
				if (pixels[(y * CARD_WIDTH + x) * CARD_TILE] ==
				    card_color[plan->ink[y][x]]) {
					ret = -ESTALE;
					break;
				}
	} else {
		/* All 1088 x 2464 pixels, including X=0xff, pitch padding and
		 * the four bottom rows. A producer event alone is insufficient.
		 */
		ret = card_compare(pixels, plan, CARD_HEIGHT);
	}
	release = prime_read_sync(fd, DMA_BUF_SYNC_END);
	if (release)
		record_cleanup(r, release);
	return ret ? ret : release;
}

/* +7c0690 calls kbase_mem_import, +7ba9d0/+7ba9f0 take the DMA-BUF
 * and attach it to the Mali device. The 64-bit UMM ioctl returns a
 * cookie. mmap consumes the cookie and creates a GPU VA, never a CPU
 * pointer to the pixels. CPU reads use the DRM mapping exclusively.
 */
static int prime_import(int fd, int prime_fd, void **gpu)
{
	const uint64_t flags = BASE_MEM_PROT_GPU_RD | BASE_MEM_PROT_GPU_WR |
			       BASE_MEM_IMPORT_SHARED;
	union kbase_ioctl_mem_import op = {
		.in = {
			.flags = flags, .type = BASE_MEM_IMPORT_TYPE_UMM,
			.phandle = (uintptr_t)&prime_fd,
		},
	};
	const uint64_t required = flags | BASE_MEM_NEED_MMAP | BASE_MEM_CACHED_CPU;
	int ret = ioctl(fd, JM_REQUEST(KBASE_IOCTL_MEM_IMPORT), &op);

	if (ret)
		return ret < 0 ? -errno : -EPROTO;
	if (op.out.va_pages != CARD_FRAME / CARD_PAGE ||
	    (op.out.flags & required) != required ||
	    (op.out.flags & ~(required | BASE_MEM_KERNEL_SYNC)) ||
	    op.out.gpu_va % CARD_PAGE || op.out.gpu_va < BASE_MEM_COOKIE_BASE ||
	    op.out.gpu_va >= BASE_MEM_COOKIE_BASE + 64ULL * CARD_PAGE)
		return -EPROTO;
	*gpu = mmap(NULL, CARD_FRAME, PROT_NONE, MAP_SHARED, fd, (off_t)op.out.gpu_va);
	if (*gpu == MAP_FAILED)
		return -errno;
	return !*gpu || (uintptr_t)*gpu % CARD_PAGE ? -EPROTO : 0;
}

static int prime_poll(int fd, int64_t deadline)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };

	for (;;) {
		int64_t now = frame_now();
		int ret;

		if (now < 0)
			return -EIO;
		if (now >= deadline)
			return -ETIMEDOUT;
		ret = poll(&p, 1, (int)(deadline - now));
		if (ret < 0 && errno == EINTR)
			continue;
		if (ret < 0)
			return -errno;
		if (!ret)
			return -ETIMEDOUT;
		return (p.revents & POLLIN) && !(p.revents & (POLLERR | POLLHUP | POLLNVAL)) ?
			0 : -EIO;
	}
}

/* In 4.19 sync_file_ioctl_fence_info(num_fences=0) reports only the
 * signalled bit even for a failed fence. Request the actual point. */
static int prime_fence(int fd, int fence, int64_t deadline)
{
	struct kbase_ioctl_fence_validate check = { .fd = fence };
	struct sync_fence_info point = { 0 };
	struct sync_file_info info = {
		.num_fences = 1, .sync_fence_info = (uintptr_t)&point,
	};
	int ret = prime_cloexec(fence);

	if (ret)
		return ret;
	ret = ioctl(fd, JM_REQUEST(KBASE_IOCTL_FENCE_VALIDATE), &check);
	if (ret)
		return ret < 0 ? -errno : -EPROTO;
	ret = prime_poll(fence, deadline);
	if (ret)
		return ret;
	ret = ioctl(fence, JM_REQUEST(SYNC_IOC_FILE_INFO), &info);
	if (ret)
		return ret < 0 ? -errno : -EPROTO;
	if (info.num_fences != 1 || info.status != 1 || point.status != 1 ||
	    !point.timestamp_ns || info.flags || point.flags ||
	    memcmp(point.driver_name, "mali", sizeof("mali")) ||
	    memcmp(point.obj_name, "mali.timeline", sizeof("mali.timeline")))
		return -EIO;
	return 0;
}

/* Only the last call contains two atoms. All prior, disjoint clears
 * already completed. The software fence depends on the last physical
 * fragment by DATA, so a failed job cannot produce a successful fence.
 * Both events must arrive, in either order, on this fresh JM context.
 */
static int prime_submit(int fd, int prime_fd, int stream, uint8_t *arena, void *gpu,
			unsigned int i, int64_t deadline, struct frame_result *r,
			int *fence)
{
	struct base_external_resource target = {
		.ext_resource = (uintptr_t)gpu | BASE_EXT_RES_ACCESS_EXCLUSIVE,
	};
	struct base_fence sync = { .basep = { .fd = -1, .stream_fd = stream } };
	struct base_jd_atom atoms[2] = { 0 };
	bool final = i + 1U == r->planned;
	struct kbase_ioctl_job_submit submit = {
		.addr = (uintptr_t)atoms, .nr_atoms = final ? 2U : 1U,
		.stride = sizeof(atoms[0]),
	};
	int64_t now = frame_now(), end;
	unsigned int pending = final ? 3U : 1U;
	int ret;

	if (i >= CARD_MAX || i >= r->planned || r->in_flight || *fence != -1)
		return -EINVAL;
	if (now < 0 || now >= deadline)
		return -ETIMEDOUT;
	end = now + EVENT_BUDGET_MS;
	if (end > deadline)
		end = deadline;
	atoms[0].jc = (uintptr_t)(arena + CARD_COMMANDS + i * CARD_JOB_BYTES);
	atoms[0].seq_nr = atoms[0].udata.blob[1] = i + 1U;
	atoms[0].udata.blob[0] = PRIME_TAG;
	atoms[0].atom_number = (base_atom_id)(i + 1U);
	atoms[0].prio = BASE_JD_PRIO_LOW;
	atoms[0].core_req = BASE_JD_REQ_FS | BASE_JD_REQ_EXTERNAL_RESOURCES;
	atoms[0].nr_extres = 1;
	atoms[0].extres_list = (uintptr_t)&target;
	if (final) {
		atoms[1].jc = (uintptr_t)&sync;
		atoms[1].seq_nr = atoms[1].udata.blob[1] = i + 2U;
		atoms[1].udata.blob[0] = PRIME_SYNC_TAG;
		atoms[1].atom_number = (base_atom_id)(i + 2U);
		atoms[1].prio = BASE_JD_PRIO_LOW;
		atoms[1].core_req = BASE_JD_REQ_SOFT_FENCE_TRIGGER;
		atoms[1].pre_dep[0].atom_id = atoms[0].atom_number;
		atoms[1].pre_dep[0].dependency_type = BASE_JD_DEP_TYPE_DATA;
	}
	r->step = "submit";
	r->in_flight = true;
	r->event = 0;
	ret = ioctl(fd, JM_REQUEST(KBASE_IOCTL_JOB_SUBMIT), &submit);
	/* Even an interrupted submission can have installed its sync fd. */
	if (final && sync.basep.fd >= 3 && sync.basep.fd != stream &&
	    sync.basep.fd != fd && sync.basep.fd != prime_fd)
		*fence = sync.basep.fd;
	if (ret)
		return ret < 0 ? -errno : -EPROTO;
	r->submitted++;
	r->step = "wait";
	while (pending) {
		struct base_jd_event_v2 ev = { 0 };
		unsigned int id;
		ssize_t n;

		ret = prime_poll(fd, end);
		if (ret)
			return ret;
		n = read(fd, &ev, sizeof(ev));
		if (n < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (n < 0)
			return -errno;
		r->step = "event";
		id = (unsigned int)ev.atom_number - (i + 1U);
		if (n != (ssize_t)sizeof(ev) || id >= (final ? 2U : 1U) ||
		    !(pending & (1U << id)) ||
		    ev.udata.blob[0] != atoms[id].udata.blob[0] ||
		    ev.udata.blob[1] != atoms[id].udata.blob[1])
			return -EPROTO;
		pending &= ~(1U << id);
		r->in_flight = pending != 0;
		r->event = ev.event_code;
		if (ev.event_code != BASE_JD_EVENT_DONE)
			return -EIO;
		if (!id)
			r->completed++;
	}
	if (final) {
		r->step = "fence";
		if (*fence < 0 || sync.basep.stream_fd != stream)
			return -EPROTO;
		ret = prime_fence(fd, *fence, end);
		if (ret)
			return ret;
	}
	now = frame_now();
	return now < 0 || now >= end ? -ETIMEDOUT : 0;
}

int bl8000_gpu_render_prime(int prime_fd, void *drm_map, size_t bytes,
			    uint32_t pitch, int *out_fence)
{
	struct kbase_ioctl_stream_create create = { .name = "bl8000-prime" };
	struct frame_result r = { .step = "profile" };
	struct card_plan plan;
	struct utsname u;
	struct stat st;
	uint32_t before = 0, after = 0;
	void *tracking = MAP_FAILED, *gpu = MAP_FAILED;
	uint8_t *arena = MAP_FAILED;
	int fd = -1, stream = -1, fence = -1, ret = -EINVAL;
	int64_t now;
	unsigned int imported = 0, completed_sync = 0, detached = 0;

	if (!out_fence)
		return -EINVAL;
	*out_fence = -1;
	if (!drm_map || drm_map == MAP_FAILED || (uintptr_t)drm_map % CARD_PAGE ||
	    (uintptr_t)drm_map > UINTPTR_MAX - CARD_FRAME ||
	    bytes != CARD_FRAME || pitch != BL_STRIDE)
		goto done;
	ret = -ENODEV;
	if (getuid() || geteuid() || uname(&u) || strcmp(u.release, BL8000_KERNEL) ||
	    strcmp(u.machine, "aarch64") || sysconf(_SC_PAGESIZE) != CARD_PAGE)
		goto done;
	if (prctl(PR_SET_DUMPABLE, 0)) {
		ret = -errno;
		goto done;
	}
	r.step = "prime";
	ret = prime_cloexec(prime_fd);
	if (ret)
		goto done;
	if (fstat(prime_fd, &st)) {
		ret = -errno;
		goto done;
	}
	if (st.st_size != CARD_FRAME) {
		ret = -ERANGE;
		goto done;
	}
	r.step = "power";
	ret = frame_power(false);
	if (!ret)
		ret = frame_visible();
	if (ret)
		goto done;
	r.step = "plan";
	ret = card_plan_build(&plan);
	if (ret)
		goto done;
	r.planned = plan.count;
	r.step = "fresh";
	ret = prime_pixels(prime_fd, drm_map, &plan, true, &r);
	if (ret)
		goto done;
	fd = gpu_frame_context(&r.step);
	if (fd < 0) {
		ret = fd;
		goto done;
	}
	r.step = "tracking";
	tracking = mmap(NULL, CARD_PAGE, PROT_NONE, MAP_SHARED, fd, BASE_MEM_MAP_TRACKING_HANDLE);
	if (tracking == MAP_FAILED) {
		ret = -errno;
		goto done;
	}
	r.step = "stream";
	stream = ioctl(fd, JM_REQUEST(KBASE_IOCTL_STREAM_CREATE), &create);
	if (stream < 0) {
		ret = -errno;
		goto done;
	}
	ret = prime_cloexec(stream);
	if (ret)
		goto done;
	r.step = "import";
	ret = prime_import(fd, prime_fd, &gpu);
	if (ret)
		goto done;
	imported = 1;
	r.step = "allocation";
	ret = frame_alloc(fd, CARD_PIXELS, &arena);
	if (ret)
		goto done;
	r.step = "descriptors";
	ret = card_descriptors(arena, &plan, (uintptr_t)gpu, bytes);
	if (ret)
		goto done;
	r.step = "upload";
	ret = frame_sync(fd, arena, BASE_SYNCSET_OP_MSYNC, 0, CARD_PIXELS);
	if (ret)
		goto done;
	r.step = "epoch";
	ret = frame_epoch(fd, &before);
	if (ret)
		goto done;
	now = frame_now();
	if (now < 0) {
		ret = -EIO;
		goto done;
	}
	for (unsigned int i = 0; i < plan.count; ++i) {
		if (!(i % 8U)) {
			r.step = "guard";
			ret = frame_power(true);
			if (!ret)
				ret = frame_visible();
			if (ret)
				goto done;
		}
		ret = prime_submit(fd, prime_fd, stream, arena, gpu, i,
				   now + FRAME_BUDGET_MS, &r, &fence);
		if (ret)
			goto done;
	}
	r.step = "fence";
	if (!r.planned || r.completed != r.planned || r.submitted != r.planned ||
	    r.in_flight || fence < 3) {
		ret = -EPROTO;
		goto done;
	}
	completed_sync = 1;
	r.step = "commands";
	ret = frame_sync(fd, arena, BASE_SYNCSET_OP_CSYNC, 0, CARD_PIXELS);
	if (ret)
		goto done;
	for (unsigned int i = CARD_BEFORE; i < CARD_PIXELS; ++i)
		if (arena[i] != CARD_CANARY) {
			ret = -EILSEQ;
			goto done;
		}
	r.guards = 1;
	r.step = "epoch";
	ret = frame_epoch(fd, &after);
	if (!ret && before != after)
		ret = -ESTALE;
	if (!ret)
		r.step = "release";
done:
	if (r.in_flight) {
		/* The dedicated phone process must now exit. Let Kbase drain
		 * the in-flight resources through its process-exit teardown.
		 * No KMS flip, retry, CPU sync or explicit unmap of live jobs.
		 */
		record_cleanup(&r, -EINPROGRESS);
	} else {
		if (arena != MAP_FAILED && munmap(arena, CARD_PIXELS))
			record_cleanup(&r, -errno);
		if (gpu != MAP_FAILED && munmap(gpu, CARD_FRAME))
			record_cleanup(&r, -errno);
		if (tracking != MAP_FAILED && munmap(tracking, CARD_PAGE))
			record_cleanup(&r, -errno);
	}
	if (stream >= 0 && close(stream))
		record_cleanup(&r, -errno);
	if (fd >= 0 && close(fd))
		record_cleanup(&r, -errno);
	if (!ret && r.cleanup)
		ret = r.cleanup;
	if (!ret) {
		r.step = "detach";
		ret = frame_power(false);
		if (!ret)
			ret = frame_visible();
		if (!ret) {
			/* A successful begin requires that the exporter no longer
			 * has a device writer. Read the original GEM in place. */
			r.step = "readback";
			ret = prime_pixels(prime_fd, drm_map, &plan, false, &r);
			if (!ret) {
				detached = 1;
				r.pixels = 1;
				*out_fence = fence;
				fence = -1;
			}
		}
	}
	if (fence >= 0 && close(fence))
		record_cleanup(&r, -errno);
	printf("gpu_prime=%s stage=%s result=%d renderer=jm-fragment "
	       "imported=%u planned=%u submitted=%u completed=%u event=%u "
	       "pending=%u fence=%u guards=%u detached=%u pixels=%u cleanup=%d\n",
	       ret ? "failed" : "ok", ret ? r.step : "verified", ret,
	       imported, r.planned, r.submitted, r.completed, r.event,
	       r.in_flight ? 1U : 0U, completed_sync, r.guards, detached, r.pixels,
	       r.cleanup);
	return ret;
}
