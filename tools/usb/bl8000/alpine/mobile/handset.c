// SPDX-License-Identifier: GPL-2.0-only
/* BL8000 ordinary RCV: join a named active call, the guarded CCCI channel
 * and two hostless ASoC directions. No call audio enters this process. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include "handset.h"
#include "../char-node.h"
#include "bl_voice.h"
#include "../audio/audio.h"
#include "../../../../../include/uapi/linux/bl8000-speech.h"

#define RCV_FILE "/lib/firmware/bl8000/" BL_VOICE_PROFILE_FILE
#define HOSTLESS "Hostless_Speech"
#define CALL_REFRESH_MS 1500
#define MAX_CALL_AGE_MS 4000

struct handset {
	struct bl_voice engine;
	struct bl_sound sound;
	struct bl_voice_profile profile;
	struct call_identity identity;
	unsigned long generation;
	unsigned int slot, index;
	unsigned int changes[SLOTS], rings[SLOTS], cards[SLOTS];
	int64_t verified, check_pcm;
	int fd, capture, playback;
	int error, teardown;
	bool connected;
};

static int snapshot(void *opaque, bool initialize, struct bl_voice_hw *out)
{
	struct handset *a = opaque;
	struct bl_voice_status status = {};
	unsigned long cmd = initialize ? BL_VOICE_INITIALIZE : BL_VOICE_STATUS;

	if (ioctl(a->fd, cmd, &status) < 0)
		return -errno;
	if (a->generation != status.epoch || status.flags)
		return -ESTALE;
	*out = (struct bl_voice_hw){
		.epoch = status.epoch, .md_version = status.md_version,
		.ap_ready = status.ap_ready, .md_ready = status.md_ready,
		.raw_size = status.raw_size, .usip_size = status.usip_size,
		.max_payload = status.max_payload,
	};
	return 0;
}

static int parameters(void *opaque, uint32_t epoch, const void *data,
		      size_t n, uint32_t *offset)
{
	struct handset *a = opaque;
	struct bl_voice_params p = {
		.epoch = epoch, .bytes = BL_VOICE_PROFILE_BYTES,
		.data = (uintptr_t)data,
	};

	if (epoch != a->generation || n != p.bytes || !a->connected)
		return -EACCES;
	if (ioctl(a->fd, BL_VOICE_PARAMS, &p) < 0)
		return -errno;
	if (p.epoch != epoch || p.reserved || p.bytes != n || p.data != (uintptr_t)data)
		return -EPROTO;
	*offset = p.offset;
	return 0;
}

static int transmit(void *opaque, uint32_t epoch, const void *packet, size_t n)
{
	struct handset *a = opaque;
	ssize_t sent;

	if (epoch != a->generation || n > BL_VOICE_TX_MAX)
		return -ESTALE;
	sent = write(a->fd, packet, n);
	if (sent < 0)
		return -errno;
	return (size_t)sent == n ? 0 : -EIO;
}

static void first_error(int *ret, int next)
{
	if (!*ret && next)
		*ret = next;
}

static int quiet(void *opaque)
{
	struct handset *a = opaque;
	int ret = 0;

	a->connected = false;
	/* Drop both streams first. Never wait for MD or a waveform drain. */
	if (a->capture >= 0)
		first_error(&ret, bl_pcm_close(a->capture));
	a->capture = -1;
	if (a->playback >= 0)
		first_error(&ret, bl_pcm_close(a->playback));
	a->playback = -1;
	if (a->sound.control >= 0) {
		first_error(&ret, bl_route_restore(&a->sound));
		if (close(a->sound.control))
			first_error(&ret, -errno);
		a->sound.control = -1;
	}
	if (a->sound.directory >= 0) {
		close(a->sound.directory);
		a->sound.directory = -1;
	}
	first_error(&a->teardown, ret);
	return a->teardown;
}

static const struct bl_voice_ops handset_ops = {
	.status = snapshot,
	.params = parameters,
	.send = transmit,
	.quiet = quiet,
};

