// SPDX-License-Identifier: GPL-2.0-only
/* One explicit, bounded trial in RAM. No script or command from a
 * log is executed. No serial numbers, key codes or coordinates recorded.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#include "phone.h"
#include "trial.h"

#ifndef BL_TEST_ROOT
#define BL_TEST_ROOT ""
#endif

#define DIAG BL_TEST_ROOT "/sys/kernel/"
#define PS DIAG "bl8000_power/"
#define FG DIAG "bl8000_gauge/"
#define TC BL_TEST_ROOT "/sys/class/tcpc/type_c_port0/device/"
#define UDC BL_TEST_ROOT "/sys/class/udc/usb0/"
#define LIGHT BL_TEST_ROOT "/sys/class/backlight/bl8000/"
#define USB_SYS BL_TEST_ROOT "/sys/bus/usb/devices"
#define INPUT_SYS BL_TEST_ROOT "/sys/class/input/event"
#define INPUT_DEV BL_TEST_ROOT "/dev/input/event"
#define TRIAL_DIR BL_TEST_ROOT RUN
#define JOURNAL TRIAL_DIR "trial.log"
#define INTERLOCK TRIAL_DIR "trial.lock"
#define CANCEL TRIAL_DIR "trial.stop"
#define LAB_ID BL8000_KERNEL "-lab"
#define LINE 4097
#define HISTORY_MAX (2U * 1024 * 1024)

static const char *const ops[NOPS] = {
	"watch", "frame", "meter", "charge", "otg", "source", "pd", "pps",
};
static const char *const arms[NOPS] = {
	[OTG] = "arm-otg", [SOURCE] = "arm-source", [PD] = "pd", [PPS] = "arm-pps",
};
static volatile sig_atomic_t interrupted;

struct readings {
	char tc[LINE], pm[LINE], link[256], udc[64];
	struct path_state path;
};

static int64_t now_ms(void)
{
	struct timespec t;

	if (clock_gettime(CLOCK_BOOTTIME, &t))
		return -1;
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int line_read(const char *path, char *buf, size_t size)
{
	int fd, rc;
	ssize_t n;

	buf[0] = 0;
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	n = read(fd, buf, size - 1);
	rc = errno;
	close(fd);
	if (n < 0)
		return -rc;
	if (n < 2 || (size_t)n == size - 1 || buf[n - 1] != '\n')
		return -EPROTO;
	for (ssize_t i = 0; i < n - 1; i++)
		if (buf[i] < 32 || buf[i] > 126)
			return -EPROTO;
	buf[n - 1] = 0;
	return 0;
}

/* A command write may have been executed even when its ACK was lost. */
static int issue_once(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	ssize_t n;
	int err;

	if (fd < 0)
		return -errno;
	n = write(fd, value, strlen(value));
	err = errno;
	close(fd);
	return n < 0 ? -err : (size_t)n == strlen(value) ? 0 : -EIO;
}

/* Require a single complete token. Never trust prefix matches such as
 * session=12 in a record for session=123, or a second conflicting key.
 */
static bool field_value(const char *row, const char *key, char *dst, size_t cap)
{
	size_t k = strlen(key);
	bool found = false;

	while (*row) {
		size_t n = strcspn(row, " ");

		if (n > k && row[k] == '=' && !memcmp(row, key, k)) {
			size_t len = n - k - 1;

			if (found || !len || len >= cap)
				return false;
			memcpy(dst, row + k + 1, len);
			dst[len] = 0;
			found = true;
		}
		row += n;
		while (*row == ' ')
			++row;
	}
	return found;
}

static bool is_value(const char *row, const char *key, const char *want)
{
	char v[64];

	return field_value(row, key, v, sizeof(v)) && !strcmp(v, want);
}

static bool u32_value(const char *row, const char *key, uint32_t *out)
{
	char v[12], *end;
	unsigned long n;

	if (!field_value(row, key, v, sizeof(v)) || strspn(v, "0123456789") != strlen(v))
		return false;
	errno = 0;
	n = strtoul(v, &end, 10);
	if (errno || *end || n > UINT32_MAX)
		return false;
	*out = (uint32_t)n;
	return true;
}

