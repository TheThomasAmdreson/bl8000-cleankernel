// SPDX-License-Identifier: GPL-2.0
/*
 * Native single-function CDC ACM console for the BL8000 initramfs.
 * This is new user space, separate from the reconstructed kernel.
 * It has no shell, user-supplied path, raw memory or block-device command.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

/* The IDs are for the unmodified Linux single-port CDC ACM protocol.
 * See drivers/usb/gadget/legacy/serial.c, GS_VENDOR_ID, GS_CDC_PRODUCT_ID.
 * Override the pair together if the lab has its own assigned IDs.
 */
#if defined(ACM_VID) != defined(ACM_PID)
#error Define both ACM_VID and ACM_PID, or leave both undefined
#endif
#ifndef ACM_VID
#define ACM_VID 0x0525
#define ACM_PID 0xa4a7
#endif
#if ACM_VID < 1 || ACM_VID > 0xfffe || ACM_PID < 1 || ACM_PID > 0xfffe
#error Invalid CDC ACM identifiers
#endif

#define GADGET "/config/usb_gadget/g1"
#define CONFIG GADGET "/configs/b.2"
#define FUNCTION GADGET "/functions/acm.gs0"
#define UDC "/sys/class/udc/usb0"
#define CONSOLE_UID 65534
#define CONSOLE_GID 65534
#define LINE_CAP 128

static int kmsg = -1;