static int link_state(struct handset *a)
{
	struct snd_pcm_status pcm;
	long active;
	int ret = bl_mixer_read(&a->sound, "BL8000 PCM2 Active", &active, 1);

	if (ret || active != 1)
		return ret ?: -ENOLINK;
	if (ioctl(a->capture, SNDRV_PCM_IOCTL_STATUS, &pcm) < 0)
		return -errno;
	if (pcm.state != SNDRV_PCM_STATE_RUNNING)
		return -EPIPE;
	if (ioctl(a->playback, SNDRV_PCM_IOCTL_STATUS, &pcm) < 0)
		return -errno;
	return pcm.state == SNDRV_PCM_STATE_RUNNING ? 0 : -EPIPE;
}

/* MD1_TO_ADDA_DL and input on the primary AMIC. The second MISO
 * transports the same mic. Leave the smart amplifier and I2S0 idle. */
static int bring_up(struct handset *a)
{
	static const struct bl_route path[] = {
		REQUIRE_CHOICE("LOL Mux", "Open"),
		REQUIRE_CHOICE("ADC_R_Mux", "Idle"),
		REQUIRE_CHOICE("ADC_3_Mux", "Idle"),
		REQUIRE_CHOICE("DAC In Mux", "Normal Path"),
		REQUIRE_CHOICE("ADDA_UL_Mux", "MTKAIF"),
		REQUIRE_CHOICE("UL_SRC_MUX", "AMIC"),
		REQUIRE_SWITCH("I2S3_CH1 PCM_2_CAP_CH1", 0),
		REQUIRE_SWITCH("I2S3_CH2 PCM_2_CAP_CH1", 0),
		REQUIRE_SWITCH("I2S3_CH2 PCM_2_CAP_CH2", 0),
		REQUIRE_SWITCH("ADDA_DL_CH2 PCM_2_CAP_CH2", 0),
		REQUIRE_SWITCH("PCM_2_PB_CH1 ADDA_UL_CH2", 0),
		REQUIRE_SWITCH("PCM_2_PB_CH2 ADDA_UL_CH1", 0),
		CHOICE("Audio_PGA1_Setting", "0Db"),
		CHOICE("Handset_PGA_GAIN", "-10Db"),
		CHOICE("MISO0_MUX", "UL1_CH1"),
		CHOICE("MISO1_MUX", "UL1_CH1"),
		CHOICE("ADC_L_Mux", "Left Preamplifier"),
		CHOICE("PGA_L_Mux", "AIN0"),
		SWITCH("PCM_2_PB_CH1 ADDA_UL_CH1", 1),
		SWITCH("PCM_2_PB_CH2 ADDA_UL_CH2", 1),
		SWITCH("ADDA_DL_CH1 PCM_2_CAP_CH1", 1),
		SWITCH("ADDA_DL_CH2 PCM_2_CAP_CH1", 1),
		CHOICE("RCV Mux", "Voice Playback"),
	};
	struct bl_sound *s = &a->sound;
	long phase[3];
	int ret;

	if (a->connected || a->teardown || s->directory >= 0)
		return -EBUSY;
	s->directory = bl_audio_directory();
	if (s->directory < 0)
		return s->directory;
	ret = bl_card_get(s);
	if (!ret)
		ret = bl_pcm_idle(s, HOSTLESS, SNDRV_PCM_STREAM_CAPTURE);
	if (!ret)
		ret = bl_pcm_idle(s, HOSTLESS, SNDRV_PCM_STREAM_PLAYBACK);
	if (!ret)
		ret = bl_mixer_read(s, "BL8000 MTKAIF Phase", phase, 3);
	if (!ret && (phase[0] < 0 || phase[1] < 0))
		ret = -ENODATA;
	if (!ret)
		ret = bl_route_add(s, path, BL_AUDIO_COUNT(path));
	if (!ret)
		ret = bl_route_set(s);
	if (!ret) {
		a->capture = bl_pcm_open(s, HOSTLESS, SNDRV_PCM_STREAM_CAPTURE);
		if (a->capture < 0)
			ret = a->capture;
	}
	if (!ret) {
		a->playback = bl_pcm_open(s, HOSTLESS, SNDRV_PCM_STREAM_PLAYBACK);
		if (a->playback < 0)
			ret = a->playback;
	}
	if (!ret)
		ret = bl_hostless_setup(a->capture);
	if (!ret)
		ret = bl_hostless_setup(a->playback);
	if (!ret && ioctl(a->playback, SNDRV_PCM_IOCTL_START, 0UL) < 0)
		ret = -errno;
	if (!ret && ioctl(a->capture, SNDRV_PCM_IOCTL_START, 0UL) < 0)
		ret = -errno;
	if (!ret)
		ret = link_state(a);
	if (ret) {
		quiet(a);
		return ret;
	}
	a->connected = true;
	return 0;
}

