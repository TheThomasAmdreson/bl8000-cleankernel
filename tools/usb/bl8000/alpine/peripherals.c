// SPDX-License-Identifier: GPL-2.0-only
/* Explicit ACM commands. No arbitrary sysfs paths or sensor opcodes. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "phone.h"

#ifndef BL_TEST_ROOT
#define BL_TEST_ROOT ""
#endif
#define TOUCH BL_TEST_ROOT "/sys/kernel/bl8000_touch/"
#define HUB BL_TEST_ROOT "/sys/kernel/bl8000_sensors/"
#define BAT BL_TEST_ROOT "/sys/class/power_supply/mt6359p-battery/device/sample"
#define CHG BL_TEST_ROOT "/sys/class/power_supply/primary_chg/device/power_state"
#define METER BL_TEST_ROOT "/sys/class/power_supply/primary_chg/device/usb_meter"
#define DIVIDER BL_TEST_ROOT "/sys/kernel/bl8000_divider"
#define PANEL_NAME "BL8000 Ilitek main"

static int snapshot(const char *path, char *out, size_t cap)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	ssize_t n;
	int err;

	if (fd < 0)
		return -errno;
	/* One read only. Reopening or rewinding can trigger a new conversion. */
	n = read(fd, out, cap);
	err = errno;
	close(fd);
	if (n < 0)
		return -err;
	if (!n || (size_t)n == cap || out[n - 1] != '\n')
		return -EPROTO;
	for (ssize_t i = 0; i < n; i++)
		if ((out[i] < ' ' || out[i] > '~') && out[i] != '\n')
			return -EPROTO;
	out[n] = 0;
	return 0;
}

static int show_state(const char *path)
{
	char data[4097];
	int ret = snapshot(path, data, sizeof(data));

	if (!ret)
		fputs(data, stdout);
	else
		fprintf(stderr, "%s unavailable (%d)\n", path, ret);
	return ret != 0;
}

static int issue(const char *path, const char *op)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	size_t len = strlen(op);
	ssize_t n;
	int err;

	if (fd < 0) {
		perror(path);
		return 1;
	}
	n = write(fd, op, len);
	err = errno;
	close(fd);
	if (n == (ssize_t)len)
		return 0;
	fprintf(stderr, "%s failed (%d). See state below.\n", op, n < 0 ? -err : -EIO);
	return 1;
}

static bool value(const char *data, const char *name, long *out)
{
	const char *p = data;
	size_t n = strlen(name);
	char *end;
	long v;

	while (p && strncmp(p, name, n)) {
		p = strchr(p, ' ');
		if (p)
			++p;
	}
	if (!p)
		return false;
	p += n;
	errno = 0;
	v = strtol(p, &end, 10);
	if (p == end || errno || (*end != ' ' && *end != '\n') || v > INT_MAX || v < INT_MIN)
		return false;
	*out = v;
	return true;
}

static int battery(void)
{
	char buf[512];
	long v, current, t, e;
	int ret = snapshot(BAT, buf, sizeof(buf));
	bool v_ok, c_ok, t_ok;

	if (ret) {
		fprintf(stderr, "MT6359P battery snapshot unavailable (%d)\n", ret);
		return 1;
	}
	fputs(buf, stdout);
	v_ok = value(buf, "voltage_err=", &e) && !e && value(buf, "voltage_uv=", &v);
	c_ok = value(buf, "current_err=", &e) && !e && value(buf, "current_ua=", &current);
	t_ok = value(buf, "temp_err=", &e) && !e && value(buf, "temp_decic=", &t);
	if (v_ok)
		printf("Battery %.3f V\n", v / 1000000.0);
	if (c_ok)
		printf("Net battery current %+.3f mA (%s)\n", current / 1000.0,
		       current > 0 ? "into cell" : current < 0 ? "from cell" : "zero reading");
	if (t_ok)
		printf("Battery thermistor %.1f C\n", t / 10.0);
	puts("No capacity estimate or USB port temperature. See phone charger for limits.");
	return !(v_ok && c_ok && t_ok);
}

/* Read only the evdev node identified by the BL8000 kernel driver.
 * The keys, rear screen and unrelated input devices are never read.
 */
static int open_panel(void)
{
	for (int i = 0; i < 64; ++i) {
		struct input_absinfo x, y, slots;
		struct input_id id;
		struct stat st;
		char path[PATH_MAX], name[80] = {0};
		int fd;

		snprintf(path, sizeof(path), BL_TEST_ROOT "/sys/class/input/event%d/device/name", i);
		if (snapshot(path, name, sizeof(name)) || strcmp(name, PANEL_NAME "\n"))
			continue;
		snprintf(path, sizeof(path), BL_TEST_ROOT "/dev/input/event%d", i);
		fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
		if (fd < 0)
			return -1;
		memset(name, 0, sizeof(name));
		if (!fstat(fd, &st) && S_ISCHR(st.st_mode) &&
		    ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 &&
		    !strcmp(name, PANEL_NAME) && ioctl(fd, EVIOCGID, &id) >= 0 &&
		    id.bustype == BUS_SPI && ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &slots) >= 0 &&
		    !slots.minimum && slots.maximum == 9 &&
		    ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &x) >= 0 &&
		    ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &y) >= 0 &&
		    !x.minimum && x.maximum == 1079 && !y.minimum && y.maximum == 2459)
			return fd;
		close(fd);
		return -1;
	}
	return -1;
}

