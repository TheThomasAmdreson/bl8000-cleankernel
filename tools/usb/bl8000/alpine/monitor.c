// SPDX-License-Identifier: GPL-2.0-only
/* Disconnected display diagnostics. One supervised child, no console or
 * network dependency. Do not mount partitions or change charging policy.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "phone.h"
#include "idle_policy.h"

#ifndef BL_TEST_ROOT
#define BL_TEST_ROOT ""
#endif
#define SYS BL_TEST_ROOT "/sys/"
#define DISPLAY SYS "kernel/bl8000_display/"
#define MAIN_TOUCH SYS "kernel/bl8000_touch/"
#define PSY SYS "class/power_supply/"
#define BC12 PSY "primary_chg/device/"
#define UDC SYS "class/udc/usb0/"
#define CPU SYS "devices/system/cpu/"
#define LIGHT SYS "class/backlight/bl8000/"
#define DMA_LAT BL_TEST_ROOT "/dev/cpu_dma_latency"
#define RECORDS BL_TEST_ROOT RUN "display.history"
#define REQUEST BL_TEST_ROOT RUN "idle.request"
#define LOCKFILE BL_TEST_ROOT RUN "idle.lock"

#define EARLY 16U
#define RING 96U
#define RECORD_SIZE 1024
#define ROWS (EARLY + RING)

struct reading {
	struct source_state source;
	char role[12];
	char udc[48];
	unsigned int transitions;
};

struct history {
	unsigned long long ms;
	char line[RECORD_SIZE];
};

struct observer {
	struct idle_trial trial;
	struct attach_window window;
	int request_fd;
	int issue_error;
	unsigned int trial_transitions;
	int abort_code;
	bool edge;
	bool retry;
	bool eligible;
	bool layout;
	int64_t next;
	int64_t settled;
	int64_t last_command;
	int64_t prev;
	enum trace_phase phase;
};

static const char * const phases[] = {
	"unavailable", "cabled", "observe", "guard", "armed", "first", "open", "last",
	"settle",
};

static const char * const handoff[] = {
	"none", "wait", "stable", "ready", "expired", "cancel",
};

static const char * const policies[] = { "auto", "observe", "compare" };

static int64_t uptime_ms(void)
{
	struct timespec t;

	if (clock_gettime(CLOCK_BOOTTIME, &t))
		return -1;
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int read_line_fd(int fd, char *out, size_t cap)
{
	ssize_t n;

	out[0] = 0;
	if (fd < 0 || lseek(fd, 0, SEEK_SET) < 0)
		return -1;
	do {
		n = read(fd, out, cap - 1);
	} while (n < 0 && errno == EINTR);
	if (n < 1 || (size_t)n == cap - 1)
		return -1;
	out[n] = 0;
	out[strcspn(out, "\r\n")] = 0;
	return 0;
}

static int read_line(const char *file, char *out, size_t cap)
{
	int fd = open(file, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	int result = read_line_fd(fd, out, cap);

	if (fd >= 0)
		close(fd);
	if (result)
		snprintf(out, cap, "-");
	return result;
}

static int number(const char *file)
{
	char text[48], *end;
	long v;

	if (read_line(file, text, sizeof(text)))
		return -1;
	errno = 0;
	v = strtol(text, &end, 10);
	if (errno || text == end || *end || v < INT_MIN || v > INT_MAX)
		return -1;
	return (int)v;
}

static int read_temperature(const char *type)
{
	glob_t names = {0};
	int value = INT_MIN;
	size_t i;

	if (!glob(SYS "class/thermal/thermal_zone*/type", 0, NULL, &names)) {
		for (i = 0; i < names.gl_pathc; ++i) {
			char name[64], path[PATH_MAX];
			const char *item = names.gl_pathv[i];

			if (read_line(item, name, sizeof(name)) || strcmp(name, type))
				continue;
			if (strlen(item) >= sizeof(path))
				break;
			/* The only varying path component comes from sysfs. */
			memcpy(path, item, strlen(item) + 1);
			strcpy(strrchr(path, '/') + 1, "temp");
			value = number(path);
			if (value == -1)
				value = INT_MIN;
			break;
		}
	}
	globfree(&names);
	return value;
}

