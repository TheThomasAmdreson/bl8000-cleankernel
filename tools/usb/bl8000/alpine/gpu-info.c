// SPDX-License-Identifier: GPL-2.0
/*
 * BL8000 native userspace, kbase JM 11.38. Four typed DDK requests, a
 * read-only file, no job submission and no GPU memory requests.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "phone.h"

#if defined(__linux__) && defined(__aarch64__)
#include <sys/ioctl.h>
#include <sys/sysmacros.h>
#include "char-node.h"

/* musl defines its own ioctl encoders. Let the included Linux UAPI
 * provide the encoders in this translation unit without redefinitions.
 */
#if defined(_IOC) && !defined(_IOC_TYPECHECK)
#undef _IOC
#undef _IO
#undef _IOR
#undef _IOW
#undef _IOWR
#endif
#if defined(__GLIBC__)
#define JM_REQUEST(cmd) ((unsigned long)(cmd))
#else
/* Linux musl declares ioctl(int, int, ...). Keep all 32 request bits. */
#define JM_REQUEST(cmd) ((int)(unsigned int)(cmd))
#endif

#define MALI_USE_CSF 0
#include "../../../../drivers/gpu/mediatek/bl8000/jm/include/uapi/gpu/arm/midgard/mali_kbase_ioctl.h"

#define INFO_NODE	"/dev/mali0"
#define INFO_CLASS	"/sys/class/misc/mali0"
#define INFO_PLATFORM	"/sys/bus/platform/drivers/mali"
#define INFO_OF		"/sys/firmware/devicetree/base/mali@13000000"
#define INFO_DDK	"K:r32p1-00bet5(GPL)"
/* jm/mali_base_jm_kernel.h, BASE_CONTEXT_SYSTEM_MONITOR_SUBMIT_DISABLED. */
#define INFO_NO_SUBMIT	(UINT32_C(1) << 1)

_Static_assert(BASE_UK_VERSION_MAJOR == 11 && BASE_UK_VERSION_MINOR == 38,
	       "Mali JM ABI changed");
_Static_assert(sizeof(struct kbase_ioctl_version_check) == 4, "JM version");
_Static_assert(sizeof(struct kbase_ioctl_set_flags) == 4, "JM flags");
_Static_assert(sizeof(struct kbase_ioctl_get_gpuprops) == 16, "JM properties");
_Static_assert(sizeof(struct kbase_ioctl_get_ddk_version) == 16, "JM DDK");

struct info_properties {
	unsigned int cores;
	unsigned int slices;
	unsigned int slots;
	unsigned int maximum_khz;
};

static int same_directory(const char *first, const char *second)
{
	struct stat a, b;

	if (stat(first, &a) || stat(second, &b))
		return -errno;
	return S_ISDIR(a.st_mode) && S_ISDIR(b.st_mode) &&
	       a.st_dev == b.st_dev && a.st_ino == b.st_ino ? 0 : -ENODEV;
}

/* A stale misc node can have the same name and a different dynamic minor. */
static int check_endpoint(struct stat *node)
{
	char devt[64];
	int ret, n;

	if (lstat(INFO_NODE, node))
		return -errno;
	if (!S_ISCHR(node->st_mode) || major(node->st_rdev) != 10)
		return -ENODEV;
	if (node->st_uid || node->st_gid || (node->st_mode & 07777) != 0600)
		return -EACCES;
	n = snprintf(devt, sizeof(devt), "/sys/dev/char/10:%u",
		     (unsigned int)minor(node->st_rdev));
	if (n < 0 || (size_t)n >= sizeof(devt))
		return -EOVERFLOW;
	ret = same_directory(devt, INFO_CLASS);
	if (!ret)
		ret = same_directory(INFO_CLASS "/device/driver", INFO_PLATFORM);
	if (!ret)
		ret = same_directory(INFO_CLASS "/device/of_node", INFO_OF);
	return ret;
}

static int check_open_file(int fd, const struct stat *original)
{
	struct stat opened, node;
	int ret;

	if (fstat(fd, &opened))
		return -errno;
	ret = check_endpoint(&node);
	if (ret)
		return ret;
	if (original->st_dev != opened.st_dev || original->st_ino != opened.st_ino ||
	    original->st_rdev != opened.st_rdev || node.st_dev != opened.st_dev ||
	    node.st_ino != opened.st_ino || node.st_rdev != opened.st_rdev)
		return -ESTALE;
	return 0;
}

static uint64_t packed_le(const unsigned char *p, size_t n)
{
	uint64_t value = 0;
	size_t i;

	for (i = 0; i < n; i++)
		value |= (uint64_t)p[i] << (8 * i);
	return value;
}

/* The KBase properties are unaligned little-endian key/value pairs.
 * Keep only non-unique model and layout attributes. Never dump the list.
 */
static int parse_properties(const unsigned char *p, size_t remaining,
			    struct info_properties *out)
{
	enum { MODEL = 1, CORES = 2, L2 = 4, SLOTS = 8, MAXIMUM = 16 };
	unsigned int seen = 0;

