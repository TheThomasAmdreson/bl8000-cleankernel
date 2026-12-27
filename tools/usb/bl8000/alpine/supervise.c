// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/reboot.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include "phone.h"

enum service { POWER, USB, ACM, SSH, SCREEN, MONITOR, SLEEP, NSERVICES };
enum action { NONE, OFF, RESTART, BOOTLOADER };
static const char *names[] = { "power keys", "USB", "ACM shell", "SSH", "screen", "monitor", "sleep" };

static bool bootloader_available(void)
{
	glob_t paths = {0};
	bool ok = false;

	/* Verify driver binding, not merely the existence of a static DT. */
	if (!glob("/sys/bus/platform/drivers/syscon-reboot-mode/*/of_node/mode-bootloader",
		  0, NULL, &paths) && paths.gl_pathc == 1) {
		unsigned char tag[5];
		int fd = open(paths.gl_pathv[0], O_RDONLY | O_CLOEXEC);

		if (fd >= 0) {
			ok = read(fd, tag, sizeof(tag)) == 4 &&
				!memcmp(tag, "\0\0\0\3", 4);
			close(fd);
		}
	}
	globfree(&paths);
	return ok;
}

int request_action(const char *action)
{
	struct stat self, init;
	int sig;

	if (!strcmp(action, "poweroff"))
		sig = SIGUSR2;
	else if (!strcmp(action, "reboot"))
		sig = SIGTERM;
	else if (!strcmp(action, "fastboot"))
		sig = SIGRTMIN;
	else
		return 2;

	if (getuid() != 0 || getpid() == 1 ||
	    stat("/proc/self/exe", &self) || stat("/proc/1/exe", &init) ||
	    self.st_dev != init.st_dev || self.st_ino != init.st_ino) {
		fprintf(stderr, "Requires the BL8000 init and root via local ACM\n");
		return 1;
	}
	if (sig == SIGRTMIN && !bootloader_available()) {
		fprintf(stderr, "Bootloader mode is not bound, request cancelled\n");
		return 1;
	}
	printf("Requesting %s\n", action);
	fflush(stdout);
	if (kill(1, sig) < 0) {
		perror("PID 1");
		return 1;
	}
	return 0;
}

static bool shutdown_all(enum action a)
{
	int i, cmd = LINUX_REBOOT_CMD_POWER_OFF;
	const char *arg = NULL;

	if (getpid() != 1)
		return false;
	if (a == BOOTLOADER) {
		if (!bootloader_available()) {
			fprintf(stderr, "BL8000: bootloader request refused\n");
			return false;
		}
		cmd = LINUX_REBOOT_CMD_RESTART2;
		arg = "bootloader";
	} else if (a == RESTART) {
		cmd = LINUX_REBOOT_CMD_RESTART;
	}
	fprintf(stderr, "BL8000: shutdown (%s)\n",
		arg ? arg : a == OFF ? "poweroff" : "restart");
	/* Only the initramfs and virtual filesystems are mounted by /init. */
	kill(-1, SIGTERM);
	for (i = 0; i < 10; i++) {
		pid_t child;

		do {
			child = waitpid(-1, NULL, WNOHANG);
		} while (child > 0);
		if (child < 0 && errno == ECHILD)
			break;
		usleep(100000);
	}
	kill(-1, SIGKILL);
	while (waitpid(-1, NULL, WNOHANG) > 0)
		;
	sync();
	syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2, cmd, arg);
	/* A rejected system call must leave a usable PID 1 instead of a panic. */
	perror("BL8000: reboot syscall");
	return true;
}

