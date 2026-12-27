// SPDX-License-Identifier: GPL-2.0-only
/* Direct ALSA UAPI. No mixer presets, D-Bus, libasound or shell. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysinfo.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include "../phone.h"
#include "audio.h"

static const char card_name[] = "mt6877-mt6359";

/* One owner, private RAM, no substitute path. An unrelated open PCM
 * must never be redirected to the physical microphone or speaker. */
int bl_audio_directory(void)
{
	struct stat st;
	struct statfs fs;
	struct sysinfo si;
	int parent, fd, ret;

	if (sysinfo(&si))
		return -errno;
	if (si.totalswap)
		return -EPERM;
	parent = open("/run/bl8000", O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
	if (parent < 0)
		return -errno;
	if (fstat(parent, &st) || fstatfs(parent, &fs)) {
		ret = -errno;
		goto done;
	}
	if (st.st_uid || (st.st_mode & 0022) || fs.f_type != TMPFS_MAGIC) {
		ret = -EPERM;
		goto done;
	}
	if (mkdirat(parent, "audio", 0700) && errno != EEXIST) {
		ret = -errno;
		goto done;
	}
	fd = openat(parent, "audio", O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
	if (fd < 0) {
		ret = -errno;
		goto done;
	}
	if (fstat(fd, &st) || fstatfs(fd, &fs))
		ret = -errno;
	else if (st.st_uid || (st.st_mode & 07777) != 0700 || fs.f_type != TMPFS_MAGIC)
		ret = -EPERM;
	else if (flock(fd, LOCK_EX | LOCK_NB))
		ret = -errno;
	else
		ret = fd;
	if (ret < 0)
		close(fd);
done:
	close(parent);
	return ret;
}

int bl_node(const char *path)
{
	int fd = open(path, O_RDWR | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
	struct stat st;
	int ret;

	if (fd < 0)
		return -errno;
	if (fstat(fd, &st))
		ret = -errno;
	else if (!S_ISCHR(st.st_mode) || major(st.st_rdev) != 116 ||
		 st.st_uid || (st.st_mode & 0077))
		ret = -EACCES;
	else
		return fd;
	close(fd);
	return ret;
}

int bl_card_get(struct bl_sound *s)
{
	unsigned int i;

	for (i = 0; i < 32; ++i) {
		char path[64];
		struct snd_ctl_card_info info = {};
		int fd, err;

		snprintf(path, sizeof(path), "/dev/snd/controlC%u", i);
		fd = bl_node(path);
		if (fd == -ENOENT || fd == -ENODEV)
			continue;
		if (fd < 0)
			return fd;
		if (ioctl(fd, SNDRV_CTL_IOCTL_CARD_INFO, &info) < 0) {
			err = -errno;
			close(fd);
			return err;
		}
		if (info.card == (int)i &&
		    !memcmp(info.name, card_name, sizeof(card_name))) {
			s->control = fd;
			s->card = info.card;
			return 0;
		}
		close(fd);
	}
	return -ENODEV;
}

static int describe(struct bl_sound *s, const char *name, struct snd_ctl_elem_info *info)
{
	size_t len = strlen(name);

	if (!len || len >= sizeof(info->id.name))
		return -EINVAL;
	memset(info, 0, sizeof(*info));
	info->id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	memcpy(info->id.name, name, len + 1);
	if (ioctl(s->control, SNDRV_CTL_IOCTL_ELEM_INFO, info) < 0)
		return -errno;
	if (!info->id.numid || info->id.index || info->id.device || info->id.subdevice ||
	    !(info->access & SNDRV_CTL_ELEM_ACCESS_READ) ||
	    (info->access & (SNDRV_CTL_ELEM_ACCESS_INACTIVE | SNDRV_CTL_ELEM_ACCESS_USER)) ||
	    memcmp(info->id.name, name, len + 1))
		return -EPROTO;
	return 0;
}

int bl_mixer_read(struct bl_sound *s, const char *name, long *out, size_t count)
{
	struct snd_ctl_elem_info info;
	struct snd_ctl_elem_value value = {};
	int ret = describe(s, name, &info);

	if (ret)
		return ret;
	if (info.type != SNDRV_CTL_ELEM_TYPE_INTEGER || info.count != count ||
	    count > BL_AUDIO_COUNT(value.value.integer.value))
		return -EPROTO;
	value.id = info.id;
	if (ioctl(s->control, SNDRV_CTL_IOCTL_ELEM_READ, &value) < 0)
		return -errno;
	memcpy(out, value.value.integer.value, count * sizeof(*out));
	return 0;
}

static int read_element(int fd, struct bl_element *e, long *out)
{
	struct snd_ctl_elem_value v = { .id = e->id };

	if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_READ, &v) < 0)
		return -errno;
	if (e->enumeration)
		*out = v.value.enumerated.item[0];
	else
		*out = v.value.integer.value[0];
	return 0;
}

static int write_element(int fd, struct bl_element *e, long x)
{
	struct snd_ctl_elem_value v = { .id = e->id };
	long result;
	int ret;

	if (e->enumeration)
		v.value.enumerated.item[0] = (unsigned int)x;
	else
		v.value.integer.value[0] = x;
	if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &v) < 0)
		return -errno;
	ret = read_element(fd, e, &result);
	if (ret)
		return ret;
	return result == x ? 0 : -EIO;
}

