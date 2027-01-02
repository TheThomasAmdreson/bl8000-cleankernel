// SPDX-License-Identifier: GPL-2.0-only
/*
 * MT6877 / BL8000, CCCI FS stream version 6. No absolute Android paths.
 * The modem can reference a private in-memory namespace only. No path
 * supplied by a message is ever passed to a Linux filesystem syscall.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "bl_fs.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysinfo.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>
#include "../char-node.h"

/* Linux UAPI, include/uapi/linux/falloc.h in the 4.19 target tree. */
#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE 0x01
#endif
#ifndef FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_PUNCH_HOLE 0x02
#endif

#define FS_DEVICE "/dev/ccci_fs"
#define SYSFS_MAGIC_BL 0x62656572UL
#define TMPFS_MAGIC_BL 0x01021994UL
#define PROC_MAGIC_BL 0x9fa0UL
#define FS_SLOTS 5
#define FS_HANDLES 128
#define FS_ARGS 6
#define FS_FRAGMENT 3456U
#define FS_HEADER 20U
#define FS_PAYLOAD 0x40c8U
#define FS_MORE UINT32_C(0x80000000)
#define FS_FIRST UINT32_C(0x40000000)
#define FS_RX 14U
#define FS_TX 15U
#define FS_TIMEOUT 10000
#define FS_WRITE_TIMEOUT 1500
#define FS_MAX_FILES 4096
#define FS_MAX_DEPTH 24
#define FS_MAX_NAME 255
#define FS_MAX_PATH 4095
#define FS_CAPACITY (128U * 1024U * 1024U)
#define FS_READ_ONLY UINT32_C(0x100)
#define FS_CREATE UINT32_C(0x10000)
#define FS_TRUNCATE UINT32_C(0x20000)
#define FS_SYNC_CLOSE UINT32_C(0x01030000)
#define FS_COPY 1U
#define FS_KILL 2U
#define FS_OVERWRITE UINT32_C(0x10000)
#define FS_FILES 4U
#define FS_DIRS 8U
#define FS_RECURSE 16U
#define ATTR_READ_ONLY 1U
#define ATTR_DIR 16U

_Static_assert(sizeof(off_t) >= 8, "64-bit file offsets required");

/* Vendor error values, not Linux errno values. */
enum {
	FS_BAD_OP = -2,
	FS_BAD_DRIVE = -4,
	FS_NO_HANDLE = -5,
	FS_NO_MORE = -6,
	FS_NO_FILE = -9,
	FS_BAD_HANDLE = -10,
	FS_DENIED = -16,
	FS_IO = -18,
	FS_NO_PATH = -19,
	FS_READ_ONLY_FILE = -45,
	FS_TOO_LONG = -49,
};

struct object {
	char name[FS_MAX_NAME + 1];
	int parent;
	bool directory, readonly, live;
	unsigned int source; /* V151/V155.P4 manifest index + 1 until first access */
	uint32_t size;
	time_t modified, accessed, changed;
};

struct handle {
	int id;
	uint32_t position;
	bool open, search, writable, sync_close;
	unsigned char require, exclude;
	char pattern[FS_MAX_NAME + 1];
};

struct fragment {
	unsigned char payload[FS_PAYLOAD];
	uint32_t used, operation, cookie;
	int64_t deadline;
};

struct packet {
	const unsigned char *data;
	uint32_t length;
};

struct request {
	uint32_t op, count;
	struct packet arg[FS_ARGS];
};

struct reply {
	unsigned char data[FS_PAYLOAD];
	uint32_t used, count;
};

struct bl_fs_private {
	int store, count, source_files;
	int calibration_fd, calibration_error;
	unsigned int fetched;
	uint64_t mount_id;
	dev_t source_dev;
	uint32_t bytes;
	struct object files[FS_MAX_FILES];
	struct handle handles[FS_HANDLES];
	struct fragment pieces[FS_SLOTS];
	struct reply answer;
	unsigned char transfer[FS_PAYLOAD];
};

static uint32_t le32(const unsigned char *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
		((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void store32(unsigned char *p, uint32_t value)
{
	unsigned int i;

	for (i = 0; i < 4; i++)
		p[i] = (unsigned char)(value >> (8 * i));
}

static void store64(unsigned char *p, uint64_t value)
{
	store32(p, (uint32_t)value);
	store32(p + 4, (uint32_t)(value >> 32));
}

static uint32_t pad4(uint32_t length)
{
	return (length + 3U) & ~UINT32_C(3);
}

static int64_t milliseconds(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_BOOTTIME, &ts))
		return -1;
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int linux_error(void)
{
	switch (errno) {
	case ENOENT:
		return FS_NO_FILE;
	case EMFILE:
	case ENFILE:
		return FS_NO_HANDLE;
	case EACCES:
	case EPERM:
	case EROFS:
		return FS_DENIED;
	default:
		return FS_IO;
	}
}

static int ram_only(void)
{
	struct sysinfo info;

	if (sysinfo(&info))
		return -errno;
	return info.totalswap ? -EPERM : 0;
}

static int filesystem(int fd, unsigned long type)
{
	struct statfs fs;

	if (fstatfs(fd, &fs))
		return -errno;
	return (unsigned long)fs.f_type == type ? 0 : -EXDEV;
}

/* /proc/self/fdinfo has mnt_id on this kernel, unlike statx(4.19).
 * Reject bind mounts even when two directories share st_dev.
 */
static int mount_id(int fd, uint64_t *id)
{
	char path[64], text[1024], *p, *end;
	unsigned long long n;
	int info, ret;
	ssize_t got;

	snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fd);
	info = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (info < 0)
		return -errno;
	ret = filesystem(info, PROC_MAGIC_BL);
	if (ret) {
		close(info);
		return ret;
	}
	got = read(info, text, sizeof(text) - 1);
	ret = got < 0 ? -errno : 0;
	close(info);
	if (ret)
		return ret;
	text[got] = 0;
	p = strstr(text, "\nmnt_id:");
	if (!p)
		return -EPROTO;
	p += sizeof("\nmnt_id:") - 1;
	errno = 0;
	n = strtoull(p, &end, 10);
	if (errno || end == p || *end != '\n' || !n)
		return -EPROTO;
	*id = n;
	return 0;
}

/* The admissible source is explicitly selected by its local owner.
 * These additional exclusions reject known non-filesystem and private
 * purposes. Opaque file contents cannot certify a dataset as suitable.
 */
static bool protected_name(const char *name)
{
	static const char *const blocked[] = {
		"OTP", "EFUSE", "RPMB", "SECURE", "PROTECT", "CIPHER",
		"IMEI", "IMSI", "ICCID", "MSISDN", "SIMLOCK", "SIM_LOCK",
		"AUTH", "SECRET", "PRIVATE", "KEY", "CERT", "PASSWD",
		"PASSWORD", "IDENTITY", "IDENTIFIER", "SECCFG",
	};
	size_t i;

	for (i = 0; i < sizeof(blocked) / sizeof(blocked[0]); i++)
		if (strcasestr(name, blocked[i]))
			return true;
	return false;
}

static bool valid_name(const char *s, bool pattern)
{
	size_t i, n = strlen(s);

	if (!n || n > FS_MAX_NAME || !strcmp(s, ".") || strstr(s, "..") ||
	    protected_name(s))
		return false;
	for (i = 0; i < n; i++) {
		unsigned char c = (unsigned char)s[i];

		if (c < 32 || c >= 127 || strchr("/\\:\"<>|", c) ||
		    (!pattern && (c == '*' || c == '?')))
			return false;
	}
	return true;
}

static bool volume(char c)
{
	/* Stock unprotected virtual roots only. No path to firmware,
	 * protected volumes or the Android mount tree.
	 */
	return c == 'Z' || c == 'V' || c == 'U' || c == 'S';
}

static int child(const struct bl_fs_private *p, int parent, const char *name)
{
	int i;

	for (i = 0; i < p->count; ++i)
		if (p->files[i].live && p->files[i].parent == parent &&
		    !strcmp(p->files[i].name, name))
			return i;
	return -1;
}

static int add_object(struct bl_fs_private *p, int parent, const char *name,
		      bool directory)
{
	struct object *obj;
	int i;

	for (i = 0; i < p->count; ++i)
		if (!p->files[i].live)
			break;
	if (i == FS_MAX_FILES)
		return -ENOSPC;
	if (i == p->count)
		p->count++;
	obj = &p->files[i];
	*obj = (struct object){ .directory = directory, .live = true,
				.parent = parent };
	memcpy(obj->name, name, strlen(name) + 1);
	obj->modified = obj->accessed = obj->changed = time(NULL);
	return i;
}

/* One unnamed private tmpfs inode. A logical slot has a disjoint sparse
 * extent. No host pathname exists for any of the modem-side objects.
 */
static off_t where(int id, uint32_t offset)
{
	return (off_t)id * FS_CAPACITY + offset;
}

/* NV_FETCH accepts a numeric ID only after the kernel saw a valid open
 * for this exact record on the same CCCI stream. The private sparse
 * inode is the sole writable destination. No Linux path is built from MD. */
static int materialize(struct bl_fs_private *p, int id)
{
	struct object *obj = &p->files[id];
	struct bl_nv_copy r = { .layout = BL_NV_LAYOUT };
	volatile unsigned char *erase;
	unsigned char *buf;
	uint32_t i;
	ssize_t got;

	if (!obj->source)
		return 0;
	if (p->calibration_error || p->calibration_fd < 0 ||
	    obj->source > BL_NV_RECORDS || !obj->size || obj->size > BL_NV_MAX_BYTES)
		return FS_IO;
	buf = malloc(obj->size);
	if (!buf)
		return FS_IO;
	r.index = obj->source - 1;
	r.bytes = obj->size;
	r.destination = (uintptr_t)buf;
	if (ioctl(p->calibration_fd, BL_NV_FETCH, &r)) {
		p->calibration_error = -errno;
	} else {
		got = pwrite(p->store, buf, obj->size, where(id, 0));
		if (got != (ssize_t)obj->size)
			p->calibration_error = got < 0 ? -errno : -EIO;
	}
	erase = buf;
	for (i = 0; i < obj->size; ++i)
		erase[i] = 0;
	free(buf);
	if (p->calibration_error)
		return FS_IO;
	obj->source = 0;
	p->fetched++;
	return 0;
}

static int private_copy(struct bl_fs_private *p, int from, int id, uint32_t len)
{
	uint32_t done = 0;

	if (len > FS_CAPACITY - p->bytes)
		return -EFBIG;
	while (done < len) {
		size_t n = len - done;
		ssize_t r;

		if (n > sizeof(p->transfer))
			n = sizeof(p->transfer);
		r = pread(from, p->transfer, n, (off_t)done);
		if (r < 0)
			return -errno;
		if ((size_t)r != n)
			return -ESTALE;
		r = pwrite(p->store, p->transfer, n, where(id, done));
		if (r < 0)
			return -errno;
		if ((size_t)r != n)
			return -EIO;
		done += (uint32_t)n;
	}
	p->bytes += len;
	p->files[id].size = len;
	if (len) {
		int top = id;

		while (p->files[top].parent >= 0)
			top = p->files[top].parent;
		if (!strcmp(p->files[top].name, "Z"))
			p->source_files++;
	}
	return 0;
}

static bool unchanged(const struct stat *a, const struct stat *b)
{
	return a->st_dev == b->st_dev && a->st_ino == b->st_ino &&
	       a->st_mode == b->st_mode && a->st_uid == b->st_uid &&
	       a->st_nlink == b->st_nlink && a->st_size == b->st_size &&
	       a->st_mtim.tv_sec == b->st_mtim.tv_sec &&
	       a->st_mtim.tv_nsec == b->st_mtim.tv_nsec &&
	       a->st_ctim.tv_sec == b->st_ctim.tv_sec &&
	       a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
}

static int pin_source(struct bl_fs_private *p, int dir, const char *name,
		      bool directory, struct stat *st)
{
	uint64_t id;
	struct stat before;
	int pin, fd, ret;

	/* O_PATH first. A FIFO, socket or device node is never opened as
	 * a data source. The already inspected inode is reopened via proc.
	 */
	pin = openat(dir, name, O_PATH | O_NOFOLLOW | O_CLOEXEC);
	if (pin < 0)
		return -errno;
	ret = fstat(pin, &before) ? -errno : mount_id(pin, &id);
	if (!ret && (id != p->mount_id || before.st_dev != p->source_dev ||
		     before.st_uid != 0 || (before.st_mode & 0022) ||
		     (directory ? !S_ISDIR(before.st_mode) :
		      !S_ISREG(before.st_mode) || before.st_nlink != 1)))
		ret = -EPERM;
	if (ret) {
		close(pin);
		return ret;
	}
	if (directory) {
		fd = openat(pin, ".", O_RDONLY | O_CLOEXEC | O_NOFOLLOW |
			    O_DIRECTORY | O_NOATIME);
	} else {
		char path[48];

		snprintf(path, sizeof(path), "/proc/self/fd/%d", pin);
		fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOATIME);
	}
	ret = fd < 0 ? -errno : 0;
	close(pin);
	if (ret)
		return ret;
	ret = fstat(fd, st) ? -errno : mount_id(fd, &id);
	if (!ret && (id != p->mount_id || !unchanged(&before, st)))
		ret = -ESTALE;
	if (ret) {
		close(fd);
		return ret;
	}
	return fd;
}

