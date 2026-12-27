// SPDX-License-Identifier: GPL-2.0-only
/* One freezer writer, independent of the UDC session. No alarm or
 * wake-source configuration is accepted from scripts or the console.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#include "phone.h"
#include "wlan/wlan.h"

#define SLP RUN "sleep."
#define POLICY SLP "policy"
#define LAST SLP "last"
#define BOARD "/sys/kernel/bl8000_sleep/status"
#define LIGHT "/sys/class/backlight/bl8000/"
#define TICKS "/sys/power/wakeup_count"
#define USB_STATE "/sys/class/udc/usb0/state"
#define STABLE_MS 3000
#define ONCE_MS 120000

static int read_one(const char *path, char *buf, size_t cap)
{
	int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	ssize_t n;
	int err;

	buf[0] = 0;
	if (fd < 0)
		return -errno;
	n = read(fd, buf, cap - 1);
	err = errno;
	close(fd);
	if (n < 0)
		return -err;
	if (!n || n >= (ssize_t)cap - 1 || buf[n - 1] != '\n')
		return -EPROTO;
	buf[n - 1] = 0;
	if (strpbrk(buf, "\r\n") || strlen(buf) != (size_t)n - 1)
		return -EPROTO;
	return 0;
}

static int write_one(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	ssize_t n;
	int err;

	if (fd < 0)
		return -errno;
	n = write(fd, value, strlen(value));
	err = errno;
	close(fd);
	return n < 0 ? -err : (size_t)n != strlen(value) ? -EIO : 0;
}

static long long clock_ms(void)
{
	struct timespec t;

	if (clock_gettime(CLOCK_BOOTTIME, &t))
		return -1;
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static int save_row(const char *path, const char *row)
{
	char tmp[] = SLP "XXXXXX";
	int fd = mkstemp(tmp);
	size_t len = strlen(row);
	int ret;

	if (fd < 0)
		return -errno;
	ret = write(fd, row, len) == (ssize_t)len ? 0 : -EIO;
	if (close(fd) && !ret)
		ret = -errno;
	if (!ret && rename(tmp, path))
		ret = -errno;
	if (ret)
		unlink(tmp);
	return ret;
}

static int gate(const char *path)
{
	int fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_CREAT, 0600);

	if (fd < 0)
		return -1;
	if (flock(fd, LOCK_EX | LOCK_NB)) {
		close(fd);
		return -1;
	}
	return fd;
}

static void describe(const char *tag, const char *path)
{
	char text[2048];
	int ret = read_one(path, text, sizeof(text));

	if (ret)
		printf("%s unavailable=%d\n", tag, ret);
	else
		printf("%s %s\n", tag, text);
}

static int set_policy(const char *mode)
{
	char request[80];
	long long now = clock_ms();

	if (now < 0)
		return -EIO;
	snprintf(request, sizeof(request), "mode=%s assigned_ms=%lld\n", mode, now);
	return save_row(POLICY, request);
}

static const char *sleep_blocker(void);

int sleep_command(int argc, char **argv)
{
	int fd, result;
	const char *blocker;

	if (getuid() || geteuid() || argc < 2 || argc > 3)
		return 2;
	if (argc == 3) {
		if (strcmp(argv[2], "auto") && strcmp(argv[2], "off") &&
		    strcmp(argv[2], "once"))
			return 2;
		fd = gate(SLP "control");
		if (fd < 0)
			return 1;
		result = set_policy(argv[2]);
		close(fd);
		if (result)
			return 1;
	}
	describe("policy", POLICY);
	describe("last", LAST);
	describe("system", BOARD);
	blocker = sleep_blocker();
	printf("preflight owner=%s\n", blocker ? blocker : "none");
	describe("panel", "/sys/kernel/bl8000_display/sleep");
	describe("pmic", "/sys/class/rtc/rtc0/device/../sleep_wake");
	describe("alarm", "/sys/class/rtc/rtc0/device/sleep_alarm");
	describe("wdk", "/sys/kernel/mt6877_wdk/sleep");
	describe("tcpc", "/sys/class/tcpc/type_c_port0/device/sleep_state");
	describe("pmu", "/sys/class/power_supply/primary_chg/device/sleep_state");
	return 0;
}

static bool is_line(const char *path, const char *required)
{
	char value[128];

	return !read_one(path, value, sizeof(value)) && !strcmp(value, required);
}

static bool dark(void)
{
	return is_line(LIGHT "bl_power", "4") &&
	       is_line(LIGHT "actual_brightness", "0");
}

static const char *sleep_blocker(void)
{
	char status[1024];
	const char *grant;
	int ret;

	/* A build without MD1 has no state node. A failed or truncated
	 * read of a present node is not permission to drop the STA session.
	 * The PM notifier still covers a prepare racing either check.
	 */
	ret = read_one("/sys/kernel/bl8000_md/state", status, sizeof(status));
	if (ret && ret != -ENOENT)
		return "md-unavailable";
	if (!ret) {
		grant = strstr(status, " grant=");
		if (!grant || strncmp(grant, " grant=0 ", sizeof(" grant=0 ") - 1) ||
		    strstr(grant + 1, " grant="))
			return "md";
	}
	/* The GPU notifier rejects all non-idle sessions. Avoid tearing
	 * down a station before that refusal. Reading state never starts JM.
	 */
	ret = read_one("/sys/kernel/bl8000_gpu/state", status, sizeof(status));
	if (ret && ret != -ENOENT)
		return "gpu-unavailable";
	if (!ret && (strncmp(status, "state=off ", sizeof("state=off ") - 1) ||
		     !strstr(status, " clients=0 ")))
		return "gpu";
	return NULL;
}