static void show_attr(const char *key, const char *file)
{
	char buf[1024];

	read_line(file, buf, sizeof(buf));
	printf("%-14s %s\n", key, buf);
}

static void temperature_text(char *dst, size_t cap, const char *type)
{
	int v = read_temperature(type);

	if (v == INT_MIN)
		snprintf(dst, cap, "-");
	else
		snprintf(dst, cap, "%d", v);
}

struct activity {
	long long usb, wdt, attach, detect, rx, tx;
};

static long long traffic(const char *file)
{
	char buf[48], extra;
	long long value;

	if (read_line(file, buf, sizeof(buf)) ||
	    sscanf(buf, "%lld%c", &value, &extra) != 1 || value < 0)
		return -1;
	return value;
}

/* Numeric counters only. Interrupt numbers are assigned at boot. Stop
 * at the interrupt controller name, before its hardware interrupt ID.
 */
static struct activity activity_snapshot(void)
{
	struct activity a = {-1, -1, -1, -1, -1, -1};
	char row[512];
	FILE *f;

	a.rx = traffic(SYS "class/net/usb0/statistics/rx_bytes");
	a.tx = traffic(SYS "class/net/usb0/statistics/tx_bytes");
	f = fopen(BL_TEST_ROOT "/proc/interrupts", "r");
	if (!f)
		return a;
	while (fgets(row, sizeof(row), f)) {
		char *p = strchr(row, ':'), *name, *tail;
		long long total = 0;
		int cpus = 0;

		if (!p || !strchr(p, '\n'))
			continue;
		p++;
		while (*p && cpus < 8) {
			long long value;

			p += strspn(p, " \t");
			if (*p < '0' || *p > '9')
				break;
			errno = 0;
			value = strtoll(p, &tail, 10);
			if (errno || value < 0 || value > LLONG_MAX - total) {
				cpus = 0;
				break;
			}
			total += value;
			cpus++;
			p = tail;
		}
		if (!cpus)
			continue;
		p[strcspn(p, "\r\n")] = 0;
		name = strrchr(p, ' ');
		if (!name)
			continue;
		++name;
		if (!strcmp(name, "usb0"))
			a.usb = total;
		else if (strstr(p, "mt6360_pmu_irqs")) {
			if (!strcmp(name, "wdtmri"))
				a.wdt = total;
			else if (!strcmp(name, "attachi"))
				a.attach = total;
			else if (!strcmp(name, "chrdet_ext_evt"))
				a.detect = total;
		}
	}
	fclose(f);
	return a;
}

/* The RAM monitor does not read MT6360 registers. The explicit heat and
 * charger commands may read 0x4a. Neither thermal zone measures the
 * connector, battery or MT6360 junction.
 */
int heat_cmd(void)
{
	char soc[32], pmic[32];
	struct activity a;

	if (geteuid())
		return 1;
	temperature_text(soc, sizeof(soc), "mtktscpu");
	temperature_text(pmic, sizeof(pmic), "mtktspmic");
	printf("SoC_mC=%s MT6359P_mC=%s (USB port unknown. Battery via phone battery.)\n",
	       soc, pmic);
	show_attr("charger", BC12 "chg_state");
	show_attr("cable", BC12 "cable_state");
	show_attr("USB type", PSY "primary_chg/usb_type");
	show_attr("USB link", UDC "device/link_state");
	show_attr("USB profile", UDC "device/port_profile");
	show_attr("UDC", UDC "state");
	show_attr("speed", UDC "current_speed");
	a = activity_snapshot();
	printf("irq_usb=%lld wdt=%lld attach=%lld detect=%lld rx=%lld tx=%lld\n",
	       a.usb, a.wdt, a.attach, a.detect, a.rx, a.tx);
	show_attr("backlight", LIGHT "actual_brightness");
	show_attr("bl_power", LIGHT "bl_power");
	show_attr("bandwidth", DISPLAY "bandwidth");
	show_attr("idle", DISPLAY "idle");
	return 0;
}

