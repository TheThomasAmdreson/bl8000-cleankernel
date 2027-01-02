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

enum service { POWER, USB, ACM, KEYGEN, SSH, SCREEN, MONITOR, SLEEP, NSERVICES };
enum action { NONE, OFF, RESTART, BOOTLOADER };
static const char *names[] = { "power keys", "USB", "ACM shell", "host key",
			       "SSH", "screen", "monitor", "sleep" };

/* Diagnostic timestamps are monotonic since boot, with no key material.
 * Each stage has exactly one writer and can only be published once.
 */
static void link_stamp(const char *path)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);

	if (fd >= 0) {
		dprintf(fd, "%lld\n", (long long)(monotonic_us() / 1000));
		close(fd);
	}
}

static bool wired_profile(void)
{
	char mode[8];
	ssize_t n;
	int fd = open("/etc/bl8000/usb", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);

	if (fd < 0)
		return false;
	n = read(fd, mode, sizeof(mode));
	close(fd);
	return n == 4 && (!memcmp(mode, "ncm\n", 4) || !memcmp(mode, "ecm\n", 4));
}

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

/* Side channel on the existing ACM tty before it has a shell owner.
 * An isolated ASCII ENQ is a canonical delimiter, not a shell command.
 * Accept no arguments. Return only the generated .pub record with its
 * fixed comment removed. No key, terminal text or pid is logged.
 */
#define LAB_ENQ 5
#define LAB_FRAME "#BL8000-HOST-1 "

static int acm_host_frame(char *out, size_t cap, const char *pub, size_t n)
{
	static const char alg[] = "ssh-ed25519 ";
	static const char comment[] = " bl8000\n";
	static const char alphabet[] =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	const size_t prefix = sizeof(alg) - 1;
	int len;

	if (n != prefix + 68 + sizeof(comment) - 1 ||
	    memcmp(pub, alg, prefix) ||
	    memcmp(pub + prefix + 68, comment, sizeof(comment) - 1))
		return -EBADMSG;
	for (size_t i = prefix; i < prefix + 68; ++i)
		if (!pub[i] || !strchr(alphabet, (unsigned char)pub[i]))
			return -EBADMSG;
	len = snprintf(out, cap, LAB_FRAME "ssh-ed25519 %.68s\n", pub + prefix);
	return len > 0 && (size_t)len < cap ? len : -EOVERFLOW;
}