static bool lab_kernel(void)
{
	struct utsname uts;

	return !uname(&uts) && !strcmp(uts.machine, "aarch64") &&
	       !strcmp(uts.release, LAB_ID);
}

static int state_read(struct readings *v)
{
	struct path_state *p = &v->path;
	bool no_data;
	int ret;

	memset(v, 0, sizeof(*v));
	ret = line_read(TC "port_state", v->tc, sizeof(v->tc));
	if (!ret)
		ret = line_read(PS "state", v->pm, sizeof(v->pm));
	if (!ret)
		ret = line_read(UDC "device/link_state", v->link, sizeof(v->link));
	if (!ret)
		ret = line_read(UDC "state", v->udc, sizeof(v->udc));
	if (ret)
		return ret;
	if (!u32_value(v->pm, "generation", &p->generation))
		return -EPROTO;
	p->blocked = !is_value(v->pm, "blocked", "0") || !is_value(v->tc, "blocked", "0") ||
		!is_value(v->pm, "cleanup", "0");
	p->claimed = !is_value(v->pm, "owner", "none") || !is_value(v->pm, "active", "0") ||
		!is_value(v->pm, "sourcing", "0") || !is_value(v->pm, "busy", "0");
	p->idle = is_value(v->tc, "mode", "sink") && is_value(v->tc, "phase", "idle") &&
		is_value(v->tc, "host", "0") && is_value(v->tc, "source", "0") &&
		is_value(v->tc, "pd", "0") && is_value(v->tc, "pps", "0") &&
		is_value(v->tc, "cc_err", "0") && is_value(v->link, "error", "0");
	p->pc = !strcmp(v->udc, "configured") && is_value(v->link, "role", "device") &&
		is_value(v->link, "clocks", "1") && is_value(v->link, "phys", "1");
	no_data = is_value(v->link, "role", "none") && is_value(v->link, "phys", "0") &&
		is_value(v->link, "clocks", "0") && !strcmp(v->udc, "not attached");
	p->off = no_data && is_value(v->pm, "detected", "0") &&
		is_value(v->pm, "attach", "0") && is_value(v->pm, "online", "0") &&
		is_value(v->pm, "source", "0") && is_value(v->tc, "vbus", "0") &&
		is_value(v->tc, "cc1", "0") && is_value(v->tc, "cc2", "0");
	p->input = is_value(v->tc, "vbus", "1") && is_value(v->pm, "detected", "1") &&
		is_value(v->pm, "online", "1") && is_value(v->pm, "attach", "1");
	p->dcp = no_data && p->input && is_value(v->pm, "source", "4");
	return 0;
}

static int admission(enum operation op, const struct readings *v, bool lab)
{
	const struct path_state *p = &v->path;

	if ((unsigned int)op >= NOPS)
		return -EINVAL;
	if (!p->pc || !p->input || !p->generation)
		return -ENOLINK;
	if (p->blocked || p->claimed || !p->idle)
		return -EBUSY;
	if (!(is_value(v->pm, "source", "1") || is_value(v->pm, "source", "2")))
		return -EPROTO;
	if (op >= CHARGE &&
	    (!lab || !is_value(v->tc, "lab", "1") || !is_value(v->pm, "lab", "1") ||
	     !is_value(v->pm, "board", "1")))
		return -EOPNOTSUPP;
	return 0;
}

static int show_line(const char *path)
{
	char buf[LINE];
	int ret = line_read(path, buf, sizeof(buf));

	if (ret)
		fprintf(stderr, "%s unavailable (%d)\n", path, ret);
	else
		puts(buf);
	return ret;
}

static int endpoint(const char *name, const char *act)
{
	bool power = !strcmp(name, "charge");
	bool gauge = !strcmp(name, "gauge");
	int ret = 0, readback;

	if (!power && !gauge) {
		if (act)
			return 2;
		ret = show_line(TC "port_state");
		ret |= show_line(UDC "device/link_state");
		if (lab_kernel())
			ret |= show_line(UDC "device/host_state");
		return ret != 0;
	}
	if (act) {
		if (strcmp(act, power ? "assess" : "sample"))
			return 2;
		ret = issue_once(power ? PS "command" : FG "command", act);
		if (ret)
			fprintf(stderr, "%s %s failed (%d)\n", name, act, ret);
	}
	readback = show_line(power ? PS "state" : FG "state");
	return ret != 0 || readback != 0;
}