static int attach(struct session *s)
{
	struct handset *a;
	struct stat before, st;
	int fd, ret;

	if (s->speech)
		return s->speech->error ?: s->speech->teardown;
	if (!s->generation || s->generation > UINT32_MAX || s->failed)
		return -ENOLINK;
	a = calloc(1, sizeof(*a));
	if (!a)
		return -ENOMEM;
	a->sound.control = a->sound.directory = -1;
	a->capture = a->playback = a->fd = -1;
	a->generation = s->generation;
	fd = open(RCV_FILE, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
	if (fd < 0) {
		ret = -errno;
		goto fail;
	}
	ret = bl_voice_load(&a->profile, fd);
	close(fd);
	if (ret)
		goto fail;
	/* Audio is optional. Do not wait on an absent registration or
	 * hold the CMUX event loop for a long device-creation timeout.
	 */
	ret = bl_wait_char_node("/dev/ccci_aud", "/sys/class/misc/ccci_aud",
			     250, &before);
	if (ret)
		goto fail;
	if (major(before.st_rdev) != 10 || before.st_uid || (before.st_mode & 0077)) {
		ret = -EACCES;
		goto fail;
	}
	a->fd = open("/dev/ccci_aud", O_RDWR | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
	if (a->fd < 0) {
		ret = -errno;
		goto fail;
	}
	if (fstat(a->fd, &st) || !S_ISCHR(st.st_mode) || major(st.st_rdev) != 10 ||
	    st.st_uid || (st.st_mode & 0077)) {
		ret = -EACCES;
		goto fail;
	}
	if (st.st_rdev != before.st_rdev || st.st_dev != before.st_dev ||
	    st.st_ino != before.st_ino) {
		ret = -ESTALE;
		goto fail;
	}
	ret = bl_voice_open(&a->engine, &handset_ops, a);
	if (!ret) {
		s->speech = a;
		return 0;
	}
fail:
	if (a->fd >= 0)
		close(a->fd);
	wipe(a, sizeof(*a));
	free(a);
	return ret;
}

static void disarm(struct handset *a, int error)
{
	first_error(&a->error, error);
	quiet(a);
	if (a->fd >= 0)
		close(a->fd);
	a->fd = -1;
}

/* These guards are latched only around an explicit active voice call.
 * A new SIM, ring, release notification or changed call set revokes
 * permission. No late ACK is allowed to activate a different call. */
static bool current_call(struct session *s, struct handset *a, int64_t now)
{
	unsigned int i;

	if (!valid_slot(a->slot) || !a->index || now < a->verified ||
	    now - a->verified > MAX_CALL_AGE_MS || s->failed || s->exiting ||
	    (a->identity.ims && !ims_speech_ready(s, a->slot)) ||
	    s->generation != a->generation ||
	    s->slots[a->slot - 1].sim != BL_SIM_READY)
		return false;
	for (i = 0; i < SLOTS; i++)
		if (a->cards[i] != s->slots[i].generation ||
		    a->changes[i] != s->slots[i].changes ||
		    a->rings[i] != s->slots[i].incoming)
			return false;
	return true;
}

int speech_fd(const struct session *s)
{
	return s->speech ? s->speech->fd : -1;
}

bool speech_busy(const struct session *s)
{
	struct handset *a = s->speech;

	return a && (a->connected || (a->fd >= 0 &&
			(a->engine.requested || a->engine.pending_id || a->engine.queued_id)));
}

int speech_wait(const struct session *s, int maximum)
{
	const struct handset *a = s->speech;
	int limit;

	if (!a || a->fd < 0 || maximum <= 0)
		return maximum;
	limit = a->engine.pending_id || a->engine.queued_id || a->engine.control_id ?
		10 : a->connected ? 50 : 200;
	return maximum < limit ? maximum : limit;
}

int speech_quiet(struct session *s)
{
	struct handset *a = s->speech;
	int64_t now;
	int ret;

	if (!a)
		return 0;
	a->verified = 0;
	a->index = 0;
	now = session_now();
	if (a->fd < 0 || now < 0) {
		quiet(a);
		return a->error ?: -ENOLINK;
	}
	ret = bl_voice_stop(&a->engine, (uint64_t)now);
	if (a->connected)
		quiet(a);
	if (ret)
		disarm(a, ret);
	return ret ?: a->teardown;
}

/* No nested AT command here, even while AT+CLCCS or a data request
 * is waiting. Process loss of the call before consuming delayed ACKs. */
void speech_pump(struct session *s)
{
	struct handset *a = s->speech;
	uint8_t frame[BL_VOICE_RX_MAX];
	int64_t now;
	int ret;
	unsigned int i;

	if (!a || a->fd < 0)
		return;
	now = session_now();
	if (now < 0 || s->failed || a->generation != s->generation) {
		disarm(a, -ENOLINK);
		return;
	}
	if (a->connected && now >= a->check_pcm) {
		ret = link_state(a);
		if (ret) {
			first_error(&a->error, ret);
			speech_quiet(s);
		}
		a->check_pcm = now + 250;
	}
	if (a->fd < 0)
		return;
	now = session_now();
	ret = now < 0 ? -EIO : bl_voice_step(&a->engine, (uint64_t)now,
					     current_call(s, a, now));
	for (i = 0; !ret && i < 16; ++i) {
		ssize_t n = read(a->fd, frame, sizeof(frame));

		if (n < 0 && (errno == EAGAIN || errno == EINTR))
			break;
		if (n <= 0) {
			ret = n ? -errno : -EPIPE;
			break;
		}
		now = session_now();
		ret = now < 0 ? -EIO :
			bl_voice_receive(&a->engine, frame, (size_t)n, (uint64_t)now);
	}
	wipe(frame, sizeof(frame));
	if (ret)
		disarm(a, ret);
}

/* Top-level owner only. Query the same call periodically in addition
 * to listening for URCs. Revoke if its identity cannot be reconfirmed. */
void speech_verify(struct session *s)
{
	struct handset *a = s->speech;
	int64_t now = session_now();
	int ret;

	if (!a || !a->connected || a->fd < 0 || s->servicing ||
	    now < a->verified + CALL_REFRESH_MS)
		return;
	s->servicing = true;
	ret = active_voice_call(s, a->slot, a->index, &a->identity, false);
	s->servicing = false;
	now = session_now();
	if (!ret && a->connected && current_call(s, a, now)) {
		a->verified = now;
		return;
	}
	speech_quiet(s);
}

static int start(struct session *s, unsigned int slot, unsigned int index, enum operation op)
{
	struct handset *a;
	struct bl_voice_summary summary;
	int64_t now;
	unsigned int i;
	int ret;

	if (!valid_slot(slot) || !index || index > 255)
		return -EINVAL;
	if (speech_busy(s))
		return -EBUSY;
	ret = attach(s);
	if (ret)
		return ret;
	a = s->speech;
	speech_pump(s);
	bl_voice_summary(&a->engine, &summary);
	if (a->error || summary.error || !summary.ready)
		return a->error ?: summary.error ?: -EAGAIN;
	ret = require_sim(s, slot);
	if (ret)
		return ret;
	a->slot = slot;
	a->index = index;
	for (i = 0; i < SLOTS; ++i) {
		a->cards[i] = s->slots[i].generation;
		a->changes[i] = s->slots[i].changes;
		a->rings[i] = s->slots[i].incoming;
	}
	a->verified = session_now();
	a->identity = (struct call_identity){
		.group = op == OP_VOICE_GROUP, .ims = op == OP_VOICE_IMS,
	};
	ret = active_voice_call(s, slot, index, &a->identity, true);
	if (ret)
		return ret;
	now = session_now();
	if (!client_connected(s) || !current_call(s, a, now) || a->fd < 0)
		return -ESTALE;
	a->verified = now;
	ret = bring_up(a);
	if (ret)
		return ret;
	/* Account for indications delivered during sleepable codec setup. */
	ret = session_pump(s, 0);
	now = session_now();
	if (!ret && (!a->connected || !client_connected(s) ||
		     !current_call(s, a, now) || a->fd < 0))
		ret = -ESTALE;
	if (!ret)
		ret = bl_voice_start(&a->engine, &a->profile, 0, (uint64_t)now);
	if (ret)
		quiet(a);
	return ret;
}

int speech_cached(struct session *s, struct response *out)
{
	static const char * const phases[] = {
		"idle", "starting", "talking", "stopping", "stopped", "failed",
	};
	struct handset *a = s->speech;
	struct bl_voice_summary state;
	const char *phase;

	if (!a)
		return print_reply(out, "voice=closed local_pcm=0\n");
	bl_voice_summary(&a->engine, &state);
	phase = a->fd < 0 ? "unavailable" :
		(unsigned int)state.phase < BL_AUDIO_COUNT(phases) ? phases[state.phase] : "unknown";
	return print_reply(out,
		"voice=%s md_session=%u ready=%u slot=%u local_pcm=%u "
		"on_ack=%u off_ack=%u pending=%u delayed=%u "
		"mic_mute_ack=%u ear_mute_ack=%u uncertain=%u ignored=%u "
		"voice_error=%d cleanup_error=%d\n",
		phase, state.epoch, state.ready && a->fd >= 0, a->slot, a->connected,
		state.on_confirmed, state.off_confirmed, state.pending, state.delayed,
		!!(state.mute_mask & BL_VOICE_MUTE_UL), !!(state.mute_mask & BL_VOICE_MUTE_DL),
		state.uncertain, state.ignored,
		a->error ?: state.error, a->teardown ?: state.cleanup);
}

int speech_dispatch(struct session *s, const struct request *r, struct response *out)
{
	struct handset *a = s->speech;
	int64_t now = session_now();
	int ret, result;

	if (r->size || r->flags || r->address[0])
		return -EINVAL;
	switch (r->op) {
	case OP_VOICE_STATUS:
		ret = 0;
		break;
	case OP_VOICE_PREPARE:
		ret = attach(s);
		break;
	case OP_VOICE_START:
	case OP_VOICE_GROUP:
	case OP_VOICE_IMS:
		ret = start(s, r->slot, r->arg, r->op);
		break;
	case OP_VOICE_MUTE:
		if (!a || a->fd < 0 || !a->connected || !client_connected(s) ||
		    !current_call(s, a, now))
			return -ENOLINK;
		if (r->arg > 3)
			return -EINVAL;
		ret = bl_voice_mute(&a->engine, r->arg, (uint64_t)now);
		break;
	case OP_VOICE_QUIET:
		ret = speech_quiet(s);
		break;
	default:
		return -EINVAL;
	}
	speech_pump(s);
	result = speech_cached(s, out);
	if (!ret && r->op != OP_VOICE_STATUS && s->speech)
		ret = s->speech->error ?: s->speech->teardown;
	return ret ?: result;
}

int speech_finish(struct session *s)
{
	struct handset *a = s->speech;
	int64_t deadline;
	int ret;

	if (!a)
		return 0;
	/* RPC shutdown never waits for the 60 s late-reply budget. Hardware
	 * is already disconnected by the time this small final wait starts. */
	ret = speech_quiet(s);
	deadline = session_now() + 550;
	while (a->fd >= 0 && !s->failed && speech_busy(s)) {
		int64_t now = session_now();
		struct pollfd p = { .fd = a->fd, .events = POLLIN };

		if (now < 0 || now >= deadline || poll(&p, 1, 10) < 0)
			break;
		speech_pump(s);
	}
	first_error(&ret, bl_voice_close(&a->engine));
	first_error(&ret, quiet(a));
	if (a->fd >= 0 && close(a->fd))
		first_error(&ret, -errno);
	s->speech = NULL;
	wipe(a, sizeof(*a));
	free(a);
	return ret;
}