static int pick_value(int fd, struct snd_ctl_elem_info *info, const char *what)
{
	unsigned int i, count = info->value.enumerated.items;

	if (count > 128 || strlen(what) >= sizeof(info->value.enumerated.name))
		return -EPROTO;
	for (i = 0; i < count; i++) {
		info->value.enumerated.item = i;
		if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, info) < 0)
			return -errno;
		if (info->value.enumerated.items != count ||
		    info->value.enumerated.item != i)
			return -EPROTO;
		if (!memcmp(info->value.enumerated.name, what, strlen(what) + 1))
			return (int)i;
	}
	return -ENOENT;
}

/* Lock and snapshot the entire route before changing the first control.
 * Locks are owned by the open control file and released even on SIGKILL. */
static int add_element(struct bl_sound *s, const struct bl_route *r)
{
	struct snd_ctl_elem_info info;
	struct bl_element *e;
	unsigned int i;
	int ret;

	if (s->count == BL_AUDIO_ELEMENTS)
		return -E2BIG;
	ret = describe(s, r->name, &info);
	if (ret)
		return ret;
	if (info.count != 1 || !(info.access & SNDRV_CTL_ELEM_ACCESS_WRITE))
		return -EPROTO;
	for (i = 0; i < s->count; i++)
		if (s->changes[i].id.numid == info.id.numid)
			return -EEXIST;
	e = &s->changes[s->count];
	*e = (struct bl_element){ .id = info.id, .enumeration = r->choice != NULL };
	if (e->enumeration) {
		if (info.type != SNDRV_CTL_ELEM_TYPE_ENUMERATED)
			return -EPROTO;
		ret = pick_value(s->control, &info, r->choice);
		if (ret < 0)
			return ret;
		e->desired = ret;
	} else {
		if (info.type != SNDRV_CTL_ELEM_TYPE_BOOLEAN || (unsigned int)r->value > 1)
			return -EPROTO;
		e->desired = r->value;
	}
	if (ioctl(s->control, SNDRV_CTL_IOCTL_ELEM_LOCK, &e->id) < 0)
		return -errno;
	ret = read_element(s->control, e, &e->before);
	if (ret)
		return ret;
	if (r->must_match && e->desired != e->before)
		return -EBUSY;
	if (!strcmp(r->name, "AW88394 Session") && e->before)
		return -EBUSY;
	++s->count;
	return 0;
}

int bl_route_add(struct bl_sound *s, const struct bl_route *path, size_t n)
{
	size_t i;

	for (i = 0; i < n; ++i) {
		int ret = add_element(s, &path[i]);

		if (ret) {
			fprintf(stderr, "audio: route unavailable at %s (%d)\n", path[i].name, ret);
			return ret;
		}
	}
	return 0;
}

int bl_route_set(struct bl_sound *s)
{
	unsigned int i;
	int ret;

	for (i = 0; i < s->count; ++i) {
		struct bl_element *e = &s->changes[i];

		if (bl_audio_cancelled)
			return -EINTR;
		if (e->before == e->desired)
			continue;
		e->written = true;
		ret = write_element(s->control, e, e->desired);
		if (ret) {
			fprintf(stderr, "audio: route rejected at %s (%d)\n",
				(const char *)e->id.name, ret);
			return ret;
		}
	}
	return 0;
}

/* The session is the last locked element. Never issue the second
 * command for an inherited session or a different control. */
int bl_speaker_connect(struct bl_sound *s)
{
	struct snd_ctl_elem_info info;
	struct bl_element *e;
	int ret;
	long state;

	if (!s->count || bl_audio_cancelled)
		return -ECANCELED;
	e = &s->changes[s->count - 1];
	if (!e->enumeration || !e->written || e->before || e->desired != 1)
		return -EPROTO;
	ret = describe(s, "AW88394 Session", &info);
	if (ret)
		return ret;
	if (e->id.numid != info.id.numid || info.type != SNDRV_CTL_ELEM_TYPE_ENUMERATED ||
	    !(info.access & SNDRV_CTL_ELEM_ACCESS_OWNER) ||
	    pick_value(s->control, &info, "Connect") != 2)
		return -ESTALE;
	ret = read_element(s->control, e, &state);
	if (ret || state != e->desired)
		return ret ?: -EHOSTDOWN;
	ret = write_element(s->control, e, 2);
	if (!ret)
		e->desired = 2;
	return ret;
}

int bl_route_restore(struct bl_sound *s)
{
	int first = 0;

	while (s->count) {
		struct bl_element *e = &s->changes[--s->count];
		long now;
		int ret;

		if (!e->written)
			continue;
		ret = read_element(s->control, e, &now);
		if (!ret && now != e->before) {
			/* A failed write can have taken effect before an error.
			 * Never replace a third value set by another owner. */
			ret = now == e->desired ? write_element(s->control, e, e->before) : -ESTALE;
		}
		if (ret && !first)
			first = ret;
	}
	return first;
}