struct tap {
	unsigned int slot, mask, axes, peak, frames;
	bool started;
};

static int input_step(struct tap *t, const struct input_event *e)
{
	if (e->type == EV_SYN && e->code == SYN_DROPPED)
		return -1;
	if (e->type == EV_ABS) {
		switch (e->code) {
		case ABS_MT_SLOT:
			if ((unsigned)e->value >= 10)
				return -1;
			t->slot = (unsigned)e->value;
			break;
		case ABS_MT_TRACKING_ID:
			if (e->value >= 0)
				t->mask |= 1U << t->slot;
			else if (e->value == -1)
				t->mask &= ~(1U << t->slot);
			else
				return -1;
			break;
		case ABS_MT_POSITION_X:
		case ABS_MT_POSITION_Y:
			if ((unsigned)e->value >= (e->code == ABS_MT_POSITION_X ? 1080U : 2460U))
				return -1;
			t->axes |= e->code == ABS_MT_POSITION_X ? 1U : 2U;
			break;
		}
	}
	if (e->type == EV_SYN && e->code == SYN_REPORT) {
		unsigned int points = __builtin_popcount(t->mask);

		t->frames++;
		if (points > t->peak)
			t->peak = points;
		if (points)
			t->started = true;
		else if (t->started && t->axes == 3)
			return 1;
	}
	return 0;
}

struct touch_sample {
	long epoch, rejected, frames;
};

static bool touch_sample_ok(const char *text, struct touch_sample *s)
{
	long blocked, contacts;

	return !strncmp(text, "running=1 step=running error=0 lit=1 ",
			sizeof("running=1 step=running error=0 lit=1 ") - 1) &&
		value(text, "blocked=", &blocked) && !blocked &&
		value(text, "contacts=", &contacts) && !contacts &&
		value(text, "epoch=", &s->epoch) && s->epoch >= 0 &&
		value(text, "rejected=", &s->rejected) && s->rejected >= 0 &&
		value(text, "frames=", &s->frames) && s->frames >= 0;
}

static bool touch_sample_pair(const struct touch_sample *a, const struct touch_sample *b)
{
	return a->epoch == b->epoch && a->rejected == b->rejected &&
	       b->frames >= a->frames && b->frames - a->frames >= 2;
}

static int test_panel(void)
{
	struct tap t = { 0 };
	struct pollfd p = { .fd = open_panel(), .events = POLLIN };
	struct input_absinfo slot;
	struct touch_sample before, after;
	char state[512];
	int64_t end = monotonic_us() + 15000000;
	int result = 0;

	if (p.fd < 0) {
		fputs("Main touch evdev unavailable. Check phone touch and /dev/input.\n", stderr);
		return 1;
	}
	if (snapshot(TOUCH "state", state, sizeof(state)) || !touch_sample_ok(state, &before)) {
		fputs("Main touch must be running, healthy and lit with no fingers down.\n", stderr);
		close(p.fd);
		return 1;
	}
	if (ioctl(p.fd, EVIOCGABS(ABS_MT_SLOT), &slot) < 0 || (unsigned)slot.value >= 10) {
		close(p.fd);
		return 1;
	}
	t.slot = (unsigned)slot.value;
	puts("Within 15 s touch, move in both axes and lift. No coordinates are logged.");
	fflush(stdout);
	while (!result) {
		int64_t remaining = end - monotonic_us();
		struct input_event events[32];
		ssize_t n;
		int rc;

		if (remaining <= 0)
			break;
		rc = poll(&p, 1, (int)((remaining + 999) / 1000));
		if (rc < 0 && errno == EINTR)
			continue;
		if (!rc)
			break;
		if (rc < 0 || (p.revents & (POLLERR | POLLHUP | POLLNVAL))) {
			result = -1;
			break;
		}
		n = read(p.fd, events, sizeof(events));
		if (n < 0 && (errno == EAGAIN || errno == EINTR))
			continue;
		if (n <= 0 || (size_t)n % sizeof(*events)) {
			result = -1;
			break;
		}
		for (size_t i = 0; !result && i < (size_t)n / sizeof(*events); ++i)
			result = input_step(&t, &events[i]);
	}
	close(p.fd);
	/* A failed report, blank or pause also causes a synthetic lift. */
	if (result > 0 && (snapshot(TOUCH "state", state, sizeof(state)) ||
	    !touch_sample_ok(state, &after) || !touch_sample_pair(&before, &after))) {
		fputs("Touch session changed or lost reports. Lift is unconfirmed.\n", stderr);
		result = -1;
	}
	printf("evdev=%s frames=%u peak_contacts=%u axes=%u\n",
	       result > 0 ? "contact-lift" : result ? "invalid" : "timeout",
	       t.frames, t.peak, t.axes);
	return result != 1;
}

