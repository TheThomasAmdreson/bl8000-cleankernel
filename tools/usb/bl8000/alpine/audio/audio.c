// SPDX-License-Identifier: GPL-2.0-only
/* BL8000 local audio controls. Only explicit subcommands open a PCM. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <unistd.h>
#include "../phone.h"
#include "audio.h"

volatile sig_atomic_t bl_audio_cancelled;

static void stop(int sig)
{
	(void)sig;
	bl_audio_cancelled = 1;
}

static int protect(void)
{
	struct rlimit limit = { 0, 0 };
	struct sigaction action = { .sa_handler = stop };
	const int signals[] = { SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGPIPE };
	size_t i;

	if (setrlimit(RLIMIT_CORE, &limit) || prctl(PR_SET_DUMPABLE, 0))
		return -errno;
	sigemptyset(&action.sa_mask);
	for (i = 0; i < BL_AUDIO_COUNT(signals); i++)
		if (sigaction(signals[i], &action, NULL))
			return -errno;
	return 0;
}

static int show_audio(struct bl_sound *s)
{
	long phase[3], state = -1;
	int cap, playback, ret, amplifier;

	ret = bl_mixer_read(s, "BL8000 MTKAIF Phase", phase, 3);
	if (ret)
		return ret;
	cap = bl_pcm_device(s, "Capture_1", SNDRV_PCM_STREAM_CAPTURE);
	playback = bl_pcm_device(s, "Playback_1", SNDRV_PCM_STREAM_PLAYBACK);
	amplifier = bl_mixer_read(s, "AW88394 State", &state, 1);
	printf("card=%d phase=%ld,%ld,%ld capture=%d playback=%d amp=%ld amp_status=%d\n",
	       s->card, phase[0], phase[1], phase[2], cap, playback, state, amplifier);
	if (playback < 0)
		return playback;
	if (cap < 0)
		return cap;
	return phase[0] >= 0 && phase[1] >= 0 ? 0 : -ENODATA;
}

/* audio_device.xml:67..81,194..208,767..774. One analog input, two
 * transport channels. Do not invent a second capsule or enable DMIC. */
static int microphone(struct bl_sound *s, const char *gain)
{
	const struct bl_route routes[] = {
		REQUIRE_CHOICE("RCV Mux", "Open"),
		REQUIRE_CHOICE("LOL Mux", "Open"),
		REQUIRE_CHOICE("ADC_R_Mux", "Idle"),
		REQUIRE_CHOICE("ADC_3_Mux", "Idle"),
		REQUIRE_CHOICE("ADDA_UL_Mux", "MTKAIF"),
		REQUIRE_CHOICE("UL_SRC_MUX", "AMIC"),
		CHOICE("Audio_PGA1_Setting", gain),
		CHOICE("MISO0_MUX", "UL1_CH1"),
		CHOICE("MISO1_MUX", "UL1_CH1"),
		CHOICE("ADC_L_Mux", "Left Preamplifier"),
		CHOICE("PGA_L_Mux", "AIN0"),
		REQUIRE_SWITCH("UL1_CH1 ADDA_UL_CH2", 0),
		REQUIRE_SWITCH("UL1_CH2 ADDA_UL_CH1", 0),
		SWITCH("UL1_CH1 ADDA_UL_CH1", 1),
		SWITCH("UL1_CH2 ADDA_UL_CH2", 1),
	};
	long phase[3];
	int ret = bl_mixer_read(s, "BL8000 MTKAIF Phase", phase, 3);

	if (ret)
		return ret;
	if (phase[0] < 0 || phase[1] < 0)
		return -ENODATA;
	return bl_route_add(s, routes, BL_AUDIO_COUNT(routes));
}

static void cleanup(int *first, int error, const char *what)
{
	if (!error)
		return;
	fprintf(stderr, "audio: %s cleanup failed (%d)\n", what, error);
	if (!*first)
		*first = error;
}