static int load_tree(struct bl_fs_private *p, int dir, int parent,
		     unsigned int depth)
{
	struct stat st, after;
	struct dirent *de;
	DIR *d;
	int ret = 0, copy;

	if (depth > FS_MAX_DEPTH)
		return -ELOOP;
	copy = fcntl(dir, F_DUPFD_CLOEXEC, 3);
	if (copy < 0)
		return -errno;
	d = fdopendir(copy);
	if (!d) {
		ret = -errno;
		close(copy);
		return ret;
	}
	for (;;) {
		bool directory;
		const char *name;
		int fd, id;

		errno = 0;
		de = readdir(d);
		if (!de) {
			ret = errno ? -errno : 0;
			break;
		}
		name = de->d_name;
		if (!strcmp(name, ".") || !strcmp(name, ".."))
			continue;
		if (!valid_name(name, false)) {
			ret = -EPERM;
			break;
		}
		if (fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW)) {
			ret = -errno;
			break;
		}
		directory = S_ISDIR(st.st_mode);
		if ((parent < 0 && (!directory || name[1] || !volume(name[0]))) ||
		    child(p, parent, name) >= 0) {
			ret = -EINVAL;
			break;
		}
		fd = pin_source(p, dir, name, directory, &st);
		if (fd < 0) {
			ret = fd;
			break;
		}
		id = add_object(p, parent, name, directory);
		if (id < 0)
			ret = id;
		else if (directory)
			ret = load_tree(p, fd, id, depth + 1);
		else if (st.st_size < 0 || (uint64_t)st.st_size > FS_CAPACITY)
			ret = -EFBIG;
		else
			ret = private_copy(p, fd, id, (uint32_t)st.st_size);
		if (!ret && (fstat(fd, &after) || !unchanged(&st, &after)))
			ret = -ESTALE;
		close(fd);
		if (ret)
			break;
		p->files[id].modified = st.st_mtime;
		p->files[id].accessed = st.st_atime;
		p->files[id].changed = st.st_ctime;
		p->files[id].readonly = !(st.st_mode & 0200);
	}
	closedir(d);
	return ret;
}

static bool nv_label(const char *name, size_t size)
{
	const char *end = memchr(name, 0, size);

	return end && end != name &&
		strspn(name, "abcdefghijklmnopqrstuvwxyz0123456789_") == (size_t)(end - name);
}

static int nv_local(struct bl_nv_status *v, const char *why, int error)
{
	if (error && !v->error) {
		v->error = error;
		memcpy(v->step, "client", sizeof("client"));
		snprintf(v->detail, sizeof(v->detail), "%s", why);
	}
	return error;
}

static int calibration_index(struct bl_fs_private *p, int fd, struct bl_nv_status *v)
{
#define NV_NAME(i, name, offset) [i] = name,
	static const char names[BL_NV_RECORDS][9] = { BL_NV_NAMES(NV_NAME) };
#undef NV_NAME
	struct bl_nv_catalog index = {};
	unsigned int i;
	int z, nv, cal;

	_Static_assert(sizeof(struct bl_nv_status) == 56, "BL_NV_LAST_ERROR layout");
	if (ioctl(fd, BL_NV_INDEX, &index)) {
		struct bl_nv_status status = {};
		int original = -errno;

		/* Query this open file before teardown. A diagnostic failure
		 * never replaces the original errno or repeats the index.
		 */
		if (ioctl(fd, BL_NV_LAST_ERROR, &status))
			return nv_local(v, "index_ioctl", original);
		if (status.reserved || status.error >= 0 || status.error < -4095 ||
		    !nv_label(status.step, sizeof(status.step)) ||
		    !nv_label(status.detail, sizeof(status.detail)))
			return nv_local(v, "index_reply", original);
		*v = status;
		return original;
	}
	if (index.layout != BL_NV_LAYOUT || !index.count || index.count > BL_NV_RECORDS)
		return nv_local(v, "index_layout", -EPROTO);
	z = add_object(p, -1, "Z", true);
	if (z < 0)
		return nv_local(v, "index_root", z);
	nv = add_object(p, z, "NVRAM", true);
	if (nv < 0)
		return nv_local(v, "index_root", nv);
	cal = add_object(p, nv, "CALIBRAT", true);
	if (cal < 0)
		return nv_local(v, "index_root", cal);
	for (i = 0; i < BL_NV_RECORDS; ++i) {
		int id;

		if (!index.size[i])
			continue;
		if (index.size[i] > BL_NV_MAX_BYTES || index.size[i] > FS_CAPACITY - p->bytes ||
		    !valid_name(names[i], false))
			return nv_local(v, "index_size", -ERANGE);
		id = add_object(p, cal, names[i], false);
		if (id < 0)
			return nv_local(v, "index_object", id);
		p->files[id].size = index.size[i];
		p->files[id].source = i + 1;
		p->bytes += index.size[i];
		p->source_files++;
	}
	if ((unsigned int)p->source_files != index.count)
		return nv_local(v, "index_count", -EBADMSG);
	/* MD1 FS_Init creates V. Android post-fs-data creates U and
	 * FS_CCCI_CreateDir repeats that step on demand. These are empty
	 * scratch roots. A read of any absent record still fails.
	 */
	if (add_object(p, -1, "V", true) < 0 || add_object(p, -1, "U", true) < 0)
		return nv_local(v, "index_root", -ENOSPC);
	p->calibration_fd = fd;
	return 0;
}