/* Count devices, not interfaces, and expose no product names or serials. */
static int usb_count(void)
{
	DIR *dir = opendir(USB_SYS);
	struct dirent *e;
	int found = 0;

	if (!dir)
		return -1;
	while ((e = readdir(dir))) {
		const char *s = e->d_name;
		char v[8], path[384];

		if (!isdigit((unsigned char)*s) || !strchr(s, '-') ||
		    strspn(s, "0123456789.-") != strlen(s))
			continue;
		snprintf(path, sizeof(path), USB_SYS "/%s/authorized", s);
		if (!line_read(path, v, sizeof(v)) && !strcmp(v, "1"))
			found++;
	}
	closedir(dir);
	return found;
}

#define BITS_PER_LONG (sizeof(unsigned long) * 8)
#define TEST_BIT(a,n) (!!((a)[(n) / BITS_PER_LONG] & (1UL << ((n) % BITS_PER_LONG))))

struct hid_observation {
	int devices, keyboards, led, event;
	unsigned int changes;
};

/* Read capabilities and Caps Lock LED state only. No EV_KEY reads. */
static void observe_hid(struct hid_observation *h)
{
	int previous = h->led, event = h->event;

	h->devices = usb_count();
	h->keyboards = 0;
	h->led = -1;
	h->event = -1;
	for (int i = 0; i < 64; i++) {
		unsigned long keys[KEY_MAX / BITS_PER_LONG + 1] = {0};
		unsigned long leds[LED_MAX / BITS_PER_LONG + 1] = {0};
		char path[160], bus[16];
		struct input_id id;
		int fd;

		snprintf(path, sizeof(path), INPUT_SYS "%d/device/id/bustype", i);
		if (line_read(path, bus, sizeof(bus)) || strcmp(bus, "0003"))
			continue;
		snprintf(path, sizeof(path), INPUT_DEV "%d", i);
		fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
		if (fd < 0)
			continue;
		if (!ioctl(fd, EVIOCGID, &id) && id.bustype == BUS_USB &&
		    ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) >= 0 &&
		    TEST_BIT(keys, KEY_A) && TEST_BIT(keys, KEY_Z) && TEST_BIT(keys, KEY_ENTER)) {
			h->keyboards++;
			if (h->event < 0 &&
			    ioctl(fd, EVIOCGBIT(EV_LED, sizeof(leds)), leds) >= 0 &&
			    TEST_BIT(leds, LED_CAPSL) &&
			    ioctl(fd, EVIOCGLED(sizeof(leds)), leds) >= 0) {
				h->event = i;
				h->led = TEST_BIT(leds, LED_CAPSL);
			}
		}
		close(fd);
	}
	if (h->led >= 0 && previous >= 0 && h->event == event && previous != h->led)
		h->changes++;
}

static void signal_stop(int sig)
{
	(void)sig;
	interrupted = 1;
}

static bool cancelled(void)
{
	return interrupted || !access(CANCEL, F_OK);
}

static int request_stop(enum operation op)
{
	if (op == CHARGE)
		return issue_once(PS "command", "stop");
	if (op >= OTG)
		return issue_once(TC "port_command", "stop");
	return 0;
}

static int cancel_trial(void)
{
	int a = 0, b = 0;
	int fd = open(CANCEL, O_CREAT | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);

	if (fd >= 0)
		close(fd);
	if (lab_kernel()) {
		/* Do not wait for the owner of the log or for a sample. */
		a = request_stop(OTG);
		b = request_stop(CHARGE);
	}
	printf("Cancel requested. port=%d charge=%d marker=%d. Verify phone port and phone charge.\n",
	       a, b, fd >= 0);
	return a || b || fd < 0;
}