	while (remaining) {
		uint32_t key;
		uint64_t value;
		unsigned int field = 0;
		size_t width;

		if (remaining < 4)
			return -EPROTO;
		key = (uint32_t)packed_le(p, 4);
		remaining -= 4;
		p += 4;
		width = (size_t)1 << (key & 3);
		if (remaining < width || !(key >> 2))
			return -EPROTO;
		value = packed_le(p, width);
		switch (key >> 2) {
		case KBASE_GPUPROP_PRODUCT_ID:
			if (width != 4 || value > UINT16_MAX ||
			    (value & 0xf00f) != 0x9004)
				return -ENODEV;
			field = MODEL;
			break;
		case KBASE_GPUPROP_RAW_SHADER_PRESENT:
			if (width != 8 || value != UINT64_C(0x50005))
				return -ENODEV;
			out->cores = (unsigned int)__builtin_popcountll(value);
			field = CORES;
			break;
		case KBASE_GPUPROP_L2_NUM_L2_SLICES:
			if (width != 1 || !value)
				return -EPROTO;
			out->slices = (unsigned int)value;
			field = L2;
			break;
		case KBASE_GPUPROP_RAW_JS_PRESENT:
			if (width != 4 || !value)
				return -EPROTO;
			out->slots = (unsigned int)__builtin_popcountll(value);
			field = SLOTS;
			break;
		case KBASE_GPUPROP_GPU_FREQ_KHZ_MAX:
			if (width != 4 || (value != 902000 && value != 950000))
				return -EPROTO;
			out->maximum_khz = (unsigned int)value;
			field = MAXIMUM;
			break;
		}
		if (seen & field)
			return -EPROTO;
		seen |= field;
		p += width;
		remaining -= width;
	}
	return seen == (MODEL | CORES | L2 | SLOTS | MAXIMUM) ? 0 : -ENODATA;
}

static int query_info(int fd, struct info_properties *props, const char **step)
{
	struct kbase_ioctl_version_check version = { 0 };
	struct kbase_ioctl_set_flags flags = { .create_flags = INFO_NO_SUBMIT };
	struct kbase_ioctl_get_ddk_version ddk = { 0 };
	struct kbase_ioctl_get_gpuprops request = { 0 };
	unsigned char properties[2048] = { 0 };
	char name[sizeof(INFO_DDK)] = { 0 };
	int n, ret;

	/* Ask the driver for its native pair. Never emulate an older ABI. */
	*step = "version";
	ret = ioctl(fd, JM_REQUEST(KBASE_IOCTL_VERSION_CHECK), &version);
	if (ret < 0)
		return -errno;
	if (ret || version.major != BASE_UK_VERSION_MAJOR ||
	    version.minor != BASE_UK_VERSION_MINOR)
		return -EPROTONOSUPPORT;

	*step = "monitor";
	ret = ioctl(fd, JM_REQUEST(KBASE_IOCTL_SET_FLAGS), &flags);
	if (ret < 0)
		return -errno;
	if (ret)
		return -EPROTO;

	*step = "ddk";
	ddk.version_buffer = (uintptr_t)name;
	ddk.size = sizeof(name);
	n = ioctl(fd, JM_REQUEST(KBASE_IOCTL_GET_DDK_VERSION), &ddk);
	if (n < 0)
		return -errno;
	if ((size_t)n != sizeof(name) || memcmp(name, INFO_DDK, sizeof(name)))
		return -EPROTONOSUPPORT;

	*step = "property-size";
	n = ioctl(fd, JM_REQUEST(KBASE_IOCTL_GET_GPUPROPS), &request);
	if (n < 0)
		return -errno;
	if (!n || (size_t)n > sizeof(properties))
		return -EMSGSIZE;

	*step = "properties";
	request.buffer = (uintptr_t)properties;
	request.size = (uint32_t)n;
	ret = ioctl(fd, JM_REQUEST(KBASE_IOCTL_GET_GPUPROPS), &request);
	if (ret < 0)
		return -errno;
	if (ret != n)
		return -EPROTO;
	return parse_properties(properties, (size_t)n, props);
}

int gpu_info(void)
{
	struct info_properties props = { 0 };
	struct stat node;
	const char *step = "endpoint";
	int ret, fd;

	if (getuid() || geteuid())
		return 2;
	ret = bl_wait_char_node(INFO_NODE, INFO_CLASS, 2000, &node);
	if (!ret)
		ret = check_endpoint(&node);
	if (ret)
		goto error;
	step = "open";
	fd = open(INFO_NODE, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0) {
		ret = -errno;
		goto error;
	}
	step = "identity";
	ret = check_open_file(fd, &node);
	if (!ret)
		ret = query_info(fd, &props, &step);
	if (close(fd) && !ret) {
		ret = -errno;
		step = "close";
	}
	if (ret)
		goto error;

	printf("jm=ok abi=%u.%u ddk=%s model=Mali-G68 cores=%u "
	       "l2_slices=%u job_slots=%u model_max_khz=%u "
	       "submit=disabled rendering=untested\n",
	       (unsigned int)BASE_UK_VERSION_MAJOR, (unsigned int)BASE_UK_VERSION_MINOR,
	       INFO_DDK, props.cores, props.slices, props.slots, props.maximum_khz);
	return 0;
error:
	fprintf(stderr, "jm=unavailable stage=%s errno=%d rendering=untested\n",
		step, -ret);
	return 1;
}

#else
int gpu_info(void)
{
	fputs("Mali JM information requires AArch64 Linux\n", stderr);
	return 1;
}
#endif