static int snapshot(struct bl_fs_private *p, const char *root, int calibration,
		    struct bl_nv_status *v)
{
	struct stat st, after;
	char relative[FS_MAX_PATH + 1], *pos, *name;
	int fd, next, ret;
	unsigned int depth = 0;

	if (calibration < 0 && (!root || strncmp(root, "/run/", 5) || !root[5] ||
	    strlen(root) > FS_MAX_PATH))
		return -EINVAL;
	ret = ram_only();
	if (ret)
		return ret;
	fd = open("/run", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	ret = filesystem(fd, TMPFS_MAGIC_BL);
	if (ret)
		goto out;
	ret = fstat(fd, &st) ? -errno : mount_id(fd, &p->mount_id);
	if (ret)
		goto out;
	if (st.st_uid != 0 || (st.st_mode & 0022)) {
		ret = -EPERM;
		goto out;
	}
	p->source_dev = st.st_dev;
	p->store = openat(fd, ".", O_TMPFILE | O_RDWR | O_EXCL | O_CLOEXEC,
			  0600);
	if (p->store < 0) {
		ret = -errno;
		goto out;
	}
	if (calibration >= 0) {
		ret = calibration_index(p, calibration, v);
		goto out;
	}
	memcpy(relative, root + 5, strlen(root + 5) + 1);
	pos = relative;
	while ((name = strsep(&pos, "/")) != NULL) {
		if (!valid_name(name, false) || ++depth > FS_MAX_DEPTH) {
			ret = -EINVAL;
			goto out;
		}
		next = pin_source(p, fd, name, true, &st);
		if (next < 0) {
			ret = next;
			goto out;
		}
		close(fd);
		fd = next;
	}
	if (st.st_mode & 0077) {
		ret = -EPERM;
		goto out;
	}
	ret = load_tree(p, fd, -1, 0);
	if (!ret && (fstat(fd, &after) || !unchanged(&st, &after)))
		ret = -ESTALE;
	if (!ret && (!p->source_files || child(p, -1, "Z") < 0))
		ret = -ENODATA;
out:
	close(fd);
	return ret;
}

struct path {
	int parent, id;
	char leaf[FS_MAX_NAME + 1];
};

/* Decode a single NUL-terminated 16-bit LE string. The Android converter
 * takes the low octet. Refuse non-ASCII and hidden suffixes instead of
 * aliasing them onto a different selected object.
 */
static int resolve(struct bl_fs_private *p, const struct packet *part,
		   struct path *out, bool pattern)
{
	const unsigned char *b = part->data;
	char component[FS_MAX_NAME + 1];
	size_t i, chars, used = 0;
	unsigned int depth = 0;
	int parent;