static bool ready(void)
{
	char status[1024];

	if (sleep_blocker())
		return false;
	return is_line(USB_STATE, "not attached") &&
	       !read_one(BOARD, status, sizeof(status)) &&
	       strstr(status, " cpu_ready=1 usb=0 ") &&
	       strstr(status, " restore=0 ");
}

static void interrupt_wait(int sig)
{
	(void)sig;
}

/* Read before the last validation, acknowledge the very same count and
 * immediately request freeze. The kernel rejects a racing wake event.
 * A blocked counter read owns no display or USB lock.
 */
static int freeze_once(const char *request, bool once, bool *submitted)
{
	static const char *const locks[] = {
		SLP "control", RUN "trial.lock", RUN "display.lock", RUN "preview.lock",
	};
	int fds[sizeof(locks) / sizeof(locks[0])];
	char count[24], now[96];
	size_t i = 0;
	int ret, wlan;

	/* Drop only the explicitly joined STA session. WMT parks and
	 * restores radio power in the kernel. Never retain a profile or
	 * let a supplied user credential initiate a second association.
	 */
	if (read_one(POLICY, now, sizeof(now)) || strcmp(request, now) ||
	    !dark() || !ready() || getppid() != 1)
		return -ECANCELED;
	wlan = wlan_stop_guard();
	if (wlan < 0)
		return wlan;

	/* The disconnect may itself have generated a wake event. */
	alarm(3);
	ret = read_one(TICKS, count, sizeof(count));
	alarm(0);
	if (ret)
		goto done;
	if (!*count || strspn(count, "0123456789") != strlen(count)) {
		ret = -EPROTO;
		goto done;
	}
	while (i < sizeof(fds) / sizeof(fds[0])) {
		fds[i] = gate(locks[i]);
		if (fds[i] < 0) {
			ret = -EBUSY;
			goto done;
		}
		i++;
	}
	if (read_one(POLICY, now, sizeof(now)) || strcmp(request, now) ||
	    !dark() || !ready() || getppid() != 1) {
		ret = -ECANCELED;
		goto done;
	}
	if (once && set_policy("off")) {
		ret = -EIO;
		goto done;
	}
	ret = write_one(TICKS, count);
	if (!ret) {
		*submitted = true;
		ret = write_one("/sys/power/state", "freeze");
	}
done:
	while (i)
		close(fds[--i]);
	close(wlan);
	return ret;
}

/* On battery the screen must have been seen lit at least once. A
 * transient loss of PWM, boot splash, or brightness=0 is not Power-off.
 * Do not re-enter on an error or an immediate wake. A periodic alarm may
 * allow re-entry only while dark and with the cable still absent.
 */
int sleep_service(void)
{
	struct sigaction sa = { .sa_handler = interrupt_wait };
	struct utsname uts;
	char request[96], prev[96] = "";
	bool lit_seen = false, spent = false;
	long long eligible = -1;

	if (getppid() != 1 || getuid() || geteuid() || uname(&uts) ||
	    strcmp(uts.machine, "aarch64") ||
	    (strcmp(uts.release, BL8000_KERNEL) &&
	     strcmp(uts.release, BL8000_KERNEL "-iram") &&
	     strcmp(uts.release, BL8000_KERNEL "-lab")))
		return 1;
	sigemptyset(&sa.sa_mask);
	if (sigaction(SIGALRM, &sa, NULL))
		return 1;
	if (access(POLICY, F_OK) && errno == ENOENT &&
	    set_policy(!strcmp(uts.release, BL8000_KERNEL) ? "auto" : "off"))
		return 1;
	while (getppid() == 1) {
		long long now, assigned, elapsed;
		char mode[8], extra, summary[190], status[1024];
		bool once, submitted = false;
		int ret;

		if (poll(NULL, 0, 1000) < 0 && errno != EINTR)
			return 1;
		now = clock_ms();
		if (now < 0 || read_one(POLICY, request, sizeof(request)) ||
		    sscanf(request, "mode=%7s assigned_ms=%lld%c", mode, &assigned, &extra) != 2 ||
		    assigned < 0 || assigned > now) {
			eligible = -1;
			continue;
		}
		if (strcmp(request, prev)) {
			strcpy(prev, request);
			spent = false;
			eligible = -1;
		}
		once = !strcmp(mode, "once");
		if (is_line(LIGHT "bl_power", "0")) {
			lit_seen = true;
			spent = false;
			eligible = -1;
			continue;
		}
		if ((!once && strcmp(mode, "auto")) || (once && now - assigned >= ONCE_MS) ||
		    !lit_seen || spent || now < 62000 || !dark() || !ready()) {
			eligible = -1;
			continue;
		}
		if (eligible < 0)
			eligible = now;
		if (now - eligible < STABLE_MS)
			continue;
		ret = freeze_once(request, once, &submitted);
		elapsed = clock_ms() - now;
		spent = true;
		eligible = -1;
		if (!submitted && (ret == -EBUSY || ret == -EINTR || ret == -ECANCELED))
			spent = false;
		if (!ret && !once && elapsed >= 5000 &&
		    !read_one(BOARD, status, sizeof(status)) &&
		    strstr(status, " stage=resumed error=0 restore=0 "))
			spent = false;
		snprintf(summary, sizeof(summary),
			 "start_ms=%lld done_ms=%lld submitted=%u result=%d retry=%u\n",
			 now, clock_ms(), submitted, ret, !spent);
		if (save_row(LAST, summary))
			return 1;
	}
	return 0;
}
