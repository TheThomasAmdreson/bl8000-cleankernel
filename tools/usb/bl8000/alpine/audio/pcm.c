// SPDX-License-Identifier: GPL-2.0-only
/* ALSA UAPI on arm64. Only named BL8000 frontends, no hw:0,0 default. */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include "audio.h"

static bool match_pcm(const struct snd_pcm_info *info, const char *name)
{
	char id[sizeof(info->id)];
	int n = snprintf(id, sizeof(id), "%s (*)", name);

	return n > 0 && n < (int)sizeof(id) && !memcmp(info->id, id, (size_t)n + 1);
}

/* Empty direction returns ENOENT in sound/core/pcm.c. No PCM is opened
 * here. SNDRV_CTL_IOCTL_PCM_INFO describes both usage and identity. */
static int find_pcm(struct bl_sound *s, const char *name, int dir, bool require_idle)
{
	int device = -1, found = -ENOENT;

	for (;;) {
		int prev = device;
		int stream;

		if (ioctl(s->control, SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE, &device) < 0)
			return -errno;
		if (device == -1)
			return found;
		if (device <= prev || device > 255)
			return -EPROTO;
		for (stream = 0; stream <= 1; ++stream) {
			struct snd_pcm_info info = { .stream = stream, .device = (unsigned int)device };

			if (ioctl(s->control, SNDRV_CTL_IOCTL_PCM_INFO, &info) < 0) {
				if (errno == ENOENT)
					continue;
				return -errno;
			}
			if (info.card != s->card || info.stream != stream || info.subdevice ||
			    info.device != (unsigned int)device || info.subdevices_count != 1)
				return -EPROTO;
			if (require_idle && info.subdevices_avail != 1)
				return -EBUSY;
			if (stream == dir && match_pcm(&info, name)) {
				if (found >= 0)
					return -EEXIST;
				found = device;
			}
		}
	}
}

int bl_pcm_device(struct bl_sound *s, const char *name, int dir)
{
	return find_pcm(s, name, dir, false);
}

int bl_pcm_idle(struct bl_sound *s, const char *name, int dir)
{
	int ret = find_pcm(s, name, dir, true);

	return ret < 0 ? ret : 0;
}

int bl_pcm_open(struct bl_sound *s, const char *name, int dir)
{
	struct snd_pcm_info info = {};
	char path[80];
	int fd, err, id = bl_pcm_device(s, name, dir);

	if (id < 0)
		return id;
	snprintf(path, sizeof(path), "/dev/snd/pcmC%dD%d%c", s->card, id,
		 dir == SNDRV_PCM_STREAM_CAPTURE ? 'c' : 'p');
	fd = bl_node(path);
	if (fd < 0)
		return fd;
	if (ioctl(fd, SNDRV_PCM_IOCTL_INFO, &info) < 0)
		err = -errno;
	else if (info.card != s->card || info.device != (unsigned int)id ||
		 info.subdevice || info.stream != dir || !match_pcm(&info, name))
		err = -ESTALE;
	else
		return fd;
	close(fd);
	return err;
}

static void mask(struct snd_pcm_hw_params *p, int key, unsigned int point)
{
	struct snd_mask *m = &p->masks[key - SNDRV_PCM_HW_PARAM_FIRST_MASK];

	m->bits[point >> 5] = 1U << (point & 31);
}

static void exact(struct snd_pcm_hw_params *p, int key, unsigned int n)
{
	struct snd_interval *i = &p->intervals[key - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];

	i->min = i->max = n;
	i->integer = 1;
}

static bool fixed(const struct snd_pcm_hw_params *p, int key, unsigned int n)
{
	const struct snd_interval *i = &p->intervals[key - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];

	return !i->empty && !i->openmin && !i->openmax && i->min == n && i->max == n;
}

static int pcm_setup(int fd, unsigned int rate, unsigned int channels,
		     unsigned int period, unsigned int periods, bool hostless)
{
	struct snd_pcm_hw_params p = { .flags = SNDRV_PCM_HW_PARAMS_NORESAMPLE };
	struct snd_pcm_sw_params sw = {};
	unsigned int i, buffer;

	if (period < 1 || period > 8192 || periods < 2 || periods > 16 ||
	    !channels || channels > 2 || rate < 8000 || rate > BL_AUDIO_RATE)
		return -EINVAL;
	buffer = periods * period;
	mask(&p, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
	mask(&p, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
	mask(&p, SNDRV_PCM_HW_PARAM_SUBFORMAT, SNDRV_PCM_SUBFORMAT_STD);
	for (i = 0; i < BL_AUDIO_COUNT(p.intervals); ++i)
		p.intervals[i].max = UINT_MAX;
	exact(&p, SNDRV_PCM_HW_PARAM_CHANNELS, channels);
	exact(&p, SNDRV_PCM_HW_PARAM_RATE, rate);
	exact(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, period);
	exact(&p, SNDRV_PCM_HW_PARAM_PERIODS, periods);
	exact(&p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE, buffer);
	p.rmask = UINT_MAX;
	if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &p) < 0)
		return -errno;
	if (!fixed(&p, SNDRV_PCM_HW_PARAM_RATE, rate) ||
	    !fixed(&p, SNDRV_PCM_HW_PARAM_CHANNELS, channels) ||
	    !fixed(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, period) ||
	    !fixed(&p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE, buffer) ||
	    !fixed(&p, SNDRV_PCM_HW_PARAM_FRAME_BITS, 16U * channels))
		return -EPROTO;
	sw.period_step = 1;
	sw.avail_min = period;
	sw.xfer_align = 1;
	sw.start_threshold = buffer;
	sw.stop_threshold = buffer;
	if (ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw) < 0)
		return -errno;
	if (hostless) {
		/* No AP ring for hostless speech. 4.19 considers the empty
		 * playback PCM ready only at its real (64-bit) boundary. */
		if (sw.boundary <= buffer || sw.boundary % buffer)
			return -EPROTO;
		sw.stop_threshold = sw.boundary;
		if (ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw) < 0)
			return -errno;
	}
	if (ioctl(fd, SNDRV_PCM_IOCTL_PREPARE, 0UL) < 0)
		return -errno;
	return 0;
}