	if ((part->length & 1) || part->length < 6)
		return FS_BAD_OP;
	chars = part->length / 2;
	if (chars > FS_MAX_PATH + 1)
		return FS_TOO_LONG;
	if (b[1] || b[2] != ':' || b[3] || !volume((char)b[0]))
		return FS_DENIED;
	component[0] = (char)b[0];
	component[1] = 0;
	parent = child(p, -1, component);
	if (parent < 0)
		return FS_NO_PATH;
	if (b[4] && b[4] != '/' && b[4] != '\\')
		return FS_DENIED;
	for (i = 2; i < chars; i++) {
		unsigned char c = b[2 * i];
		bool end = !c;

		if (b[2 * i + 1])
			return FS_DENIED;
		if (!end && c != '/' && c != '\\') {
			if (used == FS_MAX_NAME)
				return FS_TOO_LONG;
			component[used++] = (char)c;
			continue;
		}
		if (!end && i == 2)
			continue;
		if (end) {
			for (size_t j = i + 1; j < chars; j++)
				if (b[2 * j] || b[2 * j + 1])
					return FS_DENIED;
			if (!used && !pattern) {
				out->parent = p->files[parent].parent;
				out->id = parent;
				out->leaf[0] = 0;
				return 0;
			}
		}
		component[used] = 0;
		if (++depth > FS_MAX_DEPTH || !valid_name(component, end && pattern))
			return FS_DENIED;
		if (end) {
			out->parent = parent;
			out->id = child(p, parent, component);
			memcpy(out->leaf, component, used + 1);
			return 0;
		}
		parent = child(p, parent, component);
		if (parent < 0 || !p->files[parent].directory)
			return FS_NO_PATH;
		used = 0;
	}
	return FS_BAD_OP;
}

static int ref_index(struct bl_fs_private *p, uint32_t ref, bool search)
{
	struct handle *h;

	if (!ref || ref > FS_HANDLES)
		return FS_BAD_HANDLE;
	h = &p->handles[ref - 1];
	if (!h->open || h->search != search || !p->files[h->id].live)
		return FS_BAD_HANDLE;
	return (int)ref - 1;
}

static int take_handle(struct bl_fs_private *p)
{
	int i;

	for (i = 0; i < FS_HANDLES; i++)
		if (!p->handles[i].open)
			return i;
	return FS_NO_HANDLE;
}

static int drop_handle(struct bl_fs_private *p, uint32_t ref, bool search)
{
	int i = ref_index(p, ref, search);
	int rc = 0;

	if (i < 0)
		return i;
	/* EEA +0x1c3d4..0x1c444. This is the private tmpfs inode,
	 * never an Android volume or the source file descriptor.
	 */
	if (p->handles[i].sync_close && fsync(p->store))
		rc = linux_error();
	p->handles[i] = (struct handle){ 0 };
	return rc;
}

static int empty_file(struct bl_fs_private *p, int id)
{
	struct object *obj = &p->files[id];

	if (!obj->source && obj->size && fallocate(p->store,
			FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
			where(id, 0), obj->size))
		return linux_error();
	p->bytes -= obj->size;
	obj->source = 0;
	obj->size = 0;
	obj->modified = obj->changed = time(NULL);
	return 0;
}

static int open_file(struct bl_fs_private *p, const struct packet *name,
		     uint32_t flags, bool existing)
{
	struct path path;
	bool create = !!(flags & (FS_CREATE | FS_TRUNCATE));
	bool writeable = create || !(flags & FS_READ_ONLY);
	int i, id, ret = resolve(p, name, &path, false);

	if (ret)
		return ret;
	if (!path.leaf[0] || path.parent < 0)
		return FS_DENIED;
	i = take_handle(p);
	if (i < 0)
		return i;
	id = path.id;
	if (id < 0) {
		if (!create || existing)
			return FS_NO_FILE;
		if (p->files[path.parent].readonly)
			return FS_DENIED;
		id = add_object(p, path.parent, path.leaf, false);
		if (id < 0)
			return FS_IO;
	}
	if (p->files[id].directory || (writeable && p->files[id].readonly))
		return FS_DENIED;
	if (flags & FS_TRUNCATE) {
		if (existing)
			return FS_DENIED;
		ret = empty_file(p, id);
		if (ret)
			return ret;
	}
	p->handles[i] = (struct handle){
		.id = id, .open = true, .writable = writeable,
		.sync_close = !!(flags & FS_SYNC_CLOSE),
	};
	return i + 1;
}

static int seek_file(struct bl_fs_private *p, uint32_t ref, uint32_t raw,
		     uint32_t whence)
{
	int i = ref_index(p, ref, false);
	int64_t offset = raw;
	struct handle *h;

	if (i < 0)
		return i;
	h = &p->handles[i];
	if (raw > INT32_MAX)
		offset -= INT64_C(4294967296);
	if (whence == 1)
		offset += h->position;
	else if (whence == 2)
		offset += p->files[h->id].size;
	else if (whence)
		return FS_BAD_OP;
	if (offset < 0 || offset > FS_CAPACITY)
		return FS_IO;
	h->position = (uint32_t)offset;
	return (int)offset;
}

static int read_file(struct bl_fs_private *p, uint32_t ref, uint32_t size,
		     uint32_t *done)
{
	int i = ref_index(p, ref, false);
	struct handle *h;
	struct object *obj;
	ssize_t n;

	*done = 0;
	if (i < 0)
		return i;
	h = &p->handles[i];
	obj = &p->files[h->id];
	if (size > sizeof(p->transfer))
		return FS_BAD_OP;
	if (h->position >= obj->size || !size)
		return 0;
	if (size > obj->size - h->position)
		size = obj->size - h->position;
	if (materialize(p, h->id))
		return FS_IO;
	n = pread(p->store, p->transfer, size, where(h->id, h->position));
	if (n < 0)
		return linux_error();
	if ((uint32_t)n != size)
		return FS_IO;
	h->position += size;
	*done = size;
	obj->accessed = time(NULL);
	return 0;
}

static int write_file(struct bl_fs_private *p, uint32_t ref,
		      const struct packet *data, uint32_t size, uint32_t *done)
{
	int i = ref_index(p, ref, false);
	struct handle *h;
	struct object *obj;
	uint32_t end;
	ssize_t n;

	*done = 0;
	if (i < 0)
		return i;
	h = &p->handles[i];
	obj = &p->files[h->id];
	if (!h->writable || obj->readonly)
		return FS_DENIED;
	if (size > data->length)
		return FS_BAD_OP;
	if (size > FS_CAPACITY - h->position)
		return FS_IO;
	end = h->position + size;
	if (end > obj->size && end - obj->size > FS_CAPACITY - p->bytes)
		return FS_IO;
	if (!size)
		return 0;
	if (materialize(p, h->id))
		return FS_IO;
	n = pwrite(p->store, data->data, size, where(h->id, h->position));
	if (n < 0)
		return linux_error();
	h->position += (uint32_t)n;
	if (h->position > obj->size) {
		p->bytes += h->position - obj->size;
		obj->size = h->position;
	}
	obj->changed = obj->modified = time(NULL);
	*done = (uint32_t)n;
	return (uint32_t)n == size ? 0 : FS_IO;
}


static unsigned int attributes(const struct object *obj)
{
	return (obj->directory ? ATTR_DIR : 0U) |
	       (obj->readonly ? ATTR_READ_ONLY : 0U);
}

static int drive_of(const struct bl_fs_private *p, int id)
{
	while (p->files[id].parent >= 0)
		id = p->files[id].parent;
	return id;
}

static bool in_use(const struct bl_fs_private *p, int id)
{
	int i;

	for (i = 0; i < FS_HANDLES; ++i)
		if (p->handles[i].open && p->handles[i].id == id)
			return true;
	return false;
}

static int remove_object(struct bl_fs_private *p, int id)
{
	int ret = empty_file(p, id);

	if (!ret)
		p->files[id] = (struct object){ 0 };
	return ret;
}

/* The source index must remain tied to the name approved by the
 * kernel. Never fetch a lazy record to satisfy a copy or a rename.
 */
static bool can_replace(const struct bl_fs_private *p, int id)
{
	const struct object *obj = &p->files[id];

	return !obj->directory && !obj->readonly && !obj->source && !in_use(p, id);
}

static int change_entry(struct bl_fs_private *p, const struct request *r)
{
	struct path from, to;
	struct object *obj;
	int i, ret = resolve(p, &r->arg[0], &from, false);

	if (ret)
		return ret;
	if (from.parent < 0 || !from.leaf[0] || p->files[from.parent].readonly)
		return FS_DENIED;
	if (r->op == 0x1007) {
		if (from.id >= 0)
			return FS_IO; /* EEXIST, EEA +0x1cf38..0x1cf68 */
		return add_object(p, from.parent, from.leaf, true) < 0 ? FS_IO : 0;
	}
	if (from.id < 0)
		return FS_NO_FILE;
	obj = &p->files[from.id];
	if (obj->readonly || in_use(p, from.id))
		return FS_DENIED;
	if (r->op == 0x100b) {
		int b;

		if (obj->source || (obj->directory && p->calibration_fd >= 0))
			return FS_DENIED;
		ret = resolve(p, &r->arg[1], &to, false);
		if (ret)
			return ret;
		if (to.parent < 0 || !to.leaf[0] || p->files[to.parent].readonly)
			return FS_DENIED;
		for (b = to.parent; p->files[b].parent >= 0; b = p->files[b].parent)
			if (b == from.id)
				return FS_DENIED;
		if (drive_of(p, from.parent) != b)
			return FS_DENIED;
		if (to.id == from.id)
			return 0;
		/* Android calls rename(), including replacement of a regular
		 * file by a completed temporary file. All checks precede removal.
		 */
		if (to.id >= 0) {
			if (obj->directory || !can_replace(p, to.id))
				return FS_DENIED;
			ret = remove_object(p, to.id);
			if (ret)
				return ret;
		}
		obj->parent = to.parent;
		memcpy(obj->name, to.leaf, strlen(to.leaf) + 1);
		obj->changed = time(NULL);
		return 0;
	}
	if (obj->directory != (r->op == 0x1008))
		return FS_DENIED;
	if (obj->directory) {
		for (i = 0; i < p->count; i++)
			if (p->files[i].live && p->files[i].parent == from.id)
				return FS_DENIED;
	}
	return remove_object(p, from.id);
}

/* FS_CCCI_Move is a copy when bit 0 is set. On this vendor build
 * the bit-1 branch logs "kill ... NULL" and does not unlink the source.
 * Keep a new slot invisible until its complete contents are available.
 */
static int copy_entry(struct bl_fs_private *p, const struct request *r,
		      uint32_t flags)
{
	struct path from, to;
	struct object *src, *dst;
	int stage, ret;

	if (!(flags & (FS_COPY | FS_KILL)) ||
	    (flags & ~(FS_COPY | FS_KILL | FS_OVERWRITE)))
		return FS_BAD_OP;
	ret = resolve(p, &r->arg[0], &from, false);
	if (!ret)
		ret = resolve(p, &r->arg[1], &to, false);
	if (ret)
		return ret;
	if (from.id < 0)
		return FS_NO_FILE;
	if (from.id == to.id)
		return FS_BAD_OP;
	if (from.parent < 0 || to.parent < 0 || !to.leaf[0] ||
	    drive_of(p, from.parent) != drive_of(p, to.parent) ||
	    p->files[to.parent].readonly)
		return FS_DENIED;
	src = &p->files[from.id];
	if (src->directory || src->source)
		return FS_DENIED;
	if ((flags & FS_KILL) && src->readonly)
		return FS_READ_ONLY_FILE;
	if (!(flags & FS_COPY))
		return FS_IO;
	if (to.id >= 0) {
		if ((flags & FS_OVERWRITE) && p->files[to.id].readonly)
			return FS_READ_ONLY_FILE;
		if (!can_replace(p, to.id))
			return FS_DENIED;
	}
	if (src->size > FS_CAPACITY - p->bytes)
		return FS_IO;
	stage = add_object(p, -1, "", false);
	if (stage < 0)
		return FS_IO;
	dst = &p->files[stage];
	while (dst->size < src->size) {
		size_t part = src->size - dst->size;
		ssize_t n;

		if (part > sizeof(p->transfer))
			part = sizeof(p->transfer);
		n = pread(p->store, p->transfer, part, where(from.id, dst->size));
		if (n != (ssize_t)part) {
			ret = n < 0 ? linux_error() : FS_IO;
			goto cancel;
		}
		n = pwrite(p->store, p->transfer, part, where(stage, dst->size));
		if (n > 0) {
			dst->size += (uint32_t)n;
			p->bytes += (uint32_t)n;
		}
		if (n != (ssize_t)part) {
			ret = n < 0 ? linux_error() : FS_IO;
			goto cancel;
		}
	}
	if (to.id >= 0) {
		ret = remove_object(p, to.id);
		if (ret)
			goto cancel;
	}
	dst->parent = to.parent;
	memcpy(dst->name, to.leaf, strlen(to.leaf) + 1);
	src->accessed = dst->modified = dst->changed = time(NULL);
	return 0;
cancel:
	/* If punching out a failed staging extent fails too, its slot stays
	 * anonymous, charged to the quota and unavailable for reuse.
	 */
	return remove_object(p, stage) ? FS_IO : ret;
}

/* EEA +0x22238..0x2269c, +0x24798..0x248dc. Select the entire operation
 * before removing anything. A directory with any unselected child is
 * not empty. No recursion on the process stack or host filesystem.
 */
static int xdelete(struct bl_fs_private *p, const struct packet *name,
		   uint32_t flags)
{
	unsigned char level[FS_MAX_FILES] = { 0 };
	struct path path;
	unsigned int depth, maximum = 0;
	int i, count = 0, ret;
	const uint32_t all = FS_FILES | FS_DIRS | FS_RECURSE;

	if (!flags || (flags & ~all))
		return FS_BAD_OP;
	ret = resolve(p, name, &path, false);
	if (ret)
		return ret;
	if (path.id < 0)
		return FS_NO_FILE;
	if (path.parent < 0)
		return FS_DENIED;
	if (!p->files[path.id].directory)
		return FS_BAD_OP;
	for (i = 0; i < p->count; ++i) {
		const struct object *obj = &p->files[i];
		int a = i;

		if (!obj->live || obj->parent < 0 ||
		    !(flags & (obj->directory ? FS_DIRS : FS_FILES)))
			continue;
		if (i == path.id && !(flags & FS_RECURSE))
			continue;
		if (i != path.id && obj->parent != path.id && !(flags & FS_RECURSE))
			continue;
		depth = 1;
		while (a >= 0 && a != path.id) {
			a = p->files[a].parent;
			if (++depth > FS_MAX_DEPTH + 2)
				return FS_DENIED;
		}
		if (a < 0)
			continue;
		if (obj->source || obj->readonly || p->files[obj->parent].readonly ||
		    in_use(p, i))
			return FS_DENIED;
		level[i] = (unsigned char)depth;
		if (depth > maximum)
			maximum = depth;
	}
	for (i = 0; i < p->count; ++i) {
		const struct object *obj = &p->files[i];

		if (obj->live && obj->parent >= 0 && level[obj->parent] && !level[i])
			return FS_IO;
	}
	for (depth = maximum; depth; --depth) {
		for (i = 0; i < p->count; ++i) {
			if (level[i] != depth)
				continue;
			ret = remove_object(p, i);
			if (ret)
				return ret;
			++count;
		}
	}
	return count;
}

static int get_size(struct bl_fs_private *p, uint32_t ref, uint32_t *size)
{
	int i = ref_index(p, ref, false);

	*size = 0;
	if (i < 0)
		return i;
	*size = p->files[p->handles[i].id].size;
	return 0;
}

/* Same case-sensitive '?' and '*' as PatMatch, without recursion. */
static bool matches(const char *pattern, const char *text)
{
	const char *star = NULL, *resume = NULL;

	while (*text) {
		if (*pattern == '*') {
			star = ++pattern;
			resume = text;
		} else if (*pattern == '?' || *pattern == *text) {
			pattern++;
			text++;
		} else if (star) {
			pattern = star;
			text = ++resume;
		} else {
			return false;
		}
	}
	while (*pattern == '*')
		pattern++;
	return !*pattern;
}

/* +0x24258..0x242b8 uses the low five bits of tm_sec and repeats the
 * day field in bits 21..24. Do not silently replace this with FAT time.
 * Alpine's RAM environment is UTC. No TZ-controlled file lookup.
 */
static uint32_t pack_time(time_t value)
{
	struct tm t;
	uint32_t x;

	if (!gmtime_r(&value, &t))
		return 0;
	x = (uint32_t)t.tm_sec & 31U;
	x |= ((uint32_t)t.tm_min & 63U) << 5;
	x |= ((uint32_t)t.tm_hour & 31U) << 11;
	x |= ((uint32_t)t.tm_mday & 31U) << 16;
	x |= ((uint32_t)t.tm_mday & 15U) << 21;
	return x | ((UINT32_C(0x60000000) + ((uint32_t)t.tm_year << 25)) &
		    UINT32_C(0xfe000000));
}

static int find(struct bl_fs_private *p, const struct request *r,
		unsigned char *entry, uint32_t *name_size)
{
	bool first = r->op == 0x1012;
	struct handle *h;
	uint32_t cap = le32(r->arg[first ? 3 : 1].data);
	int i;

	if (!cap || cap > FS_MAX_PATH + 1)
		return FS_BAD_OP;
	if (first) {
		struct path path;
		int ret = resolve(p, &r->arg[0], &path, true);

		if (ret)
			return ret;
		i = take_handle(p);
		if (i < 0)
			return i;
		h = &p->handles[i];
		*h = (struct handle){
			.open = true, .search = true, .id = path.parent,
			.require = r->arg[1].data[0],
			.exclude = r->arg[2].data[0],
		};
		memcpy(h->pattern, path.leaf, strlen(path.leaf) + 1);
	} else {
		i = ref_index(p, le32(r->arg[0].data), true);
		if (i < 0)
			return i;
		h = &p->handles[i];
	}
	while (h->position < (uint32_t)p->count) {
		const struct object *obj = &p->files[h->position++];
		unsigned int attr = attributes(obj);
		size_t j, n;

		if (!obj->live || obj->parent != h->id ||
		    (attr & h->require) != h->require || (attr & h->exclude) ||
		    !matches(h->pattern, obj->name))
			continue;
		entry[11] = (unsigned char)attr;
		n = strlen(obj->name);
		entry[12] = n < cap;
		store32(entry + 14, pack_time(obj->accessed));
		store32(entry + 22, pack_time(obj->modified));
		store32(entry + 28, obj->size);
		if (n >= cap)
			n = cap - 1;
		*name_size = n ? (uint32_t)(2 * (n + 1)) : 0;
		memset(p->transfer, 0, *name_size);
		for (j = 0; j < n; ++j)
			p->transfer[2 * j] = (unsigned char)obj->name[j];
		return first ? i + 1 : 0;
	}
	if (first)
		*h = (struct handle){ 0 };
	return FS_NO_MORE;
}

static void init_reply(struct reply *reply)
{
	reply->used = 4;
	reply->count = 0;
	store32(reply->data, 0);
}

static int append(struct reply *reply, const void *data, uint32_t len)
{
	unsigned char *dst;
	uint32_t padded;

	if (len > FS_PAYLOAD || reply->count >= FS_ARGS)
		return -EOVERFLOW;
	padded = pad4(len);
	if (reply->used > FS_PAYLOAD - 4 || padded > FS_PAYLOAD - reply->used - 4)
		return -EOVERFLOW;
	dst = reply->data + reply->used;
	store32(dst, len);
	if (len)
		memcpy(dst + 4, data, len);
	memset(dst + 4 + len, 0, padded - len);
	reply->used += 4 + padded;
	store32(reply->data, ++reply->count);
	return 0;
}

static int value(struct reply *reply, uint32_t number)
{
	unsigned char word[4];

	store32(word, number);
	return append(reply, word, 4);
}

static int decode_request(const struct fragment *fragment, struct request *r)
{
	uint32_t i, pos = 4;

	if (fragment->used < 4)
		return FS_BAD_OP;
	r->op = fragment->operation;
	r->count = le32(fragment->payload);
	if (r->count > FS_ARGS)
		return FS_BAD_OP;
	for (i = 0; i < r->count; i++) {
		uint32_t length;

		if (fragment->used - pos < 4)
			return FS_BAD_OP;
		length = le32(fragment->payload + pos);
		pos += 4;
		if (!length || length > FS_PAYLOAD ||
		    pad4(length) > fragment->used - pos)
			return FS_BAD_OP;
		r->arg[i].length = length;
		r->arg[i].data = fragment->payload + pos;
		pos += pad4(length);
	}
	return pos == fragment->used ? 0 : FS_BAD_OP;
}

/* The compact request is a 32-bit MD record even on AArch64. Ignore
 * all embedded pointers. The first returned argument holds the bitmap
 * of completed operations and the signed FS result, not a host pointer.
 */
static int compact(struct bl_fs_private *p, const struct request *r,
		   int *outcome)
{
	bool reading = r->op == 0x1022;
	const unsigned char *v;
	uint32_t mask, ref, flags, size = 0, done = 0, complete = 0, amount;
	unsigned char status[8];
	bool opened = false;
	int rc = 0, ret;

	if (r->count != (reading ? 2U : 3U) ||
	    r->arg[1].length != (reading ? 40U : 36U))
		goto bad;
	v = r->arg[1].data;
	mask = le32(v);
	flags = le32(v + 12);
	ref = reading ? UINT32_MAX : le32(v + 32);
	amount = le32(v + (reading ? 32 : 28));
	if ((reading && (mask & ~31U)) || (!reading && (mask & ~53U)))
		goto bad;
	if (reading && (!(mask & 1) || !(mask & 16))) {
		rc = FS_IO;
		goto finish;
	}
	if (reading && (mask & 8) && amount > FS_PAYLOAD - 36)
		goto bad;
	if (!reading && (mask & 32) && amount > r->arg[2].length)
		goto bad;
	if (ref > INT32_MAX) {
		if (!(mask & 1))
			goto bad;
		rc = open_file(p, &r->arg[0], flags, reading);
		if (rc < 0)
			goto finish;
		ref = (uint32_t)rc;
		complete |= 1;
		opened = true;
		rc = 0;
	} else if (ref_index(p, ref, false) < 0) {
		rc = FS_BAD_HANDLE;
		goto finish;
	}
	if (reading && (mask & 2)) {
		rc = get_size(p, ref, &size);
		if (rc < 0)
			goto cleanup;
		complete |= 2;
	}
	if (mask & 4) {
		rc = seek_file(p, ref, le32(v + (reading ? 20 : 16)),
			       le32(v + (reading ? 24 : 20)));
		if (rc < 0)
			goto cleanup;
		complete |= 4;
		rc = 0;
	}
	if (reading && (mask & 8)) {
		rc = read_file(p, ref, amount, &done);
		if (rc < 0)
			goto cleanup;
		complete |= 8;
	} else if (!reading && (mask & 32)) {
		rc = write_file(p, ref, &r->arg[2], amount, &done);
		if (rc < 0)
			goto cleanup;
		complete |= 32;
	}
	if (mask & 16) {
		rc = drop_handle(p, ref, false);
		if (!rc)
			complete |= 16;
	}
	goto finish;
cleanup:
	if (opened || (mask & 16))
		drop_handle(p, ref, false);
	goto finish;
bad:
	*outcome = FS_BAD_OP;
	return value(&p->answer, (uint32_t)FS_BAD_OP);
finish:
	*outcome = rc;
	store32(status, complete);
	store32(status + 4, (uint32_t)rc);
	ret = append(&p->answer, status, sizeof(status));
	if (!ret)
		ret = value(&p->answer, reading ? size : ref);
	if (!ret)
		ret = value(&p->answer, done);
	if (!ret && reading)
		ret = append(&p->answer, p->transfer, done);
	return ret;
}

static int disk_info(struct bl_fs_private *p, unsigned char *out)
{
	struct statfs st;

	if (fstatfs(p->store, &st) || st.f_bsize < 512)
		return FS_IO;
	store32(out + 48, 512);
	store32(out + 52, (uint32_t)(st.f_bsize / 512));
	store32(out + 56, st.f_blocks > UINT32_MAX ? UINT32_MAX : (uint32_t)st.f_blocks);
	store32(out + 64, 512);
	return 0;
}


static int cluster_bytes(const struct bl_fs_private *p)
{
	struct statfs st;

	if (fstatfs(p->store, &st) || st.f_bsize < 512 || st.f_bsize > INT_MAX)
		return FS_IO;
	return (int)st.f_bsize;
}

/* +0x2393c..0x239d0. The original counts an extra cluster for every
 * nonempty file, including exact multiples of the cluster size.
 */
static int directory_total(struct bl_fs_private *p, int id, uint32_t flags,
			   bool size)
{
	uint64_t result = 0;
	int i, step = cluster_bytes(p);

	if (step < 0)
		return step;
	if (!p->files[id].directory)
		return FS_BAD_OP;
	for (i = 0; i < p->count; i++) {
		const struct object *obj = &p->files[i];
		int parent = obj->parent;

		if (!obj->live || parent < 0)
			continue;
		if (size || (flags & 16)) {
			while (parent >= 0 && parent != id)
				parent = p->files[parent].parent;
		}
		if (parent != id)
			continue;
		if (size) {
			if (!obj->directory && obj->size)
				result += obj->size / (unsigned int)step + 1;
		} else if (flags & (obj->directory ? 8U : 4U)) {
			result++;
		}
	}
	if (size && flags != 2)
		result *= (unsigned int)step;
	return result > INT_MAX ? FS_IO : (int)result;
}

static int dispatch(struct bl_fs *s, const struct request *r, int *result)
{
	struct bl_fs_private *p = s->private_data;
	struct reply *out = &p->answer;
	const struct packet *a = r->arg;
	unsigned char block[84] = { 0 };
	struct path path;
	uint32_t n = 0, param, type, serial, alt;
	int rc = FS_BAD_OP, ret;

#define WORD(k) (a[k].length == 4)
#define NUMBER(k) le32(a[k].data)
#define BYTE(k) (a[k].length == 1 || a[k].length == 4)
	switch (r->op) {
	case 0x1001: /* Open */
		if (r->count == 2 && WORD(1))
			rc = open_file(p, &a[0], NUMBER(1), false);
		break;
	case 0x1002: /* Seek, signed offset and origin */
		if (r->count == 3 && WORD(0) && WORD(1) && WORD(2))
			rc = seek_file(p, NUMBER(0), NUMBER(1), NUMBER(2));
		break;
	case 0x1003: /* Read */
		if (r->count != 2 || !WORD(0) || !WORD(1) ||
		    NUMBER(1) > FS_PAYLOAD - 24)
			break;
		rc = read_file(p, NUMBER(0), NUMBER(1), &n);
		*result = rc;
		ret = value(out, (uint32_t)rc);
		if (!ret)
			ret = value(out, n);
		return ret ? ret : append(out, p->transfer, n);
	case 0x1004: /* Write */
		if (r->count != 3 || !WORD(0) || !WORD(2))
			break;
		rc = write_file(p, NUMBER(0), &a[1], NUMBER(2), &n);
		*result = rc;
		ret = value(out, (uint32_t)rc);
		return ret ? ret : value(out, n);
	case 0x1005:
	case 0x1014: /* Close, FindClose */
		if (r->count == 1 && WORD(0))
			rc = drop_handle(p, NUMBER(0), r->op == 0x1014);
		break;
	case 0x1006:
	case 0x1017: /* CloseAll, Shutdown (no arguments in its response) */
		if (r->count)
			break;
		memset(p->handles, 0, sizeof(p->handles));
		rc = 0;
		if (r->op == 0x1017) {
			*result = 0;
			return 0;
		}
		break;
	case 0x1007:
	case 0x1008:
	case 0x100b:
	case 0x100f: /* CreateDir, RemoveDir, Rename, Delete */
		if (r->count == (r->op == 0x100b ? 2U : 1U))
			rc = change_entry(p, r);
		break;
	case 0x100c: /* Move: two path arguments and a flag word */
		if (r->count == 3 && WORD(2))
			rc = copy_entry(p, r, NUMBER(2));
		break;
	case 0x1018: /* XDelete: directory path and selection mask */
		if (r->count == 2 && WORD(1))
			rc = xdelete(p, &a[0], NUMBER(1));
		break;
	case 0x1009: /* GetFileSize */
		if (r->count != 1 || !WORD(0))
			break;
		rc = get_size(p, NUMBER(0), &n);
		*result = rc;
		ret = value(out, (uint32_t)rc);
		return ret ? ret : value(out, n);
	case 0x100a:
	case 0x100d:
	case 0x1010:
	case 0x1025: /* GetFolderSize, Count, GetAttributes, GetFileDetail */
		if (r->op == 0x100a || r->op == 0x100d) {
			if (r->count != 2 || !WORD(1))
				break;
		} else if (r->count != 1) {
			break;
		}
		rc = resolve(p, &a[0], &path, false);
		if (!rc && path.id < 0)
			rc = FS_NO_FILE;
		if (r->op == 0x1025) {
			if (!rc) {
				const struct object *obj = &p->files[path.id];

				store64(block, (uint64_t)obj->modified);
				store64(block + 8, (uint64_t)obj->accessed);
				store64(block + 16, (uint64_t)obj->changed);
			}
			*result = rc;
			ret = value(out, (uint32_t)rc);
			return ret ? ret : append(out, block, 24);
		}
		if (!rc) {
			if (r->op == 0x1010)
				rc = (int)attributes(&p->files[path.id]);
			else
				rc = directory_total(p, path.id, NUMBER(1),
						     r->op == 0x100a);
		}
		break;
	case 0x100e: /* GetDiskInfo always uses the stock system root. */
		if (r->count > 2 || (r->count == 2 && !WORD(1)))
			break;
		if (r->count && !(WORD(0) && NUMBER(0) == 'Z')) {
			rc = resolve(p, &a[0], &path, false);
			if (rc)
				break;
			if (path.id != child(p, -1, "Z")) {
				rc = FS_DENIED;
				break;
			}
		}
		rc = disk_info(p, block);
		*result = rc;
		ret = value(out, (uint32_t)rc);
		return ret ? ret : append(out, block, sizeof(block));
	case 0x1011: /* Open with an 8-byte hint, +0x19260 */
		if (r->count != 3 || !WORD(1) || a[2].length != 8)
			break;
		rc = open_file(p, &a[0], NUMBER(1), false);
		*result = rc;
		ret = value(out, (uint32_t)rc);
		return ret ? ret : append(out, a[2].data, 8);
	case 0x1012: /* FindFirst */
	case 0x1013: /* FindNext */
		if (r->op == 0x1012) {
			if (r->count != 4 || !BYTE(1) || !BYTE(2) || !WORD(3))
				break;
		} else if (r->count != 2 || !WORD(0) || !WORD(1)) {
			break;
		}
		rc = find(p, r, block, &n);
		*result = rc;
		ret = value(out, (uint32_t)rc);
		if (!ret)
			ret = append(out, block, 52);
		return ret ? ret : append(out, p->transfer, n);
	case 0x101a: /* GetDrive, system only */
		if (r->count != 3 || !WORD(0) || !WORD(1) || !WORD(2))
			break;
		type = NUMBER(0);
		serial = NUMBER(1);
		alt = NUMBER(2);
		if (type == 4 && (serial == 1 || serial == 2) &&
		    (alt == 1 || alt == 2 || !(alt & 3)))
			rc = child(p, -1, "Z") >= 0 ? 'Z' : FS_NO_PATH;
		break;
	case 0x101b: /* GetClusterSize */
		if (r->count != 1 || !WORD(0))
			break;
		param = NUMBER(0);
		if (param > 127 || !volume((char)param) ||
		    child(p, -1, (char[]){ (char)param, 0 }) < 0)
			rc = FS_BAD_DRIVE;
		else
			rc = cluster_bytes(p);
		break;
	case 0x1022:
	case 0x1024:
		return compact(p, r, result);
	default:
		/* +0x19774..0x197bc, unknown operation. No pass-through. */
		s->unsupported++;
		break;
	}
#undef BYTE
#undef NUMBER
#undef WORD
	*result = rc;
	return value(out, (uint32_t)rc);
}

/* Diagnostics must not resolve names, touch storage, enable an access or
 * inspect file data. Only use the drive prefix of known path arguments,
 * or the actual handle for writes. A denied operation is still an attempt.
 */
static unsigned int path_drive(const struct packet *a)
{
	if (a->length < 6 || (a->length & 1) || a->data[1] ||
	    a->data[2] != ':' || a->data[3])
		return 0;
	return a->data[0];
}

static unsigned int handle_drive(struct bl_fs_private *p, uint32_t ref)
{
	int i = ref_index(p, ref, false);

	return i < 0 ? 0 : (unsigned int)p->files[drive_of(p, p->handles[i].id)].name[0];
}

static bool protected_drive(unsigned int d)
{
	return d == 'X' || d == 'Y';
}

static bool nv_drive(unsigned int d)
{
	return d == 'Z' || d == 'V' || d == 'S';
}

static void account_request(struct bl_fs *s, const struct request *r)
{
	const struct packet *a = r->arg;
	unsigned int first, second = 0;
	bool modify = false, destination = false;

	if (!r->count)
		return;
	switch (r->op) {
	case 0x1001:
	case 0x1011:
		if (r->count < 2 || a[1].length != 4)
			return;
		first = path_drive(&a[0]);
		modify = (le32(a[1].data) & (FS_CREATE | FS_TRUNCATE)) != 0;
		break;
	case 0x1004:
		if (r->count != 3 || a[0].length != 4 || a[2].length != 4)
			return;
		first = handle_drive(s->private_data, le32(a[0].data));
		modify = true;
		break;
	case 0x1007:
	case 0x1008:
	case 0x100f:
	case 0x1018:
	case 0x1021: /* Restore would replace the selected destination. */
		first = path_drive(&a[0]);
		modify = true;
		break;
	case 0x100b:
	case 0x100c:
		if (r->count < 2)
			return;
		first = path_drive(&a[0]);
		second = path_drive(&a[1]);
		modify = r->op == 0x100b;
		destination = true;
		break;
	case 0x100e:
	case 0x101b:
		first = a[0].length == 4 ? le32(a[0].data) : path_drive(&a[0]);
		break;
	case 0x100a:
	case 0x100d:
	case 0x1010:
	case 0x1012:
	case 0x1022:
	case 0x1025:
		first = path_drive(&a[0]);
		break;
	case 0x1024: {
		uint32_t ref, mask;

		if (r->count != 3 || a[1].length != 36)
			return;
		mask = le32(a[1].data);
		ref = le32(a[1].data + 32);
		modify = (mask & 32) != 0;
		if (ref <= INT32_MAX) {
			/* The supplied name is ignored when reusing a handle. */
			first = handle_drive(s->private_data, ref);
		} else if (mask & 1) {
			first = path_drive(&a[0]);
			modify = modify || !!(le32(a[1].data + 12) & (FS_CREATE | FS_TRUNCATE));
		} else {
			return;
		}
		break;
	}
	default:
		return;
	}
	if (protected_drive(first) || protected_drive(second))
		s->protect_ops++;
	if ((modify && protected_drive(first)) || (destination && protected_drive(second)))
		s->protect_write_ops++;
	if ((modify && nv_drive(first)) || (destination && nv_drive(second)))
		s->nv_write_ops++;
}

static int process(struct bl_fs *s, const struct request *r, int *result)
{
	int ret;

	account_request(s, r);
	ret = dispatch(s, r, result);
	if (!ret && *result < 0 && !s->first_failed_op) {
		s->first_failed_op = r->op >= 0x1001 && r->op <= 0x1025 ? r->op : 0xffff;
		s->first_failed_result = *result;
	}
	return ret;
}

static int wait_port(int fd, short events, int64_t deadline)
{
	struct pollfd p = { .fd = fd, .events = events };
	int64_t now = milliseconds();
	int ms, ret;

	if (now < 0 || deadline < 0)
		return -EIO;
	ms = deadline <= now ? 0 :
		(deadline - now > INT_MAX ? INT_MAX : (int)(deadline - now));
	ret = poll(&p, 1, ms);
	if (ret < 0)
		return -errno;
	if (!ret)
		return 0;
	if (p.revents & (POLLERR | POLLHUP | POLLNVAL))
		return -ENOLINK;
	return p.revents & events ? 1 : -EIO;
}

static int send_reply(struct bl_fs *s, const struct fragment *f,
		      uint32_t channel, uint32_t slot)
{
	const struct reply *r = &s->private_data->answer;
	unsigned char frame[FS_HEADER + FS_FRAGMENT];
	uint32_t pos = 0;
	int64_t deadline = milliseconds();
	int ret;

	if (deadline < 0)
		return -EIO;
	deadline += FS_WRITE_TIMEOUT;
	while (pos < r->used) {
		uint32_t count = r->used - pos;
		bool more = count > FS_FRAGMENT;
		ssize_t n;

		if (more)
			count = FS_FRAGMENT;
		store32(frame, f->cookie | (more ? FS_MORE : 0U));
		store32(frame + 4, count + FS_HEADER);
		store32(frame + 8, (channel & 0xffff0000U) | FS_TX);
		store32(frame + 12, slot);
		store32(frame + 16, f->operation | 0xffff0000U);
		memcpy(frame + FS_HEADER, r->data + pos, count);
		for (;;) {
			int64_t now = milliseconds();

			if (now < 0 || now >= deadline)
				return -ETIMEDOUT;
			n = write(s->fd, frame, count + FS_HEADER);
			if (n >= 0)
				break;
			if (errno != EAGAIN)
				return -errno;
			/* RX is the only waitqueue in port_char_dev_poll().
			 * Recheck free TX room within the original deadline.
			 */
			ret = wait_port(s->fd, POLLOUT,
					now + 10 < deadline ? now + 10 : deadline);
			if (ret < 0)
				return ret;
		}
		if ((size_t)n != count + FS_HEADER)
			return -EIO;
		pos += count;
	}
	return 0;
}

static int consume(struct bl_fs *s, const unsigned char *frame,
		   size_t size, int64_t now)
{
	struct bl_fs_private *p = s->private_data;
	struct request request = { 0 };
	struct fragment *f;
	uint32_t flags, channel, slot, op, count;
	int result = FS_BAD_OP, ret;

	if (size < FS_HEADER + 1 || size > FS_HEADER + FS_FRAGMENT ||
	    le32(frame + 4) != size)
		return -EBADMSG;
	flags = le32(frame);
	channel = le32(frame + 8);
	slot = le32(frame + 12);
	op = le32(frame + 16);
	if (slot >= FS_SLOTS || (channel & 0xffffU) != FS_RX ||
	    (op & 0xffff0000U))
		return -EPROTO;
	f = &p->pieces[slot];
	count = (uint32_t)size - FS_HEADER;
	if (f->used) {
		if (f->operation != op ||
		    f->cookie != (flags & ~(FS_MORE | FS_FIRST)))
			return -EPROTO;
	} else {
		f->operation = op;
		f->cookie = flags & ~(FS_MORE | FS_FIRST);
		f->deadline = now + FS_TIMEOUT;
	}
	if (count > sizeof(f->payload) - f->used)
		return -EMSGSIZE;
	memcpy(f->payload + f->used, frame + FS_HEADER, count);
	f->used += count;
	s->packets++;
	if (flags & FS_MORE)
		return 0;

	s->requests++;
	init_reply(&p->answer);
	if (decode_request(f, &request))
		ret = value(&p->answer, (uint32_t)FS_BAD_OP);
	else
		ret = process(s, &request, &result);
	if (ret)
		return ret;
	s->last_result = result;
	if (result == FS_DENIED)
		s->denied++;
	if (result == FS_NO_FILE || result == FS_NO_PATH)
		s->missing++;
	ret = send_reply(s, f, channel, slot);
	if (ret)
		return ret;
	s->responses++;
	f->used = 0;
	f->deadline = 0;
	return 1;
}


static int read_attribute(const char *path, char *buf, size_t cap)
{
	ssize_t n;
	int fd, ret;

	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0)
		return -errno;
	ret = filesystem(fd, SYSFS_MAGIC_BL);
	if (!ret) {
		do {
			n = read(fd, buf, cap - 1);
		} while (n < 0 && errno == EINTR);
		if (n < 0)
			ret = -errno;
		else if (!n || (size_t)n >= cap - 1 || buf[n - 1] != '\n' ||
			 memchr(buf, 0, (size_t)n))
			ret = -EPROTO;
		else {
			buf[n] = 0;
			ret = 0;
		}
	}
	close(fd);
	return ret;
}