/* Only an explicit watch subscribes. Never use these asynchronous
 * observations to authorize any active command. All attributes are caches.
 */
static struct pollfd edge_fds[3];

static void edge_setup(void)
{
	static const char *const names[] = {
		TC "port_state",
		BL_TEST_ROOT "/sys/class/power_supply/primary_chg/device/cable_state",
		UDC "device/link_state",
	};
	char buf[LINE];

	for (unsigned int i = 0; i < 3; i++) {
		int fd = open(names[i], O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);

		if (fd >= 0 && pread(fd, buf, sizeof(buf), 0) <= 0) {
			close(fd);
			fd = -1;
		}
		edge_fds[i] = (struct pollfd){ .fd = fd, .events = POLLPRI };
	}
}

static int edge_wait(int delay)
{
	char buf[LINE];
	int mask = 0;
	int n = poll(edge_fds, 3, delay);

	if (n < 0)
		return errno == EINTR ? 0 : -errno;
	for (int i = 0; n > 0 && i < 3; i++) {
		struct pollfd *e = &edge_fds[i];

		if (!e->revents)
			continue;
		/* A sysfs notification normally sets POLLERR alongside
		 * POLLPRI. Re-read this very fd to consume its event.
		 */
		if ((e->revents & POLLPRI) && pread(e->fd, buf, sizeof(buf), 0) > 0)
			mask |= 1 << i;
		else {
			close(e->fd);
			e->fd = -1;
		}
	}
	return mask;
}

/* Plain fixed schema. Never echo the contents of arbitrary files. */
static void trace_line(FILE *out, int64_t t, const char *label, const char *path)
{
	char text[LINE];
	int ret = line_read(path, text, sizeof(text));

	if (ret)
		fprintf(out, "ms=%lld group=%s unavailable=%d\n", (long long)t, label, ret);
	else
		fprintf(out, "ms=%lld group=%s %s\n", (long long)t, label, text);
}

static void record(FILE *out, int64_t t, const struct readings *r,
		   struct hid_observation *hid, bool otg)
{
	char touch[LINE], frames[16] = "-", invalid[16] = "-", epoch[16] = "-";

	fprintf(out, "ms=%lld group=port %s\n", (long long)t, r->tc);
	fprintf(out, "ms=%lld group=charge %s\n", (long long)t, r->pm);
	fprintf(out, "ms=%lld group=link %s configured=%u\n", (long long)t, r->link, r->path.pc);
	trace_line(out, t, "refresh", DIAG "bl8000_display/refresh");
	if (!line_read(DIAG "bl8000_touch/state", touch, sizeof(touch))) {
		field_value(touch, "frames", frames, sizeof(frames));
		field_value(touch, "rejected", invalid, sizeof(invalid));
		field_value(touch, "epoch", epoch, sizeof(epoch));
	}
	fprintf(out, "ms=%lld group=touch frames=%s rejected=%s epoch=%s\n",
		(long long)t, frames, invalid, epoch);
	if (otg && is_value(r->link, "role", "host") && is_value(r->tc, "host", "1")) {
		observe_hid(hid);
		fprintf(out, "ms=%lld group=usb devices=%d keyboards=%d caps=%d led_changes=%u\n",
			(long long)t, hid->devices, hid->keyboards, hid->led, hid->changes);
	}
}

/* Run at most one measurement after a physical switch away from the
 * computer. The meter is never started by passive observation.
 */