static void read_source(struct reading *scan, const char *link, const char *cable)
{
	struct source_state *s;
	char tail;

	*scan = (struct reading){ .role = "-", .source = {
		.phys = -1, .clocks = -1, .error = -1, .attach = -1,
		.online = -1, .detected = -1, .source = -1, .type = -1,
	}};
	s = &scan->source;
	if (sscanf(link, "role=%11[a-z] phys=%d clocks=%d transitions=%u error=%d %c",
		   scan->role, &s->phys, &s->clocks, &scan->transitions, &s->error, &tail) != 5)
		return;
	s->none = !strcmp(scan->role, "none");
	s->device = !strcmp(scan->role, "device");
	if (!scan->transitions || (!s->none && !s->device &&
				   strcmp(scan->role, "host")))
		return;
	if (sscanf(cable, "attach=%d online=%d detected=%d type=%d %c",
		   &s->attach, &s->online, &s->detected, &s->type, &tail) != 4)
		return;
	s->source = number(PSY "charger/online");
	if ((unsigned)s->detected > 1 || (unsigned)s->source > 1 ||
	    (unsigned)s->phys > 1 || (unsigned)s->clocks > 1 ||
	    (unsigned)s->attach > 1 || (unsigned)s->online > 1 ||
	    (unsigned)s->type > 4 || s->error ||
	    (s->none && s->type != 0 && !s->online))
		return;
	s->valid = true;
}

static bool read_udc(struct reading *scan)
{
	static const char * const states[] = {
		"not-attached", "attached", "powered", "reconnecting",
		"unauthenticated", "default", "addressed", "configured", "suspended",
	};

	if (read_line(UDC "state", scan->udc, sizeof(scan->udc)))
		return false;
	for (size_t i = 0; scan->udc[i]; i++)
		if (scan->udc[i] == ' ')
			scan->udc[i] = '-';
	for (size_t i = 0; i < sizeof(states) / sizeof(*states); i++)
		if (!strcmp(scan->udc, states[i]))
			return true;
	strcpy(scan->udc, "-");
	return false;
}

static bool latency_layout(void)
{
	char name[48], gov[64];

	if (read_line(CPU "cpu0/cpuidle/state3/name", name, sizeof(name)) ||
	    strcmp(name, "mcusysoff"))
		return false;
	if (read_line(CPU "cpuidle/current_governor_ro", gov, sizeof(gov)) &&
	    read_line(CPU "cpuidle/current_governor", gov, sizeof(gov)))
		return false;
	return (!strcmp(gov, "mtk_menu") || !strcmp(gov, "menu")) &&
		number(CPU "cpu0/cpuidle/state1/latency") == 150 &&
		number(CPU "cpu0/cpuidle/state2/latency") == DISPLAY_LATENCY_US &&
		number(CPU "cpu0/cpuidle/state3/latency") == 1500;
}

