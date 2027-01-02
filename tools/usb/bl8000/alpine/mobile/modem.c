// SPDX-License-Identifier: GPL-2.0-only
/* Local, explicit MD1 supervisor. One request at a time. No client data
 * is accepted over TCP, the console, a process argument or a trace. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../phone.h"
#include "bl_fs.h"
#include "session.h"

#define MD_SYS "/sys/kernel/bl8000_md/"
#define MD_LOCK RUN "md.lock"
#define MD_FS_STAT RUN "md-fs.status"

static volatile sig_atomic_t stopping;

/* One fixed-size acknowledgement over our private parent/child pipe. */
struct fs_ready {
	int result;
	struct bl_nv_status nv;
};

int ensure_standard_fds(void)
{
	int fd;

	for (fd = 0; fd <= 2; ++fd) {
		if (fcntl(fd, F_GETFD) >= 0)
			continue;
		if (errno != EBADF || open("/dev/null", O_RDWR) != fd)
			return -EBADF;
	}
	return 0;
}

static void stop_fsd(int sig)
{
	(void)sig;
	stopping = 1;
}

static int control(const char *action)
{
	int fd = open(MD_SYS "command", O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	ssize_t n;
	int ret;

	if (fd < 0)
		return -errno;
	n = write(fd, action, strlen(action));
	ret = n < 0 ? -errno : (size_t)n != strlen(action) ? -EIO : 0;
	if (close(fd) && !ret)
		ret = -errno;
	return ret;
}

static int read_status(bool power, char *buf, size_t len)
{
	int fd = open(power ? MD_SYS "power_state" : MD_SYS "state",
		      O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	ssize_t n;
	int ret;

	if (fd < 0)
		return -errno;
	n = read(fd, buf, len - 1);
	ret = n < 0 ? -errno : (!n || (size_t)n >= len - 1) ? -EBADMSG : 0;
	close(fd);
	if (!ret) {
		if (buf[n - 1] != '\n' || memchr(buf, '\0', (size_t)n) ||
		    memchr(buf, '\n', (size_t)n - 1))
			return -EBADMSG;
		buf[n] = '\0';
	}
	return ret;
}

static int snapshot(char *buf, size_t len)
{
	return read_status(false, buf, len);
}

static void record_stats(int fd, const struct bl_fs *s, int error)
{
	char line[768];
	int len = snprintf(line, sizeof(line),
		"fs_error=%d requests=%llu replies=%llu missing=%llu denied=%llu unsupported=%llu "
		"nv_indexed=%u nv_fetched=%u nv_step=%s nv_detail=%s nv_error=%d "
		"nv_write_ops=%llu protect_ops=%llu protect_write_ops=%llu "
		"first_failed_op=%u first_failed_result=%d\n",
		error, (unsigned long long)s->requests, (unsigned long long)s->responses,
		(unsigned long long)s->missing, (unsigned long long)s->denied,
		(unsigned long long)s->unsupported, s->nv_indexed, s->nv_fetched,
		s->nv.step[0] ? s->nv.step : "none", s->nv.detail[0] ? s->nv.detail : "none",
		s->nv.error, (unsigned long long)s->nv_write_ops,
		(unsigned long long)s->protect_ops, (unsigned long long)s->protect_write_ops,
		s->first_failed_op, s->first_failed_result);

	if (fd >= 0 && len > 0 && (size_t)len < sizeof(line) &&
	    pwrite(fd, line, (size_t)len, 0) == len && ftruncate(fd, len))
		return;
}

static int fsd(int report, const char *root)
{
	struct bl_fs s = BL_FS_INIT;
	struct fs_ready ready = {};
	struct rlimit zero = { 0, 0 };
	struct sigaction sa = { .sa_handler = stop_fsd };
	uint64_t last = 0;
	int nullfd, stats = -1, ret = 0;

	umask(0077);
	sigemptyset(&sa.sa_mask);
	if (signal(SIGPIPE, SIG_IGN) == SIG_ERR || setsid() < 0 ||
	    setrlimit(RLIMIT_CORE, &zero) ||
	    prctl(PR_SET_DUMPABLE, 0) || sigaction(SIGTERM, &sa, NULL) ||
	    sigaction(SIGINT, &sa, NULL) || sigaction(SIGHUP, &sa, NULL))
		ret = -errno;
	nullfd = open("/dev/null", O_RDWR | O_CLOEXEC);
	if (!ret && (nullfd < 0 || dup2(nullfd, 0) < 0 ||
		     dup2(nullfd, 1) < 0 || dup2(nullfd, 2) < 0))
		ret = -errno;
	if (nullfd > 2)
		close(nullfd);
	if (!ret) {
		stats = open(MD_FS_STAT, O_CREAT | O_WRONLY | O_TRUNC |
			     O_CLOEXEC | O_NOFOLLOW, 0600);
		if (stats < 0)
			ret = -errno;
	}
	if (!ret)
		ret = root ? bl_fs_start(&s, root) : bl_fs_start_nvdata(&s);
	if (!ret && stopping)
		ret = -ECANCELED;
	record_stats(stats, &s, ret);
	/* A pipe inherited from the parent cannot refer to an earlier
	 * daemon. Success is published only after the FS port was claimed. */
	ready.result = ret;
	ready.nv = s.nv;
	if (write(report, &ready, sizeof(ready)) != (ssize_t)sizeof(ready))
		ret = -EPIPE;
	close(report);
	while (!ret && !stopping) {
		int rc = bl_fs_read(&s, 500);

		if (rc < 0 && rc != -EINTR)
			ret = rc;
		if (s.requests != last || ret) {
			record_stats(stats, &s, ret);
			last = s.requests;
		}
	}
	bl_fs_stop(&s);
	if (stats >= 0)
		close(stats);
	return ret && ret != -ENOLINK;
}

static int wait_ready(int fd)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	struct fs_ready status;
	int ret;

	ret = poll(&p, 1, 30000);
	if (ret < 0)
		return -errno;
	if (!ret)
		return -ETIMEDOUT;
	if (!(p.revents & POLLIN) ||
	    read(fd, &status, sizeof(status)) != (ssize_t)sizeof(status))
		return -EPIPE;
	if (status.result && status.nv.error)
		fprintf(stderr, "nv_step=%s nv_detail=%s nv_error=%d\n",
			status.nv.step, status.nv.detail, status.nv.error);
	return status.result;
}

/* Verify the specific GPT, private mount and file metadata. There is
 * no start grant or FS read request, so no file content can be fetched. */
static int check_nvdata(void)
{
	struct bl_fs s = BL_FS_INIT;
	struct rlimit limit = { 0, 0 };
	int ret, stop;

	if (setrlimit(RLIMIT_CORE, &limit) || prctl(PR_SET_DUMPABLE, 0))
		return -errno;
	/* A metadata-only check needs the FS endpoint, never the IP plane. */
	ret = control("prepare-ccif");
	if (ret)
		return ret;
	ret = bl_fs_start_nvdata(&s);
	if (!ret && ioctl(s.fd, BL_NV_FINISH, 0UL)) {
		ret = -errno;
		s.nv.error = ret;
		memcpy(s.nv.step, "client", sizeof("client"));
		memcpy(s.nv.detail, "index_finish", sizeof("index_finish"));
	}
	bl_fs_stop(&s);
	stop = control("stop");
	printf("nv_indexed=%u nv_fetched=%u scan=%d stop=%d "
	       "nv_step=%s nv_detail=%s nv_error=%d\n",
	       s.nv_indexed, s.nv_fetched, ret, stop,
	       s.nv.step[0] ? s.nv.step : "none",
	       s.nv.detail[0] ? s.nv.detail : "none", s.nv.error);
	return ret ?: stop;
}

static bool probe_off(const char *state)
{
	return strstr(state, " ready=0 prepared=0 fs=0 power=0 power_error=0 grant=0 ") &&
	       strstr(state, " cleanup=0 ") && strstr(state, " ccif_probe=0 ") &&
	       strstr(state, " ccif_only=0\n");
}

/* One foreground owner serves only the existing CCCI FS protocol. Keep
 * the command lock until the final readback. No radio client, daemon,
 * AT command, status ping or network setup is started here.
 */
static int probe_ccif(void)
{
	struct sigaction sa = { .sa_handler = stop_fsd };
	struct rlimit zero = { 0, 0 };
	struct bl_fs fs = BL_FS_INIT;
	char buf[1024] = {}, final[1024] = {};
	const char *step = "prepare";
	unsigned long generation = 0;
	bool only = false, hs2 = false, released = false;
	int ret, stop, status;
	int64_t start, now;

	sigemptyset(&sa.sa_mask);
	if (setrlimit(RLIMIT_CORE, &zero) || prctl(PR_SET_DUMPABLE, 0) ||
	    sigaction(SIGHUP, &sa, NULL) || sigaction(SIGINT, &sa, NULL) ||
	    sigaction(SIGTERM, &sa, NULL) || sigaction(SIGQUIT, &sa, NULL) ||
	    signal(SIGPIPE, SIG_IGN) == SIG_ERR)
		return -errno;
	ret = snapshot(buf, sizeof(buf));
	if (ret)
		return ret;
	if (stopping || !probe_off(buf) || strncmp(buf, "lk=verified lk_error=0 ",
						    sizeof("lk=verified lk_error=0 ") - 1))
		return -EBUSY;
	ret = control("prepare-ccif-once");
	if (ret)
		return ret; /* No stop of an unrelated owner. */

	step = "index";
	ret = stopping ? -EINTR : bl_fs_start_nvdata(&fs);
	if (ret)
		goto stop;
	if (!fs.nv_indexed || fs.nv_fetched || fs.fd < 0) {
		ret = -EPROTO;
		goto stop;
	}
	step = "start";
	ret = stopping ? -EINTR : control("start-ccif-once");
	if (ret)
		goto stop;
	start = session_now();
	step = "handshake";
	for (;;) {
		now = session_now();
		if (stopping || start < 0 || now < start || now - start >= 65000) {
			ret = stopping ? -EINTR : start < 0 || now < start ? -EIO : -ETIMEDOUT;
			break;
		}
		ret = snapshot(buf, sizeof(buf));
		if (ret)
			break;
		/* The kernel owner may have been busy preparing a reply.
		 * A late snapshot must not turn a timeout into success. */
		now = session_now();
		if (stopping || now < start || now - start >= 65000) {
			ret = stopping ? -EINTR : now < start ? -EIO : -ETIMEDOUT;
			break;
		}
		if (!strstr(buf, " ccif_probe=1 ") || !strstr(buf, " ccif_only=1\n") ||
		    !strstr(buf, " prepared=1 fs=1 ") || !strstr(buf, " grant=1 ")) {
			ret = -ENOLINK;
			break;
		}
		if (strstr(buf, " stage=ready ")) {
			ret = md_ready_identity(buf, &generation, &only);
			if (!ret && (!only || !generation))
				ret = -EPROTO;
			if (!ret) {
				hs2 = true;
				step = "ready";
			}
			break;
		}
		ret = bl_fs_read(&fs, 100);
		if (ret < 0) {
			step = "service";
			break;
		}
	}
stop:
	/* This command targets the task that obtained prepare-ccif-once.
	 * If the kernel already stopped after an HS failure, preserve the
	 * failure point and do not stop a new generation on its behalf.
	 */
	stop = control("stop-ccif-once");
	bl_fs_stop(&fs);
	status = snapshot(final, sizeof(final));
	if (!status && strstr(final, " stage=stopped ") && probe_off(final)) {
		released = true;
		if (stop == -ESTALE && ret)
			stop = 0;
		if (!ret && !strstr(final, " failed_at=none error=0 cleanup=0 "))
			ret = -EIO;
	}
	if (!ret && stopping)
		ret = -EINTR;
	if (!ret && (!hs2 || !released || status || stop))
		ret = stop ?: status ?: -EIO;
	/* No console output can delay release of the test session. */
	printf("ccif_test=%s step=%s hs2=%u result=%d stop=%d released=%u "
	       "nv_indexed=%u nv_fetched=%u nv_step=%s nv_detail=%s nv_error=%d "
	       "requests=%llu replies=%llu missing=%llu denied=%llu unsupported=%llu "
	       "nv_write_ops=%llu protect_ops=%llu protect_write_ops=%llu "
	       "first_failed_op=%u first_failed_result=%d\n",
	       ret ? "failed" : "ok", step, hs2 ? 1U : 0U, ret, stop,
	       released ? 1U : 0U, fs.nv_indexed, fs.nv_fetched,
	       fs.nv.step[0] ? fs.nv.step : "none",
	       fs.nv.detail[0] ? fs.nv.detail : "none", fs.nv.error,
	       (unsigned long long)fs.requests, (unsigned long long)fs.responses,
	       (unsigned long long)fs.missing, (unsigned long long)fs.denied,
	       (unsigned long long)fs.unsupported, (unsigned long long)fs.nv_write_ops,
	       (unsigned long long)fs.protect_ops, (unsigned long long)fs.protect_write_ops,
	       fs.first_failed_op, fs.first_failed_result);
	return ret;
}

/* Check the build receipt and readable rules before the prompt. Do not
 * hold the process lock (or any kernel grant) while a person is typing.
 * prepare-eea and start-eea perform their own fresh verification.
 */
static int confirm_eea(void)
{
	char answer[16] = {};
	struct stat in, err;
	int ret;

	if (!isatty(0) || !isatty(2) || fstat(0, &in) || fstat(2, &err) ||
	    in.st_rdev != err.st_rdev || tcgetpgrp(0) != getpgrp())
		return -ENOTTY;
	ret = control("check-eea");
	if (ret)
		return ret;
	fputs("Manual EEA V09 / slot A only. All visible permissions match.\n"
	      "The live LK and BL31 and their private lock flags cannot be attested.\n"
	      "Proceed only if the original slot A firmware is unchanged.\n", stderr);
	ret = read_line_private(answer, sizeof(answer), "Type EEA-A to trust this boot:", false);
	if (!ret && strcmp(answer, "EEA-A"))
		ret = -ECANCELED;
	wipe(answer, sizeof(answer));
	return ret;
}

static int claim(const char *root, int lock, bool ccif_only, bool eea)
{
	int pipefd[2], ret;
	int64_t deadline;
	pid_t child;
	char buf[1024];

	if ((eea && (ccif_only || root)) || (root && strncmp(root, "/run/", 5)))
		return -EINVAL;
	if (pipe2(pipefd, O_CLOEXEC))
		return -errno;
	ret = control(eea ? "prepare-eea" : ccif_only ? "prepare-ccif" : "prepare");
	if (ret)
		goto close_pipe;
	child = fork();
	if (child < 0) {
		ret = -errno;
		control("stop");
		goto close_pipe;
	}
	if (!child) {
		close(pipefd[0]);
		close(lock);
		_exit(fsd(pipefd[1], root));
	}
	close(pipefd[1]);
	ret = wait_ready(pipefd[0]);
	close(pipefd[0]);
	if (!ret)
		ret = control(eea ? "start-eea" : "start");
	deadline = monotonic_us() + 65000000;
	while (!ret) {
		ret = snapshot(buf, sizeof(buf));
		if (ret)
			break;
		if (strstr(buf, " stage=ready ")) {
			unsigned long generation = 0;
			bool only = false;

			ret = md_ready_identity(buf, &generation, &only);
			if (!ret && (only != ccif_only ||
				     (!only && !strstr(buf, eea ? " dma_mode=eea " :
							" dma_mode=strict "))))
				ret = -ESTALE;
			if (!ret)
				return 0;
			break;
		}
		if (strstr(buf, " prepared=0 ") || !strstr(buf, " fs=1 ")) {
			ret = -ENOLINK;
			break;
		}
		if (monotonic_us() >= deadline) {
			ret = -ETIMEDOUT;
			break;
		}
		usleep(100000);
	}
	/* The only signal target is our own still-unreaped child. */
	if (!waitpid(child, NULL, WNOHANG))
		kill(child, SIGTERM);
	control("stop");
	return ret;
close_pipe:
	close(pipefd[0]);
	close(pipefd[1]);
	return ret;
}

int modem_command(int argc, char **argv)
{
	char buf[1024];
	int lock, ret = 0, rc;

	if (geteuid() || getuid())
		return 2;
	if (argc == 3 && !strcmp(argv[2], "power-status")) {
		ret = read_status(true, buf, sizeof(buf));
		if (ret)
			fprintf(stderr, "MD1 power status unavailable (%d)\n", ret);
		else
			fputs(buf, stdout);
		return ret ? 1 : 0;
	}
	if (argc == 2 || (argc == 3 && !strcmp(argv[2], "status")))
		goto status;
	if (ensure_standard_fds())
		return 1;
	if (argc == 3 && !strcmp(argv[2], "start-eea-nvdata")) {
		ret = confirm_eea();
		if (ret)
			goto status;
	}
	lock = open(MD_LOCK, O_CLOEXEC | O_RDWR | O_CREAT | O_NOFOLLOW, 0600);
	if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB)) {
		if (lock >= 0)
			close(lock);
		fputs("Another MD1 operation is in progress or /run is unavailable\n", stderr);
		return 1;
	}
	if (argc == 4 && !strcmp(argv[2], "start"))
		ret = claim(argv[3], lock, false, false);
	else if (argc == 4 && !strcmp(argv[2], "start-ccif"))
		ret = claim(argv[3], lock, true, false);
	else if (argc == 3 && !strcmp(argv[2], "start-nvdata"))
		ret = claim(NULL, lock, false, false);
	else if (argc == 3 && !strcmp(argv[2], "check-eea"))
		ret = control("check-eea");
	else if (argc == 3 && !strcmp(argv[2], "start-eea-nvdata"))
		ret = claim(NULL, lock, false, true);
	else if (argc == 3 && !strcmp(argv[2], "start-ccif-nvdata"))
		ret = claim(NULL, lock, true, false);
	else if (argc == 3 && !strcmp(argv[2], "check-nvdata"))
		ret = check_nvdata();
	else if (argc == 3 && !strcmp(argv[2], "check-ccif"))
		ret = probe_ccif();
	else if (argc == 3 && !strcmp(argv[2], "check-dma"))
		ret = control("check-dma");
	else if (argc == 3 && !strcmp(argv[2], "ping"))
		ret = control("ping");
	else if (argc == 3 && !strcmp(argv[2], "stop"))
		ret = control("stop");
	else {
		fputs("phone modem [status|power-status|check-dma|check-eea|check-nvdata|check-ccif|start-nvdata|start-eea-nvdata|start-ccif-nvdata|ping|stop]\n"
		      "phone modem {start|start-ccif} /run/<private-root>\n", stderr);
		close(lock);
		return 2;
	}
	close(lock);
status:
	rc = snapshot(buf, sizeof(buf));
	if (!rc)
		fputs(buf, stdout);
	if (!rc && argc == 3 && !strcmp(argv[2], "check-dma") &&
	    strstr(buf, " dma_check=emi-swlock-shape dma_error=-95 "))
		fputs("MD1: readable permissions match. Firmware lock confirmation "
		      "is unavailable. IP DMA remains disabled.\n", stderr);
	if (!ret)
		ret = rc;
	if (ret)
		fprintf(stderr, "MD1 command failed (%d)\n", ret);
	return ret ? 1 : 0;
}