static void note(const char *fmt, ...)
{
	char line[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	dprintf(kmsg >= 0 ? kmsg : STDERR_FILENO, "<5>bl8000-acm: %s\n", line);
}

static void pause_ms(long ms)
{
	struct timespec rem = { ms / 1000, (ms % 1000) * 1000000L };

	while (nanosleep(&rem, &rem) && errno == EINTR)
		;
}

static int read_value(const char *path, char *buf, size_t size)
{
	int fd, error;
	ssize_t ret;

	if (size < 2)
		return -1;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	do {
		ret = read(fd, buf, size - 1);
	} while (ret < 0 && errno == EINTR);
	error = errno;
	close(fd);
	if (ret < 0) {
		errno = error;
		return -1;
	}
	buf[ret] = '\0';
	buf[strcspn(buf, "\r\n")] = '\0';
	return 0;
}

static int write_value(const char *path, const char *value)
{
	int fd, error;
	size_t len = strlen(value);
	ssize_t ret;

	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	do {
		ret = write(fd, value, len);
	} while (ret < 0 && errno == EINTR);
	error = ret < 0 ? errno : EIO;
	close(fd);
	if (ret == (ssize_t)len)
		return 0;
	errno = error;
	return -1;
}

static int directory(const char *path)
{
	struct stat st;

	if (!mkdir(path, 0755))
		return 0;
	if (errno != EEXIST || lstat(path, &st) || !S_ISDIR(st.st_mode))
		return -1;
	return 0;
}

static int mount_one(const char *type, const char *path)
{
	if (directory(path))
		return -1;
	if (mount(type, path, type, MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL))
		return -1;
	return 0;
}

static int setup_gadget(void)
{
	char vid[8], pid[8];
	unsigned int i;
	const struct {
		const char *file;
		const char *value;
	} fields[] = {
		{ GADGET "/idVendor", vid },
		{ GADGET "/idProduct", pid },
		{ GADGET "/bcdDevice", "0x2400" },
		{ GADGET "/bcdUSB", "0x0200" },
		{ GADGET "/bDeviceClass", "0x02" },
		{ GADGET "/bDeviceSubClass", "0x00" },
		{ GADGET "/bDeviceProtocol", "0x00" },
		{ GADGET "/strings/0x409/manufacturer", "Linux" },
		{ GADGET "/strings/0x409/product", "Gadget Serial v2.4" },
		{ CONFIG "/strings/0x409/configuration", "CDC ACM config" },
		{ CONFIG "/bmAttributes", "0xc0" },
		{ CONFIG "/MaxPower", "500" },
	};

	snprintf(vid, sizeof(vid), "0x%04x", (unsigned int)ACM_VID);
	snprintf(pid, sizeof(pid), "0x%04x", (unsigned int)ACM_PID);
	/* This /init owns a fresh ConfigFS mount. Never repurpose a gadget. */
	if (mkdir(GADGET, 0755) || mkdir(GADGET "/strings/0x409", 0755) ||
	    mkdir(FUNCTION, 0755) || mkdir(CONFIG, 0755) ||
	    mkdir(CONFIG "/strings/0x409", 0755))
		return -1;
	for (i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
		if (write_value(fields[i].file, fields[i].value)) {
			note("cannot write %s: %s", fields[i].file, strerror(errno));
			return -1;
		}
	}
	return symlink(FUNCTION, CONFIG "/f1");
}

/* CONFIG_DEVTMPFS is off on this kernel. The TTY major is dynamic. */
static int make_serial_node(char *name, size_t size)
{
	unsigned int index, maj, min;
	char buf[80], path[96], tail;
	struct stat st;
	dev_t dev;

	if (read_value(FUNCTION "/port_num", buf, sizeof(buf)) ||
	    sscanf(buf, "%u%c", &index, &tail) != 1 || index > 7)
		return -1;
	snprintf(path, sizeof(path), "/sys/class/tty/ttyGS%u/dev", index);
	if (read_value(path, buf, sizeof(buf)) ||
	    sscanf(buf, "%u:%u%c", &maj, &min, &tail) != 2 || !maj)
		return -1;
	dev = makedev(maj, min);
	if (major(dev) != maj || minor(dev) != min)
		return -1;
	snprintf(name, size, "/dev/ttyGS%u", index);
	if (mknod(name, S_IFCHR | 0600, dev) && errno != EEXIST)
		return -1;
	if (lstat(name, &st) || !S_ISCHR(st.st_mode) || st.st_rdev != dev)
		return -1;
	return 0;
}

static int bind_udc(void)
{
	char name[64];

	if (access(UDC, F_OK))
		return -1;
	if (read_value(GADGET "/UDC", name, sizeof(name)))
		return -1;
	if (name[0]) {
		if (!strcmp(name, "usb0"))
			return 0;
		errno = EBUSY;
		return -1;
	}
	/* This is what causes MTU3 to publish gadget-ready. Do not wait
	 * for a configured USB session before requesting the bind.
	 */
	return write_value(GADGET "/UDC", "usb0");
}

static int send_text(int fd, const char *text)
{
	struct pollfd pfd = { .fd = fd, .events = POLLOUT };
	size_t left = strlen(text);
	ssize_t n;
	int ret;

	while (left) {
		ret = poll(&pfd, 1, 2000);
		if (ret < 0 && errno == EINTR)
			continue;
		if (ret <= 0 || pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
			return -1;
		n = write(fd, text, left);
		if (n < 0 && (errno == EAGAIN || errno == EINTR))
			continue;
		if (n <= 0)
			return -1;
		text += n;
		left -= n;
	}
	return 0;
}

static int report_file(int fd, const char *label, const char *path)
{
	char value[128], reply[192];

	if (read_value(path, value, sizeof(value)) || !value[0])
		strcpy(value, "unavailable");
	snprintf(reply, sizeof(reply), "%s %s\r\n", label, value);
	return send_text(fd, reply);
}

static int respond(int fd, const char *cmd)
{
	struct utsname uts;
	char line[192];

	if (!strcmp(cmd, "help") || !strcmp(cmd, "?"))
		return send_text(fd, "help | kernel | uptime | cpu | usb | power | watchdog | status\r\n");
	if (!strcmp(cmd, "kernel")) {
		if (uname(&uts))
			return send_text(fd, "kernel unavailable\r\n");
		snprintf(line, sizeof(line), "%s %s %s\r\n",
			 uts.sysname, uts.release, uts.machine);
		return send_text(fd, line);
	}
	if (!strcmp(cmd, "uptime"))
		return report_file(fd, "uptime_s idle_s", "/proc/uptime");
	if (!strcmp(cmd, "cpu"))
		return report_file(fd, "online", "/sys/devices/system/cpu/online");
	if (!strcmp(cmd, "usb")) {
		if (report_file(fd, "state", UDC "/state"))
			return -1;
		return report_file(fd, "speed", UDC "/current_speed");
	}
	if (!strcmp(cmd, "power")) {
		if (report_file(fd, "usb_online", "/sys/class/power_supply/usb/online"))
			return -1;
		return report_file(fd, "ac_online", "/sys/class/power_supply/ac/online");
	}
	if (!strcmp(cmd, "watchdog")) {
		/* Do not open /dev/watchdog or change timer ownership. */
		if (report_file(fd, "boot_heartbeat_policy",
				"/sys/module/watchdog/parameters/handle_boot_enabled"))
			return -1;
		return report_file(fd, "wdk",
				   "/sys/kernel/mt6877_wdk/status");
	}
	if (!strcmp(cmd, "status")) {
		if (respond(fd, "kernel") || respond(fd, "uptime") ||
		    respond(fd, "cpu") || respond(fd, "usb") ||
		    respond(fd, "power"))
			return -1;
		return respond(fd, "watchdog");
	}
	return send_text(fd, "unknown command, try help\r\n");
}

static int console_loop(int fd)
{
	char line[LINE_CAP], in[256];
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	size_t used = 0;
	bool discard = false;
	bool cr = false;

	if (send_text(fd, "BL8000 Linux ACM\r\nType help for commands.\r\n> "))
		return -1;
	for (;;) {
		ssize_t i, n;
		int ret = poll(&pfd, 1, -1);

		if (ret < 0 && errno == EINTR)
			continue;
		if (ret <= 0 || pfd.revents & (POLLHUP | POLLNVAL | POLLERR))
			return -1;
		n = read(fd, in, sizeof(in));
		if (n < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (n <= 0)
			return -1;
		for (i = 0; i < n; i++) {
			unsigned char ch = in[i];

			if (ch == '\n' && cr) {
				cr = false;
				continue;
			}
			cr = ch == '\r';
			if (ch == '\n' || ch == '\r') {
				line[used] = '\0';
				if (discard) {
					if (send_text(fd, "invalid line\r\n"))
						return -1;
				} else if (used && respond(fd, line)) {
					return -1;
				}
				used = 0;
				discard = false;
				if (send_text(fd, "> "))
					return -1;
			} else if (ch == 8 || ch == 127) {
				if (used)
					used--;
			} else if (ch < 32 || ch > 126 || used >= sizeof(line) - 1) {
				discard = true;
			} else if (!discard) {
				line[used++] = ch;
			}
		}
	}
}

static void serial_child(int fd)
{
	int i;

	if (kmsg >= 0)
		close(kmsg);
	for (i = 0; i < 3; i++)
		if (i != fd)
			close(i);
	if (setgroups(0, NULL) || setresgid(CONSOLE_GID, CONSOLE_GID, CONSOLE_GID) ||
	    setresuid(CONSOLE_UID, CONSOLE_UID, CONSOLE_UID) ||
	    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0))
		_exit(2);
	console_loop(fd);
	close(fd);
	_exit(0);
}

static void supervise(const char *port)
{
	struct termios tio;
	char state[40];
	int fd, status;
	pid_t child, reaped;

	for (;;) {
		if (read_value(UDC "/state", state, sizeof(state)) ||
		    strcmp(state, "configured")) {
			pause_ms(200);
			continue;
		}
		fd = open(port, O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
		if (fd < 0 || tcgetattr(fd, &tio)) {
			if (fd >= 0)
				close(fd);
			pause_ms(500);
			continue;
		}
		cfmakeraw(&tio);
		tio.c_cflag |= CLOCAL | CREAD;
		if (tcsetattr(fd, TCSANOW, &tio)) {
			close(fd);
			pause_ms(500);
			continue;
		}
		child = fork();
		if (!child)
			serial_child(fd);
		close(fd);
		if (child < 0) {
			note("cannot fork console: %s", strerror(errno));
			pause_ms(1000);
			continue;
		}
		do {
			reaped = waitpid(-1, &status, 0);
		} while ((reaped < 0 && errno == EINTR) ||
			 (reaped > 0 && reaped != child));
		if (reaped == child && WIFEXITED(status) && WEXITSTATUS(status))
			note("console setup exited %d", WEXITSTATUS(status));
		pause_ms(200);
	}
}

int main(void)
{
	char name[64];
	unsigned int waits = 0;

	if (getpid() != 1)
		return 1;
	umask(022);
	kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC | O_NONBLOCK);
	if (mount_one("proc", "/proc") || mount_one("sysfs", "/sys") ||
	    mount_one("configfs", "/config")) {
		note("mount failed: %s", strerror(errno));
		goto hold;
	}
	if (setup_gadget()) {
		note("ACM configuration failed: %s", strerror(errno));
		goto hold;
	}
	while (bind_udc()) {
		if (!(waits++ % 40))
			note("waiting for usb0: %s", strerror(errno));
		pause_ms(250);
	}
	note("CDC ACM bound to usb0");
	waits = 0;
	while (make_serial_node(name, sizeof(name))) {
		if (!(waits++ % 40))
			note("waiting for the ACM line");
		pause_ms(250);
	}
	note("port %s registered", name);
	supervise(name);
hold:
	/* Exiting PID 1 panics the kernel and obscures the original error. */
	for (;;)
		pause_ms(30000);
}