static int effective_latency(void)
{
	int32_t limit;
	int fd = open(DMA_LAT, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = read(fd, &limit, sizeof(limit));
	close(fd);
	return n == sizeof(limit) ? limit : -1;
}

/* Linux 4.19 kernel/power/qos.c consumes exactly four bytes as native
 * binary s32. Closing this fd releases ONLY this service's request.
 */
static int set_constraint(struct observer *o, bool on)
{
	int32_t usec = DISPLAY_LATENCY_US;
	ssize_t n;
	int fd;

	if (o->request_fd >= 0) {
		if (!on) {
			close(o->request_fd);
			o->request_fd = -1;
		}
		return 0;
	}
	if (!on)
		return 0;
	fd = open(DMA_LAT, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	{
		struct stat st;

		if (fstat(fd, &st) || !S_ISCHR(st.st_mode)) {
			close(fd);
			return -ENODEV;
		}
	}
	n = write(fd, &usec, sizeof(usec));
	if (n != sizeof(usec)) {
		int error = n < 0 ? -errno : -EIO;

		close(fd);
		return error;
	}
	o->request_fd = fd;
	return 0;
}

static void token(const char *text, const char *key, char *out, size_t cap)
{
	size_t len = strlen(key), n;

	while (text && *text) {
		while (*text == ' ')
			text++;
		if (!strncmp(text, key, len) && text[len] == '=') {
			text += len + 1;
			n = strcspn(text, " \r\n");
			if (n > 0 && n < cap) {
				memcpy(out, text, n);
				out[n] = 0;
				return;
			}
			break;
		}
		text = strchr(text, ' ');
	}
	snprintf(out, cap, "-");
}

static bool load_policy(struct observer *o, int64_t first_ms)
{
	char text[80], cmd[16], extra;
	long long id;
	enum idle_mode mode;

	if (read_line(REQUEST, text, sizeof(text)) ||
	    sscanf(text, "%15[a-z] %lld %c", cmd, &id, &extra) != 2 || id <= 0)
		return false;
	if (!strcmp(cmd, "compare"))
		mode = COMPARE;
	else if (!strcmp(cmd, "observe"))
		mode = OBSERVE;
	else if (!strcmp(cmd, "auto"))
		mode = AUTO;
	else
		return false;

	if (o->last_command == id && o->trial.mode == mode)
		return false;
	o->last_command = id;
	o->abort_code = 0;
	o->trial_transitions = 0;
	o->trial = (struct idle_trial){ .mode = mode, .issued = id / 1000,
					.finished = mode == COMPARE && id < first_ms };
	return true;
}

static int request_policy(const char *arg)
{
	char tmp[] = BL_TEST_ROOT RUN "idle.XXXXXX";
	char buf[80];
	long long now = uptime_ms();
	int fd, n, ret;

	if (geteuid() || now <= 0 ||
	    (strcmp(arg, "auto") && strcmp(arg, "observe") && strcmp(arg, "compare")))
		return 2;
	fd = mkstemp(tmp);
	if (fd < 0)
		return 1;
	n = snprintf(buf, sizeof(buf), "%s %lld\n", arg, now);
	ret = write(fd, buf, (size_t)n) == n ? 0 : -1;
	if (close(fd) || ret || rename(tmp, REQUEST)) {
		unlink(tmp);
		return 1;
	}
	printf("Requested %s in RAM. Run phone idle to verify the effective setting.\n", arg);
	return 0;
}

static unsigned int idle_counts(unsigned long long counts[4], unsigned long long *time3)
{
	unsigned int i, cpu, mask = 0;

	for (cpu = 0; cpu < 8; cpu++) {
		unsigned long long values[4];

		unsigned long long elapsed;
		char timepath[180], t[48], extra;

		for (i = 0; i < 4; i++) {
			char path[180], raw[48], tail;
			int n = snprintf(path, sizeof(path), CPU "cpu%u/cpuidle/state%u/usage", cpu, i);

			if (n < 0 || (size_t)n >= sizeof(path) ||
			    read_line(path, raw, sizeof(raw)) ||
			    sscanf(raw, "%llu%c", &values[i], &tail) != 1)
				break;
		}
		if (i != 4)
			continue;
		snprintf(timepath, sizeof(timepath), CPU "cpu%u/cpuidle/state3/time", cpu);
		if (read_line(timepath, t, sizeof(t)) || sscanf(t, "%llu%c", &elapsed, &extra) != 1)
			continue;
		*time3 += elapsed;
		mask |= 1U << cpu;
		for (i = 0; i < 4; i++)
			counts[i] += values[i];
	}
	return mask;
}

/* The trace is an initramfs-only fixed ring. No raw bootargs, input events,
 * device IDs or unrestricted logs. Writes never block on a slow ACM reader.
 */
static int record_cmp(const void *a, const void *b)
{
	const struct history *x = a, *y = b;

	return (x->ms > y->ms) - (x->ms < y->ms);
}

static int show_history(bool one)
{
	struct history *rows;
	unsigned int i, count = 0;
	int fd;

	if (geteuid())
		return 1;
	fd = open(RECORDS, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0) {
		perror("history");
		return 1;
	}
	rows = calloc(ROWS, sizeof(*rows));
	if (!rows || flock(fd, LOCK_SH)) {
		free(rows);
		close(fd);
		return 1;
	}
	for (i = 0; i < ROWS; i++) {
		struct history *entry = &rows[count];

		if (pread(fd, entry->line, RECORD_SIZE, (off_t)i * RECORD_SIZE) != RECORD_SIZE)
			continue;
		entry->line[RECORD_SIZE - 1] = 0;
		if (sscanf(entry->line, "t_ms=%llu ", &entry->ms) == 1)
			count++;
	}
	close(fd);
	qsort(rows, count, sizeof(*rows), record_cmp);
	for (i = one && count ? count - 1 : 0; i < count; i++)
		puts(rows[i].line);
	free(rows);
	return count ? 0 : 1;
}

int history_cmd(int argc, char **argv)
{
	if (!strcmp(argv[1], "history"))
		return argc == 2 ? show_history(false) : 2;
	if (argc == 3)
		return request_policy(argv[2]);
	if (argc != 2 || geteuid())
		return 2;
	show_attr("link", UDC "device/link_state");
	show_attr("cable", BC12 "cable_state");
	show_attr("idle", DISPLAY "idle");
	printf("effective_us=%d\n", effective_latency());
	return show_history(true);
}

/* Preserve the original 1024-byte history layout. Optional diagnostics
 * must fit together or the original row goes out unchanged.
 */
static void append_infra_evidence(char *line, size_t size,
				  const char *idle, const char *infra)
{
	static const char *const known[] = {
		"reference", "other", "partial", "all_ones", "all_zero", "unknown",
	};
	char mask[2], cause[12], boot[12], suffix[80];
	size_t used = strlen(line);
	bool observation = false, detail;
	int n;

	token(idle, "infra_invalid", mask, sizeof(mask));
	token(idle, "infra_cause", cause, sizeof(cause));
	token(idle, "infra_dcm_boot", boot, sizeof(boot));
	for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++)
		if (!strcmp(boot, known[i]))
			observation = true;
	detail = !strcmp(infra, "unavailable") &&
		 ((!strcmp(cause, "all_ones") && mask[0] >= '1' && mask[0] <= '3') ||
		  (!strcmp(cause, "mapping") && !strcmp(mask, "0")));
	if (!observation && !detail)
		return;
	n = snprintf(suffix, sizeof(suffix), "%s%s%s%s%s%s",
		     detail ? " infra_invalid=" : "", detail ? mask : "",
		     detail ? " infra_cause=" : "", detail ? cause : "",
		     observation ? " infra_dcm_boot=" : "", observation ? boot : "");
	if (n > 0 && (size_t)n < sizeof(suffix) &&
	    used < size && (size_t)n < size - used)
		memcpy(line + used, suffix, (size_t)n + 1);
}

static void record_sample(int fd, unsigned int seq, int64_t ms,
			  const struct observer *o, const struct reading *r, const char *idle)
{
	const struct source_state *s = &r->source;
	unsigned long long c[4] = {0}, time3 = 0;
	struct activity a = {-1, -1, -1, -1, -1, -1};
	unsigned int mask = idle_counts(c, &time3);
	char raw[1024], speed[48], soc[32], line[RECORD_SIZE] = {0};
	char sodi[24], infra[24], golden[24], irq[48], rate[16], level[16], low[32];
	char stream[48], ovl[48], hrt[16], srt[16], xfer[16];
	char hz[8], uf[4], abnormal[4], dsi[4], relay[4], frames[16], bad[16];
	char session[16], changes[16];
	char stream_view[8], plane_view[8], bw_err[16];
	unsigned int slot = seq < EARLY ? seq : EARLY + (seq - EARLY) % RING;
	int n;

	token(idle, "sodi", sodi, sizeof(sodi));
	token(idle, "infra", infra, sizeof(infra));
	token(idle, "golden", golden, sizeof(golden));
	token(idle, "irq", irq, sizeof(irq));
	token(idle, "hz", hz, sizeof(hz));
	token(idle, "rdma_uf", uf, sizeof(uf));
	token(idle, "rdma_abnormal", abnormal, sizeof(abnormal));
	if (read_line(DISPLAY "refresh", raw, sizeof(raw)) ||
	    strncmp(raw, "available=1 ", sizeof("available=1 ") - 1))
		raw[0] = 0;
	token(raw, "dsi_uf", dsi, sizeof(dsi));
	token(raw, "dsi_relay", relay, sizeof(relay));
	token(raw, "changes", changes, sizeof(changes));
	/* Frame counts only. No input nodes, locations or touch events. */
	read_line(MAIN_TOUCH "state", raw, sizeof(raw));
	token(raw, "frames", frames, sizeof(frames));
	token(raw, "rejected", bad, sizeof(bad));
	token(raw, "epoch", session, sizeof(session));
	read_line(DISPLAY "stream", raw, sizeof(raw));
	token(raw, "status", stream_view, sizeof(stream_view));
	if (strcmp(stream_view, "live"))
		raw[0] = 0;
	token(raw, "added", stream, sizeof(stream));
	token(raw, "low", low, sizeof(low));
	read_line(DISPLAY "planes", raw, sizeof(raw));
	token(raw, "status", plane_view, sizeof(plane_view));
	if (strcmp(plane_view, "live"))
		raw[0] = 0;
	token(raw, "added", ovl, sizeof(ovl));
	token(raw, "retired", xfer, sizeof(xfer));
	read_line(DISPLAY "bandwidth", raw, sizeof(raw));
	token(raw, "dram", rate, sizeof(rate));
	token(raw, "hw", bw_err, sizeof(bw_err));
	if (strcmp(bw_err, "0"))
		raw[0] = 0;
	token(raw, "level", level, sizeof(level));
	token(raw, "srt100", srt, sizeof(srt));
	token(raw, "hrt30", hrt, sizeof(hrt));
	read_line(UDC "current_speed", speed, sizeof(speed));
	temperature_text(soc, sizeof(soc), "mtktscpu");
	if (!strcmp(r->role, "device"))
		a = activity_snapshot();
	n = snprintf(line, sizeof(line),
		     "t_ms=%lld phase=%s role=%s changes=%u phy=%d clk=%d link_err=%d "
		     "attach=%d online=%d detect=%d src=%d udc=%s speed=%s eligible=%d "
		     "layout=%d held_us=%d effective_us=%d guard_err=%d "
		     "trial=%lld abort=%d edge=%d cpus=%x uses=%llu,%llu,%llu,%llu "
		     "time3_us=%llu soc_mc=%s pwm=%d bl=%d "
		     "dram=%s level=%s srt100=%s hrt30=%s sodi=%s infra=%s golden=%s "
		     "rdma_ovl=%s fifo=%s added_stream=%s added_ovl=%s retired=%s "
		     "irq_usb=%lld irq_wdt=%lld rx=%lld tx=%lld "
		     "type=%d handoff=%s remain_ms=%lld policy=%s hz=%s rate_changes=%s "
		     "rdma_uf=%s rdma_abnormal=%s dsi_uf=%s dsi_relay=%s "
		     "touch_frames=%s touch_rejected=%s touch_epoch=%s "
		     "stream_view=%s plane_view=%s bw_err=%s retry=%d",
		     (long long)ms, phases[o->phase], r->role, r->transitions, s->phys,
		     s->clocks, s->error, s->attach, s->online, s->detected, s->source,
		     r->udc, speed, o->eligible, o->layout,
		     o->request_fd < 0 ? 0 : DISPLAY_LATENCY_US, effective_latency(),
		     o->issue_error, o->trial.mode == COMPARE ? (long long)o->last_command : 0LL,
		     o->abort_code, o->edge, mask, c[0], c[1], c[2], c[3], time3, soc,
		     number(LIGHT "actual_brightness"), number(LIGHT "bl_power"),
		     rate, level, srt, hrt, sodi, infra, golden, irq, low, stream, ovl, xfer,
		     a.usb, a.wdt, a.rx, a.tx, s->type, handoff[o->window.event],
		     o->phase == SETTLE ? (long long)(o->window.deadline - ms) : 0LL,
		     policies[o->trial.mode], hz, changes, uf, abnormal, dsi, relay,
		     frames, bad, session, stream_view, plane_view, bw_err, o->retry);
	if (n < 0 || (size_t)n >= sizeof(line))
		return;
	append_infra_evidence(line, sizeof(line), idle, infra);
	if (flock(fd, LOCK_EX | LOCK_NB))
		return;
	ssize_t done = pwrite(fd, line, sizeof(line), (off_t)slot * RECORD_SIZE);
	if (done > 0 && done < (ssize_t)sizeof(line)) {
		char empty = 0;
		ssize_t ignored = pwrite(fd, &empty, 1, (off_t)slot * RECORD_SIZE);
		(void)ignored;
	}
	flock(fd, LOCK_UN);
}

static unsigned int resume_ring(int fd)
{
	char text[64];
	unsigned long long newest = 0, t;
	unsigned int i, seq = 0;

	for (i = 0; i < ROWS; i++) {
		if (pread(fd, text, sizeof(text) - 1, (off_t)i * RECORD_SIZE) != sizeof(text) - 1)
			continue;
		text[sizeof(text) - 1] = 0;
		if (sscanf(text, "t_ms=%llu ", &t) == 1 && t >= newest) {
			newest = t;
			seq = i + 1;
		}
	}
	return seq;
}

static int watch(struct pollfd *p, const char *path, char *line, size_t cap)
{
	if (p->fd < 0)
		p->fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (p->fd < 0)
		return -1;
	/* kernfs signals normal changes as POLLPRI | POLLERR together. */
	if (read_line_fd(p->fd, line, cap)) {
		close(p->fd);
		p->fd = -1;
		return -1;
	}
	return 0;
}

static int64_t next_sample(int64_t ms, bool comparing)
{
	static const int times[] = {5, 15, 29, 34, 50, 58, 60, 62, 66, 72, 90};
	int64_t next = ms + (comparing ? 5000 : 15000);
	size_t i;

	for (i = 0; i < sizeof(times) / sizeof(*times); ++i) {
		int64_t t = times[i] * 1000LL;

		if (ms < t && t < next)
			return t;
	}
	return next;
}

/* This loop is a separate session from ACM. The only control it owns
 * is one auto-released PM QoS file description. No framebuffer drawing,
 * PHY register access, hotplug commands, or polling of the charger IC.
 */
int monitor_service(void)
{
	struct observer o = {.request_fd = -1};
	struct pollfd fds[] = {{.fd = -1, .events = POLLPRI}, {.fd = -1, .events = POLLPRI}};
	char link[160] = "", cable[160] = "", idle[1024] = "";
	char prev_link[160] = "", prev_cable[160] = "";
	char prev_udc[48] = "";
	int64_t start = uptime_ms();
	unsigned int seq;
	int lock, output;

	if (getppid() != 1 || getuid() || start < 0)
		return 1;
	lock = open(LOCKFILE, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB))
		return 1;
	output = open(RECORDS, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (output < 0)
		return 1;
	seq = resume_ring(output);
	for (;;) {
		enum trace_phase phase;
		struct idle_trial preview;
		int64_t now = uptime_ms();
		struct reading scan;
		bool changed, sample, command, udc_known, guard;
		bool had_vote = o.request_fd >= 0;
		int rc;

		if (now < 0 || now < o.prev)
			break;
		o.prev = now;
		command = load_policy(&o, start);
		if (watch(&fds[0], UDC "device/link_state", link, sizeof(link)))
			link[0] = 0;
		if (watch(&fds[1], BC12 "cable_state", cable, sizeof(cable)))
			cable[0] = 0;
		changed = strcmp(prev_link, link) || strcmp(prev_cable, cable);
		if (changed) {
			strcpy(prev_link, link);
			strcpy(prev_cable, cable);
			o.settled = now + 2500;
		}
		read_source(&scan, link, cable);
		udc_known = read_udc(&scan);
		if (strcmp(prev_udc, scan.udc))
			changed = true;
		strcpy(prev_udc, scan.udc);
		/* POLLPRI can merge a quick reconnect and detach. A changed
		 * transition counter invalidates the disconnected comparison.
		 */
		if (o.trial.start && !o.trial.finished &&
		    (o.trial_transitions != scan.transitions || !no_source(&scan.source))) {
			o.abort_code = 1;
			o.trial.finished = true;
		}
		sample = changed || command || now >= o.next || (o.settled && now >= o.settled);
		/* Do not release or acquire a vote using the previous phase's
		 * stale observations. Refresh before changing the trial state.
		 */
		preview = o.trial;
		phase = idle_decide(&preview, &scan.source, o.layout && o.eligible, now / 1000);
		if (phase != o.phase && !(phase == CABLED && o.phase == SETTLE))
			sample = true;
		if (o.settled && now >= o.settled)
			o.settled = 0;
		if (sample) {
			char error[16];

			o.layout = latency_layout();
			o.retry = false;
			o.eligible = !read_line(DISPLAY "idle", idle, sizeof(idle)) &&
				!strncmp(idle, "eligible=1 ", 11);
			token(idle, "err", error, sizeof(error));
			/* One fresh read before dropping an existing AUTO vote on
			 * an isolated row timeout. Never grant on stale evidence.
			 */
			if (!o.eligible && had_vote && o.layout && o.trial.mode == AUTO &&
			    !strcmp(error, "-110")) {
				o.retry = true;
				o.eligible = !read_line(DISPLAY "idle", idle, sizeof(idle)) &&
					!strncmp(idle, "eligible=1 ", 11);
			}
		}
		if (o.trial.start && !o.trial.finished && (!o.layout || !o.eligible)) {
			o.abort_code = 2;
			o.trial.finished = true;
		}
		phase = idle_decide(&o.trial, &scan.source, o.layout && o.eligible, now / 1000);
		/* Observe cancels our request even if it races cable detection
		 * or arrives in the middle of USB enumeration.
		 */
		phase = attach_decide(&o.window, o.phase, phase, &scan.source, scan.transitions,
				      had_vote && o.trial.mode != OBSERVE, udc_known,
				      !strcmp(scan.udc, "configured"), now);
		if (phase == FIRST)
			o.trial_transitions = scan.transitions;
		if (phase != o.phase)
			sample = true;
		guard = wants_guard(o.trial.mode, phase, o.layout && o.eligible);
		if (!guard || o.request_fd >= 0 || sample)
			o.issue_error = set_constraint(&o, guard);
		if ((phase == FIRST || phase == LAST) && o.issue_error) {
			o.trial.finished = true;
			o.abort_code = 3;
			phase = UNAVAILABLE;
			sample = true;
		}
		o.edge = changed || phase != o.phase || had_vote != (o.request_fd >= 0);
		o.phase = phase;
		if (o.edge)
			o.settled = now + 2000;

		if (sample) {
			record_sample(output, seq++, now, &o, &scan, idle);
			o.next = phase == SETTLE ? now + 1000 :
				next_sample(now, phase == FIRST || phase == OPEN || phase == LAST);
		}
		rc = poll(fds, 2, phase == SETTLE ? ATTACH_POLL_MS : 1000);
		if (rc < 0 && errno != EINTR)
			break;
		if (rc > 0) {
			for (int i = 0; i < 2; i++) {
				if ((fds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) &&
				    !(fds[i].revents & POLLPRI)) {
					close(fds[i].fd);
					fds[i].fd = -1;
					usleep(200000);
				}
			}
		}
	}
	set_constraint(&o, false);
	return 1;
}