/* Image +0x1dd7520, +0x8be580. Verify the kernel's own registration
 * instead of opening an arbitrary character special file with this name.
 */
static int check_identity(const struct stat *st)
{
	char path[80], major_line[40], text[1024], *p, *next;
	bool have_name = false, have_major = false, have_minor = false;
	unsigned int maj;
	int ret;

	if (!S_ISCHR(st->st_mode) || minor(st->st_rdev) != 4U)
		return -ENODEV;
	if (st->st_uid || (st->st_mode & 0077))
		return -EACCES;
	maj = major(st->st_rdev);
	if (!maj)
		return -ENODEV;
	ret = read_attribute("/sys/kernel/ccci/version", text, sizeof(text));
	if (ret)
		return ret;
	if (strcmp(text, "6\n"))
		return -EPROTONOSUPPORT;
	snprintf(path, sizeof(path), "/sys/dev/char/%u:%u/uevent",
		 maj, 4U);
	snprintf(major_line, sizeof(major_line), "MAJOR=%u", maj);
	ret = read_attribute(path, text, sizeof(text));
	if (ret)
		return ret;
	for (p = text; *p; p = next) {
		next = strchr(p, '\n');
		if (!next)
			return -EPROTO;
		*next++ = 0;
		if (!strncmp(p, "DEVNAME=", 8)) {
			if (have_name || strcmp(p, "DEVNAME=ccci_fs"))
				return -ENODEV;
			have_name = true;
		} else if (!strncmp(p, "MAJOR=", 6)) {
			if (have_major || strcmp(p, major_line))
				return -ENODEV;
			have_major = true;
		} else if (!strncmp(p, "MINOR=", 6)) {
			if (have_minor || strcmp(p, "MINOR=4"))
				return -ENODEV;
			have_minor = true;
		}
	}
	return have_name && have_major && have_minor ? 0 : -ENODEV;
}