static int touch(const char *op)
{
	int ret;

	if (!op)
		ret = devices_cmd("touch");
	else if (!strcmp(op, "test"))
		ret = test_panel();
	else if (!strcmp(op, "start") || !strcmp(op, "stop") || !strcmp(op, "identify"))
		ret = issue(TOUCH "command", op);
	else
		return 2;
	return show_state(TOUCH "state") || ret;
}

/* This explicit operation starts conversions. Never call it from the
 * monitor, from the ordinary heat command or from capability detection.
 */
static int usb_meter(void)
{
	char buf[512];
	long blocked, temp, uv, ua, online, elapsed, die, vbus, ibus;
	int end = 0;
	int ret = snapshot(METER, buf, sizeof(buf));

	if (ret) {
		fprintf(stderr, "MT6360 meter unavailable (%d)\n", ret);
		return 1;
	}
	if (strncmp(buf, "stage=ok ", 9)) {
		fputs(buf, stdout);
		if (value(buf, "blocked=", &blocked) && blocked)
			fputs("ADC restoration unconfirmed. Stop active measurements.\n", stderr);
		else
			fputs("No verified measurement. Keep stage, detail, error and cleanup.\n", stderr);
		return 1;
	}
	/* One complete reply from one conversion sequence. Recheck the
	 * integer scaling locally without rereading the PMU or its limit.
	 */
	if (sscanf(buf, "stage=ok error=0 blocked=0 die_c=%ld vbus_uv=%ld "
		   "ibus_ua=%ld raw_die=%ld raw_vbus=%ld raw_ibus=%ld "
		   "elapsed_ms=%ld online=%ld%n", &temp, &uv, &ua, &die,
		   &vbus, &ibus, &elapsed, &online, &end) != 8 ||
	    strcmp(buf + end, "\n") || strchr(buf, '\n') != buf + end ||
	    (online != 0 && online != 1) || elapsed < 225 || elapsed >= 1200 ||
	    die < 1 || die >= 65535 || temp != (die * 105 - 8000) / 100 || temp >= 120 ||
	    vbus < online || vbus >= 65535 || uv != vbus * 6250 ||
	    ibus < 0 || ibus >= 65535 || (ua != ibus * 1900 && ua != ibus * 2500)) {
		fputs("Incomplete or inconsistent MT6360 response. No reading.\n", stderr);
		return 1;
	}
	fputs(buf, stdout);
	printf("MT6360 die %ld C. Connector temperature unknown.\n", temp);
	printf("Controller input %.3f V %.1f mA", uv / 1000000.0, ua / 1000.0);
	if (online)
		printf(" (~%.3f W, sequential samples)", (double)uv * ua / 1e12);
	else
		printf(" (no detected input)");
	putchar('\n');
	return 0;
}

static int sensors(const char *op, bool sample)
{
	static const char * const allowed[] = {
		"accel", "gyro", "mag", "light", "proximity", "pressure", "identify", "stop",
	};
	char cmd[18];
	int ret = 0;

	if (op) {
		size_t i = 0;
		while (i < sizeof(allowed) / sizeof(*allowed) && strcmp(op, allowed[i]))
			++i;
		if (i == sizeof(allowed) / sizeof(*allowed) || (sample && i >= 5))
			return 2;
		if (sample) {
			snprintf(cmd, sizeof(cmd), "sample %s", allowed[i]);
			ret = issue(HUB "query", cmd);
		} else {
			ret = issue(HUB "query", op);
		}
	}
	ret |= show_state(HUB "status");
	ret |= show_state(HUB "results");
	return ret;
}

int peripheral_cmd(int argc, char **argv)
{
	const char *op = argc == 3 ? argv[2] : NULL;

	if (argc < 2 || argc > 4 || geteuid())
		return 2;
	if (argc == 4 && !strcmp(argv[1], "sensors") && !strcmp(argv[2], "sample"))
		return sensors(argv[3], true);
	if (argc == 4) {
		char cmd[14];
		int ret;

		if (strcmp(argv[1], "touch") || strcmp(argv[2], "load") ||
		    strlen(argv[3]) != 8 || strspn(argv[3], "0123456789abcdef") != 8 ||
		    !strcmp(argv[3], "00000000") || !strcmp(argv[3], "ffffffff"))
			return 2;
		memcpy(cmd, "load ", 5);
		memcpy(cmd + 5, argv[3], 9);
		ret = issue(TOUCH "command", cmd);
		return show_state(TOUCH "state") || ret;
	}
	if (!strcmp(argv[1], "touch"))
		return touch(op);
	if (!strcmp(argv[1], "sensors"))
		return sensors(op, false);
	if (!op && !strcmp(argv[1], "usb-meter"))
		return usb_meter();
	if (!op && !strcmp(argv[1], "battery"))
		return battery();
	if (!op && !strcmp(argv[1], "charger")) {
		int ret;

		puts("MT6360 programmed limits. Use phone usb-meter for a separate input reading.");
		ret = show_state(CHG);
		puts("SC8541 charge pump status");
		ret |= show_state(DIVIDER);
		return ret;
	}
	return 2;
}
