// SPDX-License-Identifier: GPL-2.0-only
/* Private diagnostic clip. Never attached to reports or sent over USB. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "audio.h"

#define HEADER 44U

static void store32(uint8_t *p, uint32_t v)
{
	p[0] = v;
	p[1] = v >> 8;
	p[2] = v >> 16;
	p[3] = v >> 24;
}

static void make_header(uint8_t *h, size_t size)
{
	memset(h, 0, HEADER);
	memcpy(h, "RIFF", 4);
	store32(h + 4, 36 + size);
	memcpy(h + 8, "WAVEfmt ", 8);
	store32(h + 16, 16);
	h[20] = 1;
	h[22] = BL_AUDIO_CHANNELS;
	store32(h + 24, BL_AUDIO_RATE);
	store32(h + 28, BL_AUDIO_RATE * BL_AUDIO_FRAME);
	h[32] = BL_AUDIO_FRAME;
	h[34] = 16;
	memcpy(h + 36, "data", 4);
	store32(h + 40, size);
}

int bl_clip_absent(int dir)
{
	struct stat st;

	if (!fstatat(dir, BL_AUDIO_WAV, &st, AT_SYMLINK_NOFOLLOW))
		return -EEXIST;
	return errno == ENOENT ? 0 : -errno;
}

static int write_all(int fd, const uint8_t *p, size_t len)
{
	while (len) {
		ssize_t n;

		if (bl_audio_cancelled)
			return -EINTR;
		n = write(fd, p, len);
		if (n < 0)
			return -errno;
		if (!n)
			return -EIO;
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

int bl_clip_create(struct bl_sound *s, const void *samples, size_t size)
{
	uint8_t h[HEADER];
	int fd, ret;

	if (!size || size % BL_AUDIO_FRAME || size > BL_AUDIO_FRAME * BL_AUDIO_RATE * BL_AUDIO_LIMIT)
		return -EINVAL;
	make_header(h, size);
	fd = openat(s->directory, ".", O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
	if (fd < 0)
		return -errno;
	ret = write_all(fd, h, sizeof(h));
	if (!ret)
		ret = write_all(fd, samples, size);
	if (!ret && bl_audio_cancelled)
		ret = -EINTR;
	if (!ret && linkat(fd, "", s->directory, BL_AUDIO_WAV, AT_EMPTY_PATH))
		ret = -errno;
	if (close(fd) && !ret)
		ret = -errno;
	return ret;
}

static int clip_get(int dir, size_t *size)
{
	struct stat st, base;
	uint8_t h[HEADER], want[HEADER];
	int fd, ret = -EINVAL;

	fd = openat(dir, BL_AUDIO_WAV, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &st) || fstat(dir, &base)) {
		ret = -errno;
		goto fail;
	}
	if (st.st_dev != base.st_dev || !S_ISREG(st.st_mode) || st.st_uid || st.st_nlink != 1 ||
	    (st.st_mode & 07777) != 0600 || st.st_size <= HEADER ||
	    st.st_size > HEADER + BL_AUDIO_LIMIT * BL_AUDIO_RATE * BL_AUDIO_FRAME)
		goto fail;
	*size = (size_t)st.st_size - HEADER;
	if (*size % (BL_AUDIO_FRAME * BL_AUDIO_RATE) || read(fd, h, sizeof(h)) != (ssize_t)sizeof(h))
		goto fail;
	make_header(want, *size);
	if (memcmp(want, h, sizeof(h)))
		goto fail;
	return fd;
fail:
	close(fd);
	return ret;
}

int bl_clip_read(int dir, void **buf, size_t *size)
{
	size_t copied = 0;
	int ret = 0, fd = clip_get(dir, size);
	uint8_t *data;

	*buf = NULL;
	if (fd < 0)
		return fd;
	data = malloc(*size);
	if (!data) {
		close(fd);
		return -ENOMEM;
	}
	while (copied < *size) {
		ssize_t n;

		if (bl_audio_cancelled) {
			ret = -EINTR;
			break;
		}
		n = read(fd, data + copied, *size - copied);
		if (n <= 0) {
			ret = n < 0 ? -errno : -EIO;
			break;
		}
		copied += (size_t)n;
	}
	close(fd);
	if (ret) {
		explicit_bzero(data, *size);
		free(data);
		return ret;
	}
	*buf = data;
	return 0;
}

int bl_clip_discard(int dir)
{
	size_t size;
	int fd = clip_get(dir, &size);
	struct stat before, now;
	int ret = 0;

	if (fd < 0)
		return fd;
	if (fstat(fd, &before) || fstatat(dir, BL_AUDIO_WAV, &now, AT_SYMLINK_NOFOLLOW))
		ret = -errno;
	else if (before.st_dev != now.st_dev || before.st_ino != now.st_ino || now.st_nlink != 1)
		ret = -ESTALE;
	else if (unlinkat(dir, BL_AUDIO_WAV, 0))
		ret = -errno;
	close(fd);
	return ret;
}
