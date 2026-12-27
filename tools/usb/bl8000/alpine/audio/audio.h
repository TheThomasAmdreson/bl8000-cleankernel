/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_ALPINE_AUDIO_H
#define BL8000_ALPINE_AUDIO_H

#include <signal.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/ioctl.h>
#include <time.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sound/asound.h>

#define BL_AUDIO_RATE 48000U
#define BL_AUDIO_CHANNELS 2U
#define BL_AUDIO_FRAME (BL_AUDIO_CHANNELS * 2U)
#define BL_AUDIO_LIMIT 30U
#define BL_AUDIO_WAV "mic.wav"
#define BL_AUDIO_ELEMENTS 64
#define BL_AUDIO_COUNT(a) (sizeof(a) / sizeof((a)[0]))

struct bl_element {
	struct snd_ctl_elem_id id;
	bool enumeration;
	long before, desired;
	bool written;
};

struct bl_sound {
	int directory, control, card;
	unsigned int count;
	struct bl_element changes[BL_AUDIO_ELEMENTS];
};

struct bl_route {
	const char *name;
	const char *choice; /* NULL for a switch */
	int value;
	bool must_match;   /* do not mutate this element */
};

#define CHOICE(k, v) { .name = (k), .choice = (v) }
#define SWITCH(k, v) { .name = (k), .value = (v) }
#define REQUIRE_CHOICE(k, v) { .name = (k), .choice = (v), .must_match = true }
#define REQUIRE_SWITCH(k, v) { .name = (k), .value = (v), .must_match = true }

extern volatile sig_atomic_t bl_audio_cancelled;
int bl_audio_directory(void);
int bl_card_get(struct bl_sound *s);
int bl_mixer_read(struct bl_sound *s, const char *name, long *out, size_t count);
int bl_route_add(struct bl_sound *s, const struct bl_route *path, size_t n);
int bl_route_set(struct bl_sound *s);
int bl_speaker_connect(struct bl_sound *s);
int bl_route_restore(struct bl_sound *s);
int bl_node(const char *path);
int bl_pcm_device(struct bl_sound *s, const char *name, int dir);
int bl_pcm_idle(struct bl_sound *s, const char *name, int dir);
int bl_pcm_open(struct bl_sound *s, const char *name, int dir);
int bl_pcm_setup(int fd, unsigned int rate, unsigned int channels,
		 unsigned int period, unsigned int periods);
int bl_hostless_setup(int fd);
int bl_pcm_transfer(int fd, bool capture, void *samples, size_t frames);
int bl_pcm_drain(int fd);
int bl_pcm_close(int fd);
int bl_clip_absent(int dir);
int bl_clip_create(struct bl_sound *s, const void *samples, size_t size);
int bl_clip_read(int dir, void **buf, size_t *size);
int bl_clip_discard(int dir);
int audio_command(int argc, char **argv);
#endif
