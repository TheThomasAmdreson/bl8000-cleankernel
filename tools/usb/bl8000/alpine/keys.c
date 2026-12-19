// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "phone.h"
#include "press.h"

#define MAX_INPUTS 16
#define RESCAN_US 1000000LL
#define HAS(bits, i) ((bits)[(i) / 8] & (1U << ((i) % 8)))

struct device {
	dev_t id;
	int snapshot;
	char name[80];
	bool lost;
	bool power;
	struct power_press press;
};

int64_t monotonic_us(void)
{
	struct timespec t;

	if (clock_gettime(CLOCK_MONOTONIC, &t))
		_exit(1);
	return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}

static int power_down(int fd)
{
	unsigned char bits[(KEY_CNT + 7) / 8] = {0};

	if (ioctl(fd, EVIOCGKEY(sizeof(bits)), bits) < 0)
		return -1;
	return !!HAS(bits, KEY_POWER);
}

static bool identify(int fd, struct device *dev, bool monitor)
{
	unsigned char caps[(KEY_CNT + 7) / 8] = {0};
	int clock_id = CLOCK_MONOTONIC;
	struct input_id id;
	int down;

	if (ioctl(fd, EVIOCGNAME(sizeof(dev->name) - 1), dev->name) < 0 ||
	    ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(caps)), caps) < 0 ||
	    ioctl(fd, EVIOCGID, &id) < 0)
		return false;

	/* Match the onboard PMIC, never a keyboard's Power key. */
	dev->power = HAS(caps, KEY_POWER) && id.bustype == BUS_HOST &&
		id.vendor == 0x2454 && id.product == 0x6500 &&
		!strcmp(dev->name, "mtk-kpd");
	if (monitor)
		return dev->power || HAS(caps, KEY_F1) ||
			HAS(caps, KEY_VOLUMEUP) || HAS(caps, KEY_VOLUMEDOWN);
	if (!dev->power || ioctl(fd, EVIOCSCLOCKID, &clock_id) < 0)
		return false;
	down = power_down(fd);
	if (down < 0)
		return false;
	press_sync(&dev->press, down);
	return true;
}