static int record(struct bl_sound *s, unsigned int seconds, const char *gain)
{
	size_t frames = (size_t)seconds * BL_AUDIO_RATE;
	size_t bytes = frames * BL_AUDIO_FRAME;
	int fd = -1, ret;
	void *buf;

	ret = bl_clip_absent(s->directory);
	if (!ret)
		ret = bl_pcm_idle(s, "Capture_1", SNDRV_PCM_STREAM_CAPTURE);
	if (ret)
		return ret;
	buf = calloc(1, bytes);
	if (!buf)
		return -ENOMEM;
	ret = microphone(s, gain);
	if (!ret)
		ret = bl_route_set(s);
	if (!ret) {
		fd = bl_pcm_open(s, "Capture_1", SNDRV_PCM_STREAM_CAPTURE);
		ret = fd < 0 ? fd : 0;
	}
	if (!ret)
		ret = bl_pcm_setup(fd, BL_AUDIO_RATE, BL_AUDIO_CHANNELS, 480, 4);
	if (!ret)
		ret = bl_pcm_transfer(fd, true, buf, frames);
	cleanup(&ret, bl_pcm_close(fd), "capture");
	cleanup(&ret, bl_route_restore(s), "mixer");
	if (!ret)
		ret = bl_clip_create(s, buf, bytes);
	explicit_bzero(buf, bytes);
	free(buf);
	if (!ret)
		printf("capture_seconds=%u rate=%u channels=%u file=" RUN "audio/" BL_AUDIO_WAV "\n",
		       seconds, BL_AUDIO_RATE, BL_AUDIO_CHANNELS);
	return ret;
}

/* The RCV transducer uses DACL and AIF1. Do not enable LOL, CH34
 * or an external smart amplifier in parallel. See +1ac3ae8. */
static int receiver_route(struct bl_sound *s, bool louder)
{
	const struct bl_route routes[] = {
		REQUIRE_CHOICE("LOL Mux", "Open"),
		REQUIRE_CHOICE("DAC In Mux", "Normal Path"),
		CHOICE("Handset_PGA_GAIN", louder ? "-10Db" : "-40Db"),
		REQUIRE_SWITCH("I2S3_CH1 DL1_CH1", 0),
		REQUIRE_SWITCH("I2S3_CH2 DL1_CH2", 0),
		REQUIRE_SWITCH("ADDA_DL_CH2 DL1_CH1", 0),
		SWITCH("ADDA_DL_CH1 DL1_CH1", 1),
		SWITCH("ADDA_DL_CH2 DL1_CH2", 1),
		CHOICE("RCV Mux", "Voice Playback"),
	};

	return bl_route_add(s, routes, BL_AUDIO_COUNT(routes));
}

static int speaker_route(struct bl_sound *s)
{
	/* audio_device.xml:515..521. No combined analog or voice mode. */
	static const struct bl_route routes[] = {
		REQUIRE_CHOICE("RCV Mux", "Open"),
		REQUIRE_CHOICE("LOL Mux", "Open"),
		REQUIRE_SWITCH("ADDA_DL_CH1 DL1_CH1", 0),
		REQUIRE_SWITCH("ADDA_DL_CH2 DL1_CH1", 0),
		REQUIRE_SWITCH("ADDA_DL_CH2 DL1_CH2", 0),
		REQUIRE_CHOICE("I2S3_Out_Mux", "Normal"),
		REQUIRE_CHOICE("I2S3_TINYCONN_CH1_MUX", "NONE"),
		REQUIRE_CHOICE("I2S3_TINYCONN_CH2_MUX", "NONE"),
		SWITCH("I2S3_CH1 DL1_CH1", 1),
		SWITCH("I2S3_CH2 DL1_CH2", 1),
		CHOICE("AW88394 Session", "Prepare"),
	};

	return bl_route_add(s, routes, BL_AUDIO_COUNT(routes));
}

static int speaker_check(struct bl_sound *s, int expected)
{
	long state = -1;
	int ret = bl_mixer_read(s, "AW88394 State", &state, 1);

	if (!ret && state == expected)
		return 0;
	fprintf(stderr, "audio: amp=%ld read=%d\n", state, ret);
	return ret ?: -EIO;
}