static int acm_public_reply(int fd, bool expired)
{
	char pub[128], line[128];
	ssize_t n;
	int source, len;

	if (access("/etc/bl8000/authorized_keys", R_OK))
		len = snprintf(line, sizeof(line), LAB_FRAME "unpaired\n");
	else if (access(RUN "net", R_OK) || access(RUN "sshd.pid", R_OK)) {
		if (!expired)
			return 0;
		len = snprintf(line, sizeof(line), LAB_FRAME "not-ready\n");
	} else {
		source = open(HOST_PUB, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
		if (source < 0)
			return -1;
		n = read(source, pub, sizeof(pub));
		close(source);
		if (n <= 0)
			return -1;
		len = acm_host_frame(line, sizeof(line), pub, (size_t)n);
	}
	if (len <= 0 || (size_t)len >= sizeof(line) || write(fd, line, len) != len)
		return -1;
	return 1;
}

static int acm_wait_for_console(int fd, bool sideband)
{
	struct pollfd input = { .fd = fd, .events = POLLIN };
	int64_t deadline = 0;
	unsigned char ch;
	int ret, queued;

	for (;;) {
		ret = poll(&input, 1, deadline ? 100 : -1);
		if (ret < 0 && errno == EINTR)
			continue;
		if (ret < 0 || (ret && input.revents != POLLIN))
			return -1;
		if (ret) {
			/* ICANON counts complete lines, including VEOL. Leave
			 * ordinary commands queued intact for the local shell.
			 */
			if (!sideband)
				return 0;
			if (ioctl(fd, FIONREAD, &queued))
				return -1;
			if (queued != 1)
				return 0;
			if (read(fd, &ch, 1) != 1)
				return -1;
			if (ch != LAB_ENQ)
				return 0;
			if (!deadline)
				deadline = monotonic_us() + 90000000;
		}
		if (deadline) {
			ret = acm_public_reply(fd, monotonic_us() >= deadline);
			if (ret < 0)
				return -1;
			if (ret)
				deadline = 0;
		}
	}
}

/* The phone owns the real ttyGS0. A pty proxy would lose the foreground
 * terminal identity used by local-only prompts. Before opening the shell
 * leave any first command queued, keep local echo off, and send a harmless
 * comment instead of a root prompt. Host ECHO or ECHONL returns a complete
 * line. In ICANON the 4.19 n_tty TIOCINQ reports complete lines, including
 * the delimiter. Polling with events=0 waits even with a queued command.
 *
 * This is a startup interlock, not authentication or a way to control the
 * other tty once a shell is live. The Arch terminal keeps raw mode for the
 * session. Never send another marker just because one came back.
 */
#define ACM_CHECK "#BL8000-ACM-CHECK Wait for the prompt.\n"
#define ACM_SETTLE_MS 250
#define ACM_CANON_BYTES 4096 /* Linux 4.19 N_TTY_BUF_SIZE */

static int acm_verify_terminal(int fd)
{
	struct pollfd tty = { .fd = fd };
	const int bytes = sizeof(ACM_CHECK) - 1;
	int before, after, pending;

	if (ioctl(fd, FIONREAD, &before))
		return -1;
	/* Leave room even if both ends translate newlines. A full queue
	 * could otherwise discard the proof of reflection. */
	if (before < 0 || before > ACM_CANON_BYTES - bytes - 8)
		return 1;
	if (write(fd, ACM_CHECK, bytes) != bytes)
		return -1;
	/* TIOCOUTQ samples the gadget write FIFO. Empty means queued
	 * bytes left that FIFO, not proof of delivery to the remote app. */
	if (poll(&tty, 1, ACM_SETTLE_MS) != 0 ||
	    ioctl(fd, TIOCOUTQ, &pending) || ioctl(fd, FIONREAD, &after))
		return -1;
	return pending != 0 || before != after;
}

static int acm_accept_console(int fd, bool sideband)
{
	bool warned = false;
	int ret;

	for (;;) {
		if (acm_wait_for_console(fd, sideband))
			return -1;
		ret = acm_verify_terminal(fd);
		if (ret <= 0)
			return ret;
		/* No command may be recovered safely from a mixture of real
		 * input and the peer's echo. Stay silent until fresh input.
		 * Stderr still goes to kmsg. Never log terminal contents. */
		if (tcflush(fd, TCIFLUSH))
			return -1;
		if (!warned) {
			fprintf(stderr, "BL8000: ACM pre-shell not quiet, waiting for fresh input\n");
			warned = true;
		}
	}
}

static void acm_shell(void)
{
	struct termios ts;
	cc_t eol;
	bool sideband = wired_profile();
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
	eol = ts.c_cc[VEOL];
	if (sideband)
		ts.c_cc[VEOL] = LAB_ENQ;
	if (tcsetattr(fd, TCSANOW, &ts) || tcsetpgrp(fd, getpgrp()))
		_exit(1);
	if (acm_accept_console(fd, sideband))
		_exit(1);
	ts.c_cc[VEOL] = eol;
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
	if (svc == USB)
		execl("/bin/sh", "sh", "/lib/bl8000/usb.sh", (char *)NULL);
	else if (svc == KEYGEN || svc == SSH)
		execl("/bin/sh", "sh", "/lib/bl8000/ssh.sh",
		      svc == KEYGEN ? "prepare" : "serve", (char *)NULL);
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
	bool wired, prepared = false, ssh_seen = false;
	struct pollfd pfd = { .events = POLLIN };
	int i, fd;

	if (getpid() != 1 || getuid() != 0)
		return 1;
	wired = wired_profile();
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
	/* Never retry from the service loop. A later brightness belongs
	 * to the operator, including after USB reconnects and resume.
	 */
	i = display_boot_level();
	if (i)
		fprintf(stderr, "BL8000: initial backlight unchanged or unconfirmed (%d)\n", i);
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
			if (i == USB && WIFEXITED(status) && !WEXITSTATUS(status)) {
				bound = true;
				if (!access(RUN "net", R_OK))
					link_stamp(RUN "net_ms");
			} else if (i == KEYGEN && WIFEXITED(status) && !WEXITSTATUS(status)) {
				prepared = true;
				link_stamp(RUN "key_ms");
			} else if (i != ACM) {
				fprintf(stderr, "BL8000: %s exited (%d)\n", names[i], status);
			}
			retry[i] = now + (i == MONITOR ? 30000000 :
					(i == KEYGEN || i == SSH) ? 10000000 : 1000000);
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
			if (i == KEYGEN && (!wired || prepared || access(AUTH, R_OK)))
				continue;
			if (i == SSH && (!bound || !prepared || access(AUTH, R_OK) ||
					 access(RUN "net", R_OK)))
				continue;
			if (i == SCREEN && !toggle)
				continue;
			if (i == SLEEP && (!children[POWER] || !children[MONITOR]))
				continue;
			children[i] = start(i);
			if (i == ACM && children[i])
				link_stamp(RUN "acm_ms");
			if (i == SSH && children[i])
				link_stamp(RUN "ssh_ms");
			if (i == SCREEN && children[i])
				toggle = false;
			retry[i] = now + 1000000;
		}
		if (children[SSH] && !ssh_seen && !access(RUN "sshd.pid", R_OK)) {
			ssh_seen = true;
			link_stamp(RUN "pid_ms");
		}
		/* USB completion and key preparation wake signalfd immediately.
		 * Limit the brief faster poll to initial console/listener setup.
		 */
		poll(&pfd, 1, now < 10000000 &&
		     (!children[ACM] || (children[SSH] && !ssh_seen)) ? 100 : 500);
	}
}