static int measure_once(enum operation op, FILE *out, uint32_t generation)
{
	char text[LINE], cmd[32];
	int ret;

	if (cancelled())
		return -ECANCELED;
	if (op == CHARGE) {
		snprintf(cmd, sizeof(cmd), "start %u", generation);
		return issue_once(PS "command", cmd);
	}
	if (op == FRAME) {
		int64_t before = now_ms(), after;
		char when[22], *end;
		long long stamp;

		ret = refresh_readback("measure", text, sizeof(text));
		after = now_ms();
		if (before < 0 || !field_value(text, "at_ms", when, sizeof(when)) ||
		    !is_value(text, "requested", "0") ||
		    !(is_value(text, "stage", "measured") ||
		      (is_value(text, "stage", "vram") &&
		       is_value(text, "vram_match", "0")))) {
			fprintf(out, "ms=%lld group=measure unavailable=1\n", (long long)after);
			return -EIO;
		}
		errno = 0;
		stamp = strtoll(when, &end, 10);
		if (errno || *end || stamp < before || stamp > after) {
			fprintf(out, "ms=%lld group=measure unavailable=1\n", (long long)after);
			return -ESTALE;
		}
		fprintf(out, "ms=%lld group=measure start_ms=%lld %s\n",
			(long long)after, (long long)before, text);
		return ret ? -EIO : 0;
	}
	if (op != METER)
		return -EINVAL;
	ret = line_read(BL_TEST_ROOT "/sys/class/power_supply/primary_chg/device/usb_meter",
			text, sizeof(text));
	if (ret)
		return ret;
	fprintf(out, "ms=%lld group=meter %s\n", (long long)now_ms(), text);
	return is_value(text, "stage", "ok") && is_value(text, "error", "0") &&
	       is_value(text, "blocked", "0") && is_value(text, "online", "1") ? 0 : -EIO;
}

static int observe(FILE *out, enum operation op, struct readings *v, int64_t started)
{
	static const int offsets[] = { 0, 20, 60, 125, 250, 500 };
	struct handoff h = { .step = WAIT_OFF, .original = v->path.generation,
			     .start = started, .since = started };
	struct hid_observation hid = { .led = -1, .event = -1 };
	int64_t next = 0, last = started;
	int64_t edge = 0, pc_since = -1;
	uint32_t previous = v->path.generation;
	uint32_t initial = 0, session = 0;
	unsigned int series = 0, slot = 0;
	int wake = 0, trigger = 0;
	bool changed = false, first = true;
	int ret;

	if (op >= OTG && !u32_value(v->tc, "session", &initial))
		return -EPROTO;
	for (;;) {
		int64_t t = now_ms();
		bool complete = false;

		if (cancelled())
			return -ECANCELED;
		if (t < last || t - started > (op == WATCH ? SURVEY_MS : TRIAL_MS))
			return op == WATCH && t >= last ? 0 : -ETIMEDOUT;
		last = t;
		ret = state_read(v);
		if (ret)
			return ret;
		if (op == WATCH && (wake || v->path.generation != previous)) {
			trigger = wake | (v->path.generation != previous ? 8 : 0);
			previous = v->path.generation;
			/* Keep a hard bound even if the connector bounces. */
			if (++series > 64)
				return -EOVERFLOW;
			slot = 0;
			edge = next = t;
			pc_since = -1;
		}
		if (t >= next || v->path.blocked || first) {
			long size;

			if (op == WATCH && series && slot < 6)
				fprintf(out, "ms=%lld group=edge event=%u mask=%d target_ms=%d offset_ms=%lld\n",
					(long long)t, series, trigger, offsets[slot], (long long)(t - edge));
			record(out, t, v, &hid, op == OTG);
			next = t + 500;
			if (op == WATCH) {
				trace_line(out, t, "bandwidth", DIAG "bl8000_display/bandwidth");
				if (series && slot < 6) {
					int64_t done = now_ms();

					/* Skip missed slots instead of fabricating timing. */
					do {
						slot++;
					} while (slot < 6 && edge + offsets[slot] <= done);
					if (slot < 6)
						next = edge + offsets[slot];
				}
			}
			if (fflush(out) || ferror(out))
				return -EIO;
			size = ftell(out);
			if (size < 0 || (unsigned long)size > HISTORY_MAX - 32768)
				return -EIO;
		}
		if (v->path.blocked)
			return -EIO;
		if (op == WATCH) {
			if (!v->path.pc) {
				changed = true;
				pc_since = -1;
			} else if (changed) {
				if (pc_since < 0)
					pc_since = t;
				complete = t - pc_since >= 600;
			}
		} else if (op >= OTG) {
			uint32_t id;

			if (!u32_value(v->tc, "session", &id) || !id || id == initial)
				return -ESTALE;
			if (first)
				session = id;
			if (session != id)
				return -ESTALE;
			if (is_value(v->tc, "phase", "idle") && is_value(v->tc, "mode", "sink")) {
				uint32_t seen;
				unsigned int need = op == OTG ? 3 : op == SOURCE ? 1 :
					op == PD ? 4 : 4 | 16 | 32;

				complete = true;
				if (!is_value(v->tc, "error", "0") ||
				    !u32_value(v->tc, "seen", &seen) || (seen & need) != need ||
				    v->path.claimed)
					ret = -EIO;
			}
		} else if (h.step == RUNNING) {
			if (is_value(v->pm, "owner", "none")) {
				complete = true;
				if (!is_value(v->pm, "error", "0") ||
				    !is_value(v->pm, "cleanup", "0"))
					ret = -EIO;
			} else if (!is_value(v->pm, "owner", "charge") ||
				   h.generation != v->path.generation || !v->path.dcp) {
				return -ESTALE;
			}
		} else {
			enum test_step prev = h.step;

			ret = handoff_step(&h, &v->path, t);
			if (prev != h.step)
				fprintf(out, "ms=%lld group=handoff step=%d generation=%u\n",
					(long long)t, h.step, v->path.generation);
			if (ret < 0)
				return ret;
			if (ret > 0) {
				uint32_t id = h.generation;

				ret = measure_once(op, out, id);
				/* A cable replacement during a slow conversion invalidates it. */
				if (!ret) {
					ret = state_read(v);
					if (!ret && (v->path.generation != id ||
					    !v->path.dcp || v->path.blocked))
						ret = -ESTALE;
				}
				if (op != CHARGE || ret)
					complete = true;
				else {
					h.step = RUNNING;
					next = 0;
				}
			}
		}
		if (complete)
			return ret;
		first = false;
		if (op == WATCH) {
			int64_t delay = next - now_ms();

			wake = edge_wait(delay < 1 ? 1 : delay > 500 ? 500 : (int)delay);
			if (wake < 0)
				return wake;
			continue;
		}
		if (poll(NULL, 0, (op == FRAME || op == METER || op == CHARGE) &&
		    h.step < ONCE ? 150 : 500) < 0 && errno != EINTR)
			return -errno;
	}
}