static int acquire_port(void)
{
	struct stat before, after;
	int fd, ret;

	ret = bl_wait_char_node(FS_DEVICE, "/sys/class/ccci_node/ccci_fs",
			     2000, &before);
	if (ret)
		return ret;
	ret = check_identity(&before);
	if (ret)
		return ret;
	fd = open(FS_DEVICE, O_RDWR | O_NONBLOCK | O_NOFOLLOW |
		  O_NOCTTY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	if (flock(fd, LOCK_EX | LOCK_NB))
		ret = errno == EWOULDBLOCK ? -EBUSY : -errno;
	else if (fstat(fd, &after))
		ret = -errno;
	else if (before.st_rdev != after.st_rdev || before.st_dev != after.st_dev ||
		 before.st_ino != after.st_ino)
		ret = -ESTALE;
	else
		ret = check_identity(&after);
	if (!ret) {
		/* The caller starts the modem only after the pipe notification.
		 * Reject any packet queued by an earlier generation.
		 */
		ret = wait_port(fd, POLLIN, milliseconds());
		if (ret > 0)
			ret = -EBUSY;
	}
	if (ret) {
		close(fd);
		return ret;
	}
	return fd;
}


static int start_source(struct bl_fs *s, const char *root, bool nvdata)
{
	struct bl_fs_private *p;
	int ret;

	if (!s || (!nvdata && !root) || (nvdata && root))
		return -EINVAL;
	if (s->private_data)
		return -EBUSY;
	*s = (struct bl_fs)BL_FS_INIT;
	if (getuid() || geteuid())
		return -EPERM;
	p = calloc(1, sizeof(*p));
	if (!p)
		return nvdata ? nv_local(&s->nv, "index_alloc", -ENOMEM) : -ENOMEM;
	p->store = -1;
	p->calibration_fd = -1;
	s->owner = getpid();
	s->private_data = p;
	ret = nvdata ? 0 : snapshot(p, root, -1, NULL);
	if (!ret) {
		ret = acquire_port();
		if (ret >= 0) {
			s->fd = ret;
			ret = nvdata ? snapshot(p, NULL, s->fd, &s->nv) : 0;
			if (ret && nvdata)
				nv_local(&s->nv, "index_tmpfs", ret);
			if (!ret && nvdata)
				s->nv_indexed = (unsigned int)p->source_files;
		} else if (nvdata) {
			nv_local(&s->nv, "index_port", ret);
		}
	}
	if (ret < 0) {
		s->error = ret;
		bl_fs_stop(s);
		return ret;
	}
	return 0;
}

int bl_fs_start(struct bl_fs *s, const char *root)
{
	return start_source(s, root, false);
}

int bl_fs_start_nvdata(struct bl_fs *s)
{
	return start_source(s, NULL, true);
}

int bl_fs_read(struct bl_fs *s, int timeout_ms)
{
	unsigned char frame[FS_HEADER + FS_FRAGMENT];
	struct bl_fs_private *p;
	int64_t now, deadline;
	int i, ret;
	ssize_t n;

	if (!s || timeout_ms < 0)
		return -EINVAL;
	if (!s->private_data || s->fd < 0 || s->owner != getpid())
		return -ENOTCONN;
	if (s->error)
		return s->error;
	p = s->private_data;
	ret = ram_only();
	if (ret)
		goto error;
	now = milliseconds();
	if (now < 0) {
		ret = -EIO;
		goto error;
	}
	deadline = now + timeout_ms;
	for (i = 0; i < FS_SLOTS; ++i)
		if (p->pieces[i].used && p->pieces[i].deadline < deadline)
			deadline = p->pieces[i].deadline;
	ret = wait_port(s->fd, POLLIN, deadline);
	if (ret == -EINTR)
		return 0;
	if (ret < 0)
		goto error;
	now = milliseconds();
	if (now < 0) {
		ret = -EIO;
		goto error;
	}
	for (i = 0; i < FS_SLOTS; ++i) {
		if (p->pieces[i].used && now >= p->pieces[i].deadline) {
			ret = -ETIMEDOUT;
			goto error;
		}
	}
	if (!ret)
		return 0;
	n = read(s->fd, frame, sizeof(frame));
	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return 0;
	if (n <= 0) {
		ret = n ? -errno : -ENOLINK;
		goto error;
	}
	ret = consume(s, frame, (size_t)n, now);
	s->nv_fetched = p->fetched;
	if (p->calibration_error) {
		ret = p->calibration_error;
		goto error;
	}
	if (ret >= 0)
		return ret;
error:
	/* Never retry an operation after an ambiguous response write or
	 * reconnect an old filesystem namespace to a reset modem.
	 */
	s->error = ret;
	return ret;
}

void bl_fs_stop(struct bl_fs *s)
{
	struct bl_fs_private *p;

	if (!s || !s->private_data)
		return;
	p = s->private_data;
	if (s->fd >= 0)
		close(s->fd);
	if (p->store >= 0)
		close(p->store);
	s->fd = -1;
	s->owner = 0;
	s->private_data = NULL;
	/* Drop all volatile changes and release the anonymous tmpfs inode. */
	{
		volatile unsigned char *b = (volatile unsigned char *)p;
		size_t i;

		for (i = 0; i < sizeof(*p); ++i)
			b[i] = 0;
	}
	free(p);
}