static bool configured(void)
{
	char name[96], path[192], state[32];
	int fd;
	ssize_t n;

	fd = open(GADGET "UDC", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	n = read(fd, name, sizeof(name) - 1);
	close(fd);
	if (n < 2)
		return false;
	name[n] = 0;
	name[strcspn(name, "\n")] = 0;
	snprintf(path, sizeof(path), "/sys/class/udc/%s/state", name);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	n = read(fd, state, sizeof(state) - 1);
	close(fd);
	if (n < 1)
		return false;
	state[n] = 0;
	state[strcspn(state, "\n")] = 0;
	return !strcmp(state, "configured");
}

static void acm_shell(void)
{
	struct termios ts;
	struct pollfd start;
	int i, fd;

	/* Open *after* setsid so job control belongs to this ttyGS session. */
	fd = open("/dev/ttyGS0", O_RDWR | O_NOCTTY);
	if (fd < 0 || ioctl(fd, TIOCSCTTY, 0) || tcgetattr(fd, &ts))
		_exit(1);
	ts.c_iflag |= ICRNL;
	ts.c_iflag &= ~(IGNCR | INLCR);
	ts.c_oflag |= OPOST | ONLCR;
	ts.c_lflag |= ISIG | ICANON | ECHOE | ECHOK;
	ts.c_lflag &= ~(ECHO | ECHONL);
	ts.c_cflag |= CREAD | HUPCL;
	if (tcsetattr(fd, TCSANOW, &ts) || tcsetpgrp(fd, getpgrp()))
		_exit(1);
	/* A freshly opened host tty may briefly echo the banner back as
	 * commands. Wait for its first line, leaving it queued for the shell.
	 */
	start = (struct pollfd){ .fd = fd, .events = POLLIN };
	if (poll(&start, 1, -1) != 1 || start.revents != POLLIN)
		_exit(1);
	ts.c_lflag |= ECHO;
	if (tcsetattr(fd, TCSANOW, &ts))
		_exit(1);
	fprintf(stderr, "BL8000 Alpine USB console ready\n");
	for (i = 0; i < 3; i++)
		if (dup2(fd, i) < 0)
			_exit(1);
	if (fd > 2)
		close(fd);
	chdir("/root");
	execl("/bin/sh", "sh", "-i", (char *)NULL);
	_exit(127);
}

static pid_t start(enum service svc)
{
	pid_t child = fork();
	sigset_t mask;

	if (child < 0) {
		perror("BL8000: fork");
		return 0;
	}
	if (child)
		return child;
	signal(SIGTERM, SIG_DFL);
	signal(SIGINT, SIG_DFL);
	signal(SIGUSR1, SIG_DFL);
	signal(SIGUSR2, SIG_DFL);
	signal(SIGCHLD, SIG_DFL);
	signal(SIGRTMIN, SIG_DFL);
	signal(SIGRTMIN + 1, SIG_DFL);
	sigemptyset(&mask);
	sigprocmask(SIG_SETMASK, &mask, NULL);
	if (setsid() < 0)
		_exit(1);
	if (svc == ACM)
		acm_shell();
	if (svc == POWER)
		_exit(keys(false));
	if (svc == MONITOR)
		_exit(monitor_service());
	if (svc == SLEEP)
		_exit(sleep_service());
	if (svc == SCREEN) {
		execl("/sbin/phone", "phone", "screen", "toggle", (char *)NULL);
		_exit(127);
	}
	execl("/bin/sh", "sh", svc == USB ? "/lib/bl8000/usb.sh" :
	      "/lib/bl8000/ssh.sh", (char *)NULL);
	_exit(127);
}

/* Linux protects PID 1 from signals whose disposition remains SIG_DFL. */
static void caught(int signo)
{
	(void)signo;
}

static int init_signals(void)
{
	const int signals[] = { SIGCHLD, SIGTERM, SIGUSR1, SIGUSR2, SIGINT,
				SIGRTMIN, SIGRTMIN + 1 };
	struct sigaction act = { .sa_handler = caught };
	sigset_t mask;
	size_t i;

	sigemptyset(&mask);
	sigemptyset(&act.sa_mask);
	for (i = 0; i < sizeof(signals) / sizeof(*signals); i++) {
		sigaddset(&mask, signals[i]);
		if (sigaction(signals[i], &act, NULL))
			return -1;
	}
	if (sigprocmask(SIG_BLOCK, &mask, NULL))
		return -1;
	return signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
}

int supervise(void)
{
	pid_t children[NSERVICES] = {0};
	int64_t retry[NSERVICES] = {0};
	bool bound = false;
	bool toggle = false;
	struct pollfd pfd = { .events = POLLIN };
	int i, fd;

	if (getpid() != 1 || getuid() != 0)
		return 1;
	fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	if (fd > 2) {
		dup2(fd, 1);
		dup2(fd, 2);
		close(fd);
	}
	while ((pfd.fd = init_signals()) < 0) {
		perror("BL8000: signalfd");
		sleep(2);
	}
	for (;;) {
		struct signalfd_siginfo sig;
		enum action action = NONE;
		pid_t child;
		int status;
		int64_t now = monotonic_us();

		while (read(pfd.fd, &sig, sizeof(sig)) == sizeof(sig)) {
			int signo = sig.ssi_signo;

			if (signo == SIGTERM || signo == SIGINT)
				action = RESTART;
			if (signo == SIGUSR1 || signo == SIGUSR2)
				action = OFF;
			if (signo == SIGRTMIN)
				action = BOOTLOADER;
			/* Only the supervised PMIC reader may request a toggle.
			 * A burst of pending toggles has even or odd parity.
			 */
			if (signo == SIGRTMIN + 1 && children[POWER] > 0 &&
			    sig.ssi_pid == (unsigned int)children[POWER] && !sig.ssi_uid)
				toggle = !toggle;
		}
		while ((child = waitpid(-1, &status, WNOHANG)) > 0) {
			for (i = 0; i < NSERVICES; i++)
				if (child == children[i])
					break;
			if (i == NSERVICES)
				continue;
			children[i] = 0;
			if (i == SCREEN) {
				if (!WIFEXITED(status) || WEXITSTATUS(status))
					fprintf(stderr, "BL8000: screen request failed (%d)\n", status);
				retry[i] = 0;
				continue;
			}
			if (i == POWER && WIFEXITED(status) &&
			    WEXITSTATUS(status) == LONG_POWER) {
				action = OFF;
				continue;
			}
			if (i == USB && WIFEXITED(status) && !WEXITSTATUS(status))
				bound = true;
			else if (i != ACM)
				fprintf(stderr, "BL8000: %s exited (%d)\n", names[i], status);
			retry[i] = now + (i == MONITOR ? 30000000 : i == SSH ? 10000000 : 1000000);
		}
		if (action != NONE && shutdown_all(action)) {
			/* Reap and restart any stopped children on failure. */
			memset(children, 0, sizeof(children));
			bound = false;
			toggle = false;
			continue;
		}
		for (i = 0; i < NSERVICES; i++) {
			if (children[i] || now < retry[i])
				continue;
			if (i == USB && bound)
				continue;
			if (i == ACM && (!configured() || access("/dev/ttyGS0", F_OK)))
				continue;
			if (i == SSH && (access(AUTH, R_OK) || access(RUN "net", R_OK)))
				continue;
			if (i == SCREEN && !toggle)
				continue;
			if (i == SLEEP && (!children[POWER] || !children[MONITOR]))
				continue;
			children[i] = start(i);
			if (i == SCREEN && children[i])
				toggle = false;
			retry[i] = now + 1000000;
		}
		poll(&pfd, 1, 500);
	}
}