static int capture(enum operation op, int ack)
{
	char temp[] = TRIAL_DIR "trial.XXXXXX";
	struct readings v;
	int ret, fd = -1, stop = 0;
	int64_t start = now_ms();
	FILE *out = NULL;
	bool armed = false;

	ret = start < 0 ? -EIO : state_read(&v);
	if (!ret)
		ret = admission(op, &v, lab_kernel());
	if (ret)
		goto reply;
	fd = mkstemp(temp);
	if (fd < 0) {
		ret = -errno;
		goto reply;
	}
	out = fdopen(fd, "w");
	if (!out) {
		ret = -errno;
		close(fd);
		unlink(temp);
		goto reply;
	}
	fprintf(out, "trial_version=1 op=%s start_ms=%lld original=%u\n",
		ops[op], (long long)start, v.path.generation);
	if (op == WATCH)
		edge_setup();
	record(out, start, &v, NULL, false);
	if (fflush(out) || ferror(out) || rename(temp, JOURNAL)) {
		ret = -EIO;
		unlink(temp);
		goto reply;
	}
	if (cancelled())
		ret = -ECANCELED;
	else if (arms[op]) {
		armed = true;
		ret = issue_once(TC "port_command", arms[op]);
	}
reply:
	if (write(ack, &ret, sizeof(ret)) != (ssize_t)sizeof(ret) && !ret)
		ret = -EPIPE;
	close(ack);
	if (!out)
		return 1;
	if (!ret)
		ret = observe(out, op, &v, start);
	if (ret && (armed || op == CHARGE))
		stop = request_stop(op);
	if (!state_read(&v))
		record(out, now_ms(), &v, NULL, false);
	fprintf(out, "trial_end_ms=%lld op=%s error=%d stop_result=%d\n",
		(long long)now_ms(), ops[op], ret, stop);
	return fclose(out) || ret ? 1 : 0;
}