int bl_pcm_setup(int fd, unsigned int rate, unsigned int channels,
		 unsigned int period, unsigned int periods)
{
	return pcm_setup(fd, rate, channels, period, periods, false);
}

int bl_hostless_setup(int fd)
{
	return pcm_setup(fd, 48000, 2, 1024, 2, true);
}

static int64_t milliseconds(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_BOOTTIME, &ts))
		return -1;
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* No automatic retries after XRUN, suspend or data loss. Limit both
 * time without progress and time spent on a single user request. */
int bl_pcm_transfer(int fd, bool capture, void *samples, size_t frames)
{
	unsigned long cmd = capture ? SNDRV_PCM_IOCTL_READI_FRAMES : SNDRV_PCM_IOCTL_WRITEI_FRAMES;
	struct pollfd wait = { .fd = fd, .events = capture ? POLLIN : POLLOUT };
	int64_t then = milliseconds(), last = then, deadline;
	size_t done = 0;

	if (!samples || frames < 1920 || frames > BL_AUDIO_RATE * BL_AUDIO_LIMIT ||
	    frames % 480 || then < 0)
		return -EINVAL;
	deadline = then + (int64_t)frames * 1000 / BL_AUDIO_RATE + 2000;
	if (bl_audio_cancelled)
		return -EINTR;
	if (capture && ioctl(fd, SNDRV_PCM_IOCTL_START, 0UL) < 0)
		return -errno;
	while (done < frames) {
		struct snd_xferi x = {
			.frames = frames - done > 480 ? 480 : frames - done,
			.buf = (uint8_t *)samples + BL_AUDIO_FRAME * done,
		};
		int64_t now = milliseconds();
		int ret;

		if (bl_audio_cancelled)
			return -EINTR;
		if (now < last || now > last + 1000 || now > deadline)
			return -ETIMEDOUT;
		if (ioctl(fd, cmd, &x) < 0) {
			if (errno == EINTR)
				continue;
			if (errno != EAGAIN)
				return -errno;
			ret = poll(&wait, 1, 250);
			if (ret < 0 && errno != EINTR)
				return -errno;
			if (ret > 0 && (wait.revents & (POLLHUP | POLLERR | POLLNVAL)))
				return -EPIPE;
			continue;
		}
		if (x.result <= 0 || (snd_pcm_uframes_t)x.result > x.frames)
			return -EIO;
		done += (size_t)x.result;
		last = now;
	}
	return 0;
}

/* A non-blocking drain in 4.19 returns EAGAIN even if all samples have
 * just played. POLLERR also represents SETUP. Confirm the final state. */
int bl_pcm_drain(int fd)
{
	struct pollfd p = { .fd = fd, .events = POLLOUT };
	struct snd_pcm_status before = {};
	int64_t start = milliseconds();

	if (start < 0)
		return -EIO;
	/* DRAIN itself converts an existing XRUN to SETUP on this kernel. */
	if (ioctl(fd, SNDRV_PCM_IOCTL_STATUS, &before) < 0)
		return -errno;
	if (before.state != SNDRV_PCM_STATE_RUNNING)
		return -EPIPE;
	if (ioctl(fd, SNDRV_PCM_IOCTL_DRAIN, 0UL) < 0 && errno != EAGAIN)
		return -errno;
	for (;;) {
		struct snd_pcm_status status = {};
		int64_t now = milliseconds();

		if (bl_audio_cancelled)
			return -EINTR;
		if (now < start || now > start + 1000)
			return -ETIMEDOUT;
		if (ioctl(fd, SNDRV_PCM_IOCTL_STATUS, &status) < 0)
			return -errno;
		if (status.state == SNDRV_PCM_STATE_SETUP)
			return 0;
		if (status.state != SNDRV_PCM_STATE_DRAINING)
			return -EPIPE;
		if (poll(&p, 1, 30) < 0 && errno != EINTR)
			return -errno;
	}
}

int bl_pcm_close(int fd)
{
	int ret = 0;

	if (fd < 0)
		return 0;
	if (ioctl(fd, SNDRV_PCM_IOCTL_DROP, 0UL) < 0 && errno != EBADFD)
		ret = -errno;
	if (ioctl(fd, SNDRV_PCM_IOCTL_HW_FREE, 0UL) < 0 && errno != EBADFD && !ret)
		ret = -errno;
	if (close(fd) && !ret)
		ret = -errno;
	return ret;
}