static void discover(struct pollfd *pf, struct device *devices, bool monitor)
{
	DIR *dir = opendir("/dev/input");
	struct dirent *entry;

	if (!dir)
		return;
	while ((entry = readdir(dir))) {
		struct device dev = { .snapshot = -1 };
		struct stat st;
		int i, fd, slot = -1;

		if (strncmp(entry->d_name, "event", 5))
			continue;
		if (fstatat(dirfd(dir), entry->d_name, &st, AT_SYMLINK_NOFOLLOW) ||
		    !S_ISCHR(st.st_mode))
			continue;
		for (i = 0; i < MAX_INPUTS; i++) {
			if (pf[i].fd == -1)
				slot = i;
			else if (devices[i].id == st.st_rdev)
				break;
		}
		if (i != MAX_INPUTS || slot < 0)
			continue;

		fd = openat(dirfd(dir), entry->d_name,
			    O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
		if (fd < 0)
			continue;
		if (!identify(fd, &dev, monitor)) {
			close(fd);
			continue;
		}
		if (!monitor) {
			/* EVIOCGKEY flushes this client's EV_KEY queue in 4.19.
			 * A dup would share the same client. Keep a second open
			 * for the last, non-destructive state check.
			 */
			struct stat sample;

			dev.snapshot = openat(dirfd(dir), entry->d_name,
					      O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
			if (dev.snapshot < 0 || fstat(dev.snapshot, &sample) ||
			    sample.st_rdev != st.st_rdev) {
				if (dev.snapshot >= 0)
					close(dev.snapshot);
				close(fd);
				continue;
			}
		}
		dev.id = st.st_rdev;
		devices[slot] = dev;
		pf[slot] = (struct pollfd){ .fd = fd, .events = POLLIN };
		printf("%s: %s (%s)\n", monitor ? "input" : "BL8000 Power",
		       dev.name, entry->d_name);
	}
	closedir(dir);
}

static const char *label(unsigned int code)
{
	switch (code) {
	case KEY_POWER: return "POWER";
	case KEY_VOLUMEUP: return "VOLUMEUP";
	case KEY_VOLUMEDOWN: return "VOLUMEDOWN";
	case KEY_F1: return "F1";
	default: return NULL;
	}
}

/* A disconnect or SYN_DROPPED discards the entire pending hold. */
static int drain(int fd, struct device *dev, bool monitor)
{
	struct input_event event[32];
	ssize_t n;
	size_t i;

	for (;;) {
		n = read(fd, event, sizeof(event));
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && errno == EAGAIN)
			return 0;
		if (n <= 0 || (size_t)n % sizeof(*event))
			return -1;
		for (i = 0; i < (size_t)n / sizeof(*event); i++) {
			const struct input_event *e = &event[i];
			const char *key;

			if (e->type == EV_SYN && e->code == SYN_DROPPED) {
				dev->lost = true;
				press_sync(&dev->press, false);
			}
			if (dev->lost) {
				if (e->type == EV_SYN && e->code == SYN_REPORT) {
					int down = power_down(fd);

					if (down < 0)
						return -1;
					press_sync(&dev->press, down);
					dev->lost = false;
				}
				continue;
			}
			if (e->type != EV_KEY || !(key = label(e->code)))
				continue;
			if (monitor) {
				printf("%s %s %d\n", dev->name, key, e->value);
			} else if (e->code == KEY_POWER) {
				int64_t at = e->time.tv_sec * 1000000LL + e->time.tv_usec;
				bool toggle = press_short(&dev->press, e->value, at);

				if (press_event(&dev->press, e->value, at))
					return LONG_POWER;
				if (toggle && getppid() == 1 && kill(1, SIGRTMIN + 1))
					perror("screen request");
			}
		}
	}
}

int keys(bool monitor)
{
	struct pollfd pf[MAX_INPUTS];
	struct device devices[MAX_INPUTS] = {0};
	int64_t next_scan = 0;
	int i;

	setvbuf(stdout, NULL, _IOLBF, 0);
	for (i = 0; i < MAX_INPUTS; i++)
		pf[i] = (struct pollfd){ .fd = -1 };
	for (;;) {
		int64_t now = monotonic_us(), next;

		if (now >= next_scan) {
			discover(pf, devices, monitor);
			next_scan = now + RESCAN_US;
		}
		next = next_scan;
		for (i = 0; i < MAX_INPUTS; i++) {
			struct power_press *p = &devices[i].press;

			if (pf[i].fd >= 0 && p->armed && p->since_us + HOLD_US < next)
				next = p->since_us + HOLD_US;
		}
		if (poll(pf, MAX_INPUTS, next <= now ? 0 : (int)((next - now + 999) / 1000)) < 0) {
			if (errno == EINTR)
				continue;
			return 1;
		}
		for (i = 0; i < MAX_INPUTS; i++) {
			struct device *dev = &devices[i];
			int fd = pf[i].fd;
			int result;

			if (fd == -1)
				continue;
			if (pf[i].revents & (POLLERR | POLLHUP | POLLNVAL))
				goto disconnect;
			/* Always drain before the deadline decision, even on a timeout. */
			if ((pf[i].revents & POLLIN) || dev->press.armed) {
				result = drain(fd, dev, monitor);
				if (result == LONG_POWER)
					return result;
				if (result < 0)
					goto disconnect;
			}
			if (press_expired(&dev->press, monotonic_us())) {
				int down = power_down(dev->snapshot);

				if (down < 0)
					goto disconnect;
				/* Releases and new presses concurrent with the
				 * snapshot belong to the primary queue.
				 */
				result = drain(fd, dev, monitor);
				if (result == LONG_POWER)
					return result;
				if (result < 0)
					goto disconnect;
				if (!press_expired(&dev->press, monotonic_us()))
					continue;
				if (press_check(&dev->press, down, monotonic_us()))
					return LONG_POWER;
			}
			continue;
disconnect:
			if (dev->snapshot >= 0)
				close(dev->snapshot);
			close(fd);
			pf[i].fd = -1;
		}
	}
}