/* A one-shot session outlives the ACM shell. It has no controlling tty,
 * no persistent instructions and no retry at the next boot.
 */
static int launch(enum operation op)
{
	int p[2], lock, answer = -EIO;
	pid_t child;

	lock = open(INTERLOCK, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_CREAT, 0600);
	if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB)) {
		if (lock >= 0)
			close(lock);
		fputs("Cannot start another trial. Use phone trial or phone trial stop.\n", stderr);
		return 1;
	}
	if ((unlink(CANCEL) && errno != ENOENT) || pipe2(p, O_CLOEXEC)) {
		close(lock);
		return 1;
	}
	child = fork();
	if (child == 0) {
		int sink;

		close(p[0]);
		signal(SIGHUP, SIG_IGN);
		signal(SIGPIPE, SIG_IGN);
		signal(SIGTERM, signal_stop);
		signal(SIGINT, signal_stop);
		if (setsid() < 0 || lock < 3 || p[1] < 3)
			_exit(1);
		sink = open("/dev/null", O_RDWR | O_CLOEXEC);
		if (sink < 0)
			_exit(1);
		for (int i = 0; i < 3; i++)
			if (dup2(sink, i) < 0)
				_exit(1);
		if (sink >= 3)
			close(sink);
		_exit(capture(op, p[1]));
	}
	close(p[1]);
	if (child > 0) {
		struct pollfd pollfd = { .fd = p[0], .events = POLLIN };

		if (poll(&pollfd, 1, 5000) <= 0 ||
		    read(p[0], &answer, sizeof(answer)) != (ssize_t)sizeof(answer)) {
			answer = -ETIMEDOUT;
			cancel_trial();
		}
	}
	close(p[0]);
	close(lock);
	if (answer) {
		fprintf(stderr, "Trial refused (%d). Check phone port, phone charge and the image profile.\n",
			answer);
		return 1;
	}
	printf("Trial %s armed. One physical disconnect, then the new cable. Keep unplugged for 2 s.\n",
	       ops[op]);
	puts("Stop on local warming. After returning to the computer run phone-collect.");
	return 0;
}

static int read_journal(void)
{
	char buf[8192];
	struct stat st;
	ssize_t n;
	int fd = open(JOURNAL, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);

	if (fd < 0) {
		if (errno != ENOENT)
			return 1;
		puts("trial=none");
		return 0;
	}
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != 0 ||
	    st.st_nlink != 1 || (st.st_mode & 077) || st.st_size > HISTORY_MAX) {
		close(fd);
		return 1;
	}
	while ((n = read(fd, buf, sizeof(buf))) > 0)
		if (fwrite(buf, 1, (size_t)n, stdout) != (size_t)n) {
			close(fd);
			return 1;
		}
	close(fd);
	return n < 0;
}

static int show_trial(void)
{
	int fd, ret;

	/* Never combine a previous run with the start of a new one, or
	 * allow the collector to present a half-written record as final.
	 */
	fd = open(INTERLOCK, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0) {
		if (errno != ENOENT)
			return 1;
		puts("trial=none");
		return 0;
	}
	if (flock(fd, LOCK_SH | LOCK_NB)) {
		if (errno == EWOULDBLOCK)
			puts("trial=running");
		close(fd);
		return 1;
	}
	ret = read_journal();
	close(fd);
	return ret;
}

int trial_cmd(int argc, char **argv)
{
	const char *action = argc == 3 ? argv[2] : NULL;

	if (getuid() || geteuid() || argc < 2 || argc > 3)
		return 2;
	if (!strcmp(argv[1], "trial")) {
		if (!action)
			return show_trial();
		if (!strcmp(action, "stop"))
			return cancel_trial();
		for (int i = 0; i < NOPS; i++)
			if (!strcmp(action, ops[i]))
				return launch(i);
		return 2;
	}
	if (!strcmp(argv[1], "gauge") || !strcmp(argv[1], "charge") || !strcmp(argv[1], "port"))
		return endpoint(argv[1], action);
	return 2;
}