static int play(struct bl_sound *s, bool louder, bool speaker)
{
	void *buf = NULL;
	size_t bytes = 0;
	int fd = -1, ret;

	ret = bl_clip_read(s->directory, &buf, &bytes);
	if (ret)
		return ret;
	ret = bl_pcm_idle(s, "Playback_1", SNDRV_PCM_STREAM_PLAYBACK);
	if (!ret)
		ret = speaker ? speaker_route(s) : receiver_route(s, louder);
	if (!ret && speaker) {
		int16_t *pcm = buf;
		size_t i;

		/* Reduce only the transient playback copy by 16. No change
		 * to the private WAV, manufacturer DSP or calibration. */
		for (i = 0; i < bytes / sizeof(*pcm); ++i)
			pcm[i] /= 16;
	}
	if (!ret)
		ret = bl_route_set(s);
	if (!ret && speaker)
		ret = speaker_check(s, 1);
	if (!ret) {
		fd = bl_pcm_open(s, "Playback_1", SNDRV_PCM_STREAM_PLAYBACK);
		ret = fd < 0 ? fd : 0;
	}
	if (!ret)
		ret = bl_pcm_setup(fd, BL_AUDIO_RATE, BL_AUDIO_CHANNELS, 480, 4);
	if (!ret && speaker)
		ret = bl_speaker_connect(s);
	if (!ret && speaker)
		ret = speaker_check(s, 2);
	if (!ret)
		ret = bl_pcm_transfer(fd, false, buf, bytes / BL_AUDIO_FRAME);
	if (!ret)
		ret = bl_pcm_drain(fd);
	if (!ret && speaker)
		ret = speaker_check(s, 2);
	cleanup(&ret, bl_pcm_close(fd), "playback");
	cleanup(&ret, bl_route_restore(s), "mixer");
	if (!ret && speaker)
		ret = speaker_check(s, 0);
	explicit_bzero(buf, bytes);
	free(buf);
	if (!ret && speaker)
		printf("output=aw88394 frames=%zu pcm_divisor=16\n", bytes / BL_AUDIO_FRAME);
	else if (!ret)
		printf("output=receiver frames=%zu gain_db=%d\n",
		       bytes / BL_AUDIO_FRAME, louder ? -10 : -40);
	return ret;
}

static int duration(const char *arg, unsigned int *seconds)
{
	unsigned int v = 0;

	if (!arg || !*arg || *arg == '0')
		return -EINVAL;
	for (; *arg; ++arg) {
		if (*arg < '0' || *arg > '9')
			return -EINVAL;
		v = v * 10 + (unsigned int)(*arg - '0');
		if (v > BL_AUDIO_LIMIT)
			return -ERANGE;
	}
	*seconds = v;
	return 0;
}

int audio_command(int argc, char **argv)
{
	struct bl_sound s = { .directory = -1, .control = -1, .card = -1 };
	const char *cmd = argc > 2 ? argv[2] : "status";
	bool status = !strcmp(cmd, "status") && argc <= 3;
	bool discard = !strcmp(cmd, "discard") && argc == 3;
	bool capture = !strcmp(cmd, "record") && (argc == 4 || argc == 5);
	bool receiver = !strcmp(cmd, "receiver") && (argc == 3 ||
			(argc == 4 && !strcmp(argv[3], "louder")));
	bool speaker = !strcmp(cmd, "speaker") && argc == 3;
	const char *gain = "0Db";
	unsigned int seconds = 0;
	int ret;

	if (getuid() || geteuid())
		return 2;
	if (capture) {
		if (duration(argv[3], &seconds))
			goto usage;
		if (argc == 5) {
			if (!strcmp(argv[4], "6"))
				gain = "6Db";
			else if (!strcmp(argv[4], "12"))
				gain = "12Db";
			else if (!strcmp(argv[4], "18"))
				gain = "18Db";
			else if (strcmp(argv[4], "0"))
				goto usage;
		}
	} else if (!status && !discard && !receiver && !speaker) {
		goto usage;
	}

	ret = protect();
	if (!ret && !status) {
		s.directory = bl_audio_directory();
		if (s.directory < 0)
			ret = s.directory;
	}
	if (!ret && !discard)
		ret = bl_card_get(&s);
	if (!ret) {
		if (status)
			ret = show_audio(&s);
		else if (capture)
			ret = record(&s, seconds, gain);
		else if (receiver || speaker)
			ret = play(&s, argc == 4, speaker);
		else
			ret = bl_clip_discard(s.directory);
	}
	if (s.control >= 0)
		close(s.control);
	if (s.directory >= 0)
		close(s.directory);
	if (ret == -EEXIST && capture)
		fputs("audio: previous clip retained. Use phone audio discard to remove it.\n", stderr);
	if (ret)
		fprintf(stderr, "audio: %s (%d)\n", strerror(-ret), ret);
	return ret ? 1 : 0;
usage:
	fputs("phone audio [status|record SECONDS [0|6|12|18]|receiver [louder]|speaker|discard]\n", stderr);
	return 2;
}
