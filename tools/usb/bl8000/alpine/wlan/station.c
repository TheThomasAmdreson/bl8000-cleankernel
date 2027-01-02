// SPDX-License-Identifier: GPL-2.0-only
/* One explicit BL8000 station, AP or Wi-Fi Direct session. Child programs
 * are the supplied iw, wpa_supplicant, wpa_cli and BusyBox udhcpc.
 * No shell commands, saved profiles, peer logs or PID files.
 */
#define _GNU_SOURCE
#include "wlan.h"
#include "lan/lan.h"
#include "roles/guard.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define IW "/usr/sbin/iw"
#define WPA "/sbin/wpa_supplicant"
#define CLI "/sbin/wpa_cli"
#define DHCP "/sbin/udhcpc"
#define WL_EVENTS WL_DIR "/events"
#define WMT "/sys/kernel/bl8000_wifi/state"
#define TIMEOUT_CONTROL 12000
#define TIMEOUT_START 60000

struct profile {
	char ssid[33], secret[64];
};

struct owner {
	struct wl_link link;
	struct wl_report report;
	struct wlan_lan lan;
	struct wl_direct direct;
	unsigned int recoveries, resumes, attempt;
	int listener, control, monitor, launcher, stopping;
	pid_t supplicant, dhcp;
	int64_t expires, timeout, started, joining, leasing, online;
	bool quit, announced, bound, watching;
};

static const struct sockaddr_un endpoint = {
	.sun_family = AF_UNIX, .sun_path = WL_SOCK,
};

static volatile sig_atomic_t cancelled;

void wl_wipe(void *p, size_t len)
{
	volatile unsigned char *b = p;

	while (len--)
		*b++ = 0;
}

static int64_t clock_ms(void)
{
	struct timespec t;

	if (clock_gettime(CLOCK_BOOTTIME, &t))
		return -1;
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int wait_in(int fd, int ms)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	int ret = poll(&p, 1, ms);

	if (ret < 0)
		return -errno;
	if (!ret)
		return -ETIMEDOUT;
	return p.revents & POLLIN ? 0 : -EPIPE;
}

static void stop_signal(int sig)
{
	(void)sig;
	cancelled = 1;
}

static int private_process(void)
{
	struct rlimit core = { 0, 0 };

	if (getuid() || geteuid())
		return -EPERM;
	if (setrlimit(RLIMIT_CORE, &core) || prctl(PR_SET_DUMPABLE, 0))
		return -errno;
	return 0;
}

static int trusted_dir(const char *path, bool make)
{
	struct stat st;
	struct statfs fs;

	if (make && mkdir(path, 0700) && errno != EEXIST)
		return -errno;
	if (lstat(path, &st) || !S_ISDIR(st.st_mode) || st.st_uid ||
	    (st.st_mode & (make ? 0077 : 0022)) || statfs(path, &fs) ||
	    (unsigned long)fs.f_type != 0x01021994UL)
		return -EPERM;
	return 0;
}

static int gate(const char *path)
{
	struct stat st;
	int ret, fd;

	if (getuid() || geteuid() || trusted_dir("/run/bl8000", false))
		return -EPERM;
	fd = open(path, O_RDWR | O_NONBLOCK | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid ||
	    st.st_nlink != 1 || (st.st_mode & 0077)) {
		close(fd);
		return -EPERM;
	}
	if (flock(fd, LOCK_EX | LOCK_NB)) {
		ret = -errno;
		close(fd);
		return ret == -EWOULDBLOCK ? -EBUSY : ret;
	}
	return fd;
}

static int read_file(const char *path, char *buf, size_t size)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	ssize_t n;
	int ret;

	if (fd < 0)
		return -errno;
	n = read(fd, buf, size);
	ret = n < 0 ? -errno : 0;
	close(fd);
	if (ret)
		return ret;
	if (!n || (size_t)n == size)
		return -EMSGSIZE;
	buf[n] = 0;
	return (int)n;
}

static bool name_ok(const char *name)
{
	return !strncmp(name, "wlan", 4) && name[4] && strlen(name) <= 8 &&
	       strspn(name + 4, "0123456789") == strlen(name + 4);
}

static int netfile(const char *name, const char *field, char *buf, size_t cap)
{
	char path[128];
	int n;

	if (!name_ok(name))
		return -EINVAL;
	n = snprintf(path, sizeof(path), "/sys/class/net/%s/%s", name, field);
	if (n <= 0 || (size_t)n >= sizeof(path))
		return -ENAMETOOLONG;
	return read_file(path, buf, cap);
}

static int index_of(const char *name)
{
	char buf[32], *end;
	int n = netfile(name, "ifindex", buf, sizeof(buf));
	long v;

	if (n < 0)
		return n;
	errno = 0;
	v = strtol(buf, &end, 10);
	if (errno || v < 1 || v > INT_MAX || end != buf + n - 1 || *end != '\n')
		return -EPROTO;
	return (int)v;
}

static bool link_name(const char *name, const char *field, const char *required)
{
	char path[128], dest[512], *base;
	int n = snprintf(path, sizeof(path), "/sys/class/net/%s/device/%s", name, field);
	ssize_t len;

	if (n <= 0 || (size_t)n >= sizeof(path))
		return false;
	len = readlink(path, dest, sizeof(dest));
	if (len <= 0 || (size_t)len == sizeof(dest))
		return false;
	dest[len] = 0;
	base = strrchr(dest, '/');
	return base && !strcmp(base + 1, required);
}

int wl_identify(const char *name, int index)
{
	static const char compat[] = "mediatek,wifi";
	char value[64];
	int n;

	if (!name_ok(name) || index < 1 || index_of(name) != index ||
	    !link_name(name, "of_node", "wifi@18000000") ||
	    !link_name(name, "driver", "wlan"))
		return -ESTALE;
	n = netfile(name, "device/of_node/compatible", value, sizeof(value));
	if (n != (int)sizeof(compat) || memcmp(value, compat, sizeof(compat)) ||
	    index_of(name) != index)
		return -EXDEV;
	return 0;
}

static int check_board(struct owner *o, bool first)
{
	char text[1024], step[24], nv_step[24], cal_path[8], cal_tail[8];
	unsigned int recoveries, resumes, stage, parked;
	unsigned int attempt, first_driver;
	int first_error, nv_error;
	int error, cleanup, reset, driver, end = 0;
	int n = read_file(WMT, text, sizeof(text));

	if (n < 0)
		return n;
	/* Only live ownership authorizes the link. The first failure is
	 * diagnostic history and can outlive a successful reset within
	 * this attempt. A fresh start invalidates the old session even
	 * if the same interface index and reset counters are reused.
	 */
	if (sscanf(text, "state=on bound=1 driver=1 registered=1 grant=1 power=1 "
		   "stage=%u driver_error=%d error=%d cleanup=%d reset=%d "
		   "recoveries=%u parked=%u resumes=%u attempt=%u "
		   "first_step=%23[a-z0-9_] first_error=%d first_driver=%u "
		   "nv_step=%23[a-z0-9_] nv_error=%d cal_mode=start cal_check=ok "
		   "cal_detail=ok cal_path=%7[a-z] cal_tail=%7[a-z]%n", &stage, &driver,
		   &error, &cleanup, &reset, &recoveries, &parked, &resumes,
		   &attempt, step, &first_error, &first_driver, nv_step,
		   &nv_error, cal_path, cal_tail, &end) != 16 ||
	    end != n - 1 || text[end] != '\n' || driver || error || cleanup ||
	    !(((!strcmp(cal_path, "plain") || !strcmp(cal_path, "range")) &&
	       !strcmp(cal_tail, "none")) ||
	      ((!strcmp(cal_path, "tail") || !strcmp(cal_path, "both")) &&
	       (!strcmp(cal_tail, "marker") || !strcmp(cal_tail, "records")))) ||
	    parked || reset == -EINPROGRESS || !attempt ||
	    first_error > 0 || nv_error || strcmp(nv_step, "none") ||
	    (!first_error && (first_driver || strcmp(step, "none"))) ||
	    (first_error && !strcmp(step, "none")))
		return -ENETDOWN;
	if (first) {
		o->recoveries = recoveries;
		o->resumes = resumes;
		o->attempt = attempt;
	} else if (attempt != o->attempt || recoveries != o->recoveries ||
		   resumes != o->resumes) {
		return -ESTALE;
	}
	return wl_identify(o->link.name, o->link.ifindex);
}

static int discover(struct owner *o)
{
	struct dirent *entry;
	DIR *dir = opendir("/sys/class/net");
	int ret = 0;

	if (!dir)
		return -errno;
	for (;;) {
		int index;

		errno = 0;
		entry = readdir(dir);
		if (!entry) {
			ret = -errno;
			break;
		}
		if (!name_ok(entry->d_name))
			continue;
		index = index_of(entry->d_name);
		if (wl_identify(entry->d_name, index))
			continue;
		if (o->link.ifindex) {
			ret = -EEXIST;
			break;
		}
		memcpy(o->link.name, entry->d_name, strlen(entry->d_name) + 1);
		o->link.ifindex = index;
	}
	closedir(dir);
	if (ret || !o->link.ifindex)
		return ret ? ret : -ENODEV;
	return check_board(o, true);
}

static int peer(int fd, pid_t *pid)
{
	struct ucred who = {};
	socklen_t n = sizeof(who);

	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &who, &n))
		return -errno;
	if (n != sizeof(who) || who.uid || who.pid <= 1)
		return -EPERM;
	if (pid)
		*pid = who.pid;
	return 0;
}

static int receive_report(int fd, struct wl_report *r, int timeout)
{
	int ret = wait_in(fd, timeout);

	if (ret)
		return ret;
	if (recv(fd, r, sizeof(*r), MSG_TRUNC) != (ssize_t)sizeof(*r) ||
	    r->magic != WL_MAGIC || (unsigned int)r->phase > WL_FAULT ||
	    (unsigned int)r->mode >= WL_MODE_COUNT ||
	    (unsigned int)r->role.kind >= WL_ROLE_COUNT)
		return -EPROTO;
	return 0;
}

int wl_call(const struct wl_request *q, struct wl_report *r, int timeout)
{
	int fd, ret;

	if (getuid() || geteuid() || trusted_dir("/run/bl8000", false))
		return -EPERM;
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -errno;
	ret = connect(fd, (const struct sockaddr *)&endpoint, sizeof(endpoint)) ?
		-errno : peer(fd, NULL);
	if (!ret && send(fd, q, sizeof(*q), MSG_NOSIGNAL) != (ssize_t)sizeof(*q))
		ret = -EPIPE;
	if (!ret)
		ret = receive_report(fd, r, timeout);
	close(fd);
	return ret;
}

static int listen_local(void)
{
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	int ret;

	if (fd < 0)
		return -errno;
	if (bind(fd, (const struct sockaddr *)&endpoint, sizeof(endpoint))) {
		ret = -errno;
		close(fd);
		return ret;
	}
	if (chmod(WL_SOCK, 0600) || listen(fd, 4)) {
		ret = -errno;
		unlink(WL_SOCK);
		close(fd);
		return ret;
	}
	return fd;
}

static unsigned int duration_ms(int64_t start, int64_t end)
{
	if (start <= 0 || end < start)
		return 0;
	return end - start > UINT_MAX ? UINT_MAX : (unsigned int)(end - start);
}

/* Take a second snapshot before cleanup mutates the live link and children.
 * Never sample after teardown for an attempt that reached WL_FAULT.
 */
static void snapshot(struct owner *o, struct wl_progress *p)
{
	int64_t now = clock_ms();

	p->attempt = o->attempt;
	p->phase = o->report.phase;
	p->elapsed_ms = duration_ms(o->started, now);
	p->setup_ms = duration_ms(o->started, o->joining ? o->joining : now);
	p->join_ms = duration_ms(o->joining, o->leasing ? o->leasing : now);
	p->dhcp_ms = duration_ms(o->leasing, o->online ? o->online : now);
	p->raised = o->link.raised;
	p->associated = o->report.associated;
	p->dhcp = o->leasing > 0;
	p->address = o->link.address;
}

static int send_report(struct owner *o, int fd)
{
	struct wl_report r = o->report;

	if (r.phase >= WL_STARTING && r.phase <= WL_ONLINE)
		snapshot(o, &r.progress);
	r.magic = WL_MAGIC;
	r.user_up = o->link.raised;
	r.dhcp = o->dhcp > 0 || o->lan.ready;
	r.role.server = o->lan.ready;
	if (o->lan.ready)
		r.role.leases = wlan_lan_leases(&o->lan);
	r.address = o->link.address;
	r.routes = o->link.routes;
	r.dns = o->link.dns.owned;
	r.existing = o->link.dns.existing;
	return fd >= 0 && send(fd, &r, sizeof(r), MSG_NOSIGNAL) == (ssize_t)sizeof(r) ?
		0 : -EPIPE;
}

static int detach_io(void)
{
	int i, fd = open("/dev/null", O_RDWR | O_CLOEXEC | O_NOFOLLOW);

	if (fd < 0)
		return -errno;
	for (i = 0; i < 3; i++) {
		if (dup2(fd, i) < 0)
			return -errno;
	}
	if (fd > 2)
		close(fd);
	return 0;
}

static int spawn(pid_t *out, char *const args[], int output)
{
	char *const env[] = { "PATH=/sbin:/bin:/usr/sbin:/usr/bin", "HOME=/",
			     "LC_ALL=C", "TMPDIR=" WL_DIR, NULL };
	pid_t parent = getpid(), pid;

	if (*out)
		return -EBUSY;
	pid = fork();
	if (pid < 0)
		return -errno;
	if (!pid) {
		if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
			_exit(126);
		signal(SIGTERM, SIG_DFL);
		signal(SIGINT, SIG_DFL);
		signal(SIGHUP, SIG_DFL);
		if (output >= 0 && dup2(output, STDOUT_FILENO) < 0)
			_exit(126);
		execve(args[0], args, env);
		_exit(127);
	}
	*out = pid;
	return 0;
}

/* Unreaped direct children only. Never trust a file containing a PID. */
static int child_state(pid_t *pid)
{
	int status = 0;
	pid_t got;

	if (*pid <= 1)
		return -ECHILD;
	do {
		got = waitpid(*pid, &status, WNOHANG);
	} while (got < 0 && errno == EINTR);
	if (!got)
		return 1;
	*pid = 0;
	if (got < 0)
		return -errno;
	return WIFEXITED(status) && !WEXITSTATUS(status) ? 0 : -EIO;
}

static int terminate(pid_t *pid)
{
	int i;

	if (child_state(pid) != 1)
		return 0;
	if (kill(*pid, SIGTERM) && errno != ESRCH)
		return -errno;
	for (i = 0; i < 60; i++) {
		if (child_state(pid) != 1)
			return 0;
		if (i == 39 && kill(*pid, SIGKILL) && errno != ESRCH)
			return -errno;
		poll(NULL, 0, 25);
	}
	return -EBUSY;
}

static int tool(struct owner *o, bool ping)
{
	char *const iw[] = { IW, "dev", o->link.name, "info", NULL };
	char *const cli[] = { CLI, "-p", WL_CTRL, "-s", WL_DIR, "-i",
			      o->link.name, "ping", NULL };
	char text[4096], line[64];
	int fd[2], ret, i;
	pid_t pid = 0;
	ssize_t n;

	if (pipe2(fd, O_CLOEXEC | O_NONBLOCK))
		return -errno;
	ret = spawn(&pid, ping ? cli : iw, fd[1]);
	close(fd[1]);
	if (ret)
		goto out;
	for (i = 0; i < 80 && !cancelled; i++) {
		ret = child_state(&pid);
		if (ret != 1)
			break;
		poll(NULL, 0, 20);
	}
	if (pid) {
		terminate(&pid);
		ret = -ETIMEDOUT;
	}
	if (ret)
		goto out;
	n = read(fd[0], text, sizeof(text));
	if (n <= 0 || (size_t)n >= sizeof(text) || memchr(text, 0, (size_t)n)) {
		ret = -EPROTO;
		goto out;
	}
	text[n] = 0;
	if (ping) {
		if (strcmp(text, "PONG\n"))
			ret = -EPROTO;
	} else {
		snprintf(line, sizeof(line), "\tifindex %d\n", o->link.ifindex);
		if (!strstr(text, line) || !strstr(text, "\ttype managed\n"))
			ret = -EXDEV;
	}
out:
	wl_wipe(text, sizeof(text));
	close(fd[0]);
	return ret;
}

static int control_open(struct owner *o, bool monitor)
{
	struct sockaddr_un local = { .sun_family = AF_UNIX };
	const char *path = monitor ? WL_EVENTS : WL_CLI;
	int *fd = monitor ? &o->monitor : &o->control;
	struct sockaddr_un remote = { .sun_family = AF_UNIX };
	int on = 1, i, n;

	if (strlen(path) >= sizeof(local.sun_path))
		return -ENAMETOOLONG;
	memcpy(local.sun_path, path, strlen(path) + 1);
	n = snprintf(remote.sun_path, sizeof(remote.sun_path), "%s/%s",
		     WL_CTRL, o->link.name);
	if (n <= 0 || (size_t)n >= sizeof(remote.sun_path))
		return -ENAMETOOLONG;
	*fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (*fd < 0)
		return -errno;
	if (setsockopt(*fd, SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) ||
	    bind(*fd, (struct sockaddr *)&local, sizeof(local)))
		return -errno;
	if (monitor)
		o->watching = true;
	else
		o->bound = true;
	for (i = 0; i < 80 && !cancelled; ++i) {
		if (child_state(&o->supplicant) != 1)
			return -EPIPE;
		if (!connect(*fd, (struct sockaddr *)&remote, sizeof(remote)))
			return 0;
		if (monitor || (errno != ENOENT && errno != ECONNREFUSED))
			return -errno;
		poll(NULL, 0, 50);
	}
	return -ETIMEDOUT;
}

static int control_receive(struct owner *o, int fd, char *answer, size_t cap)
{
	union { struct cmsghdr align; char data[CMSG_SPACE(sizeof(struct ucred))]; } ctl;
	struct iovec iov = { .iov_base = answer, .iov_len = cap };
	struct msghdr m = {
		.msg_iov = &iov, .msg_iovlen = 1,
		.msg_control = ctl.data, .msg_controllen = sizeof(ctl.data),
	};
	struct cmsghdr *cm;
	struct ucred cred;
	ssize_t n;

	if (o->supplicant <= 1)
		return -EPIPE;
	n = recvmsg(fd, &m, 0);
	if (n < 0)
		return -errno;
	if (n <= 0 || (size_t)n >= cap || (m.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
	    memchr(answer, 0, (size_t)n))
		return -EPROTO;
	cm = CMSG_FIRSTHDR(&m);
	if (!cm || cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_CREDENTIALS ||
	    cm->cmsg_len != CMSG_LEN(sizeof(cred)))
		return -EPERM;
	memcpy(&cred, CMSG_DATA(cm), sizeof(cred));
	if (cred.uid || cred.pid != o->supplicant)
		return -EPERM;
	answer[n] = 0;
	return 0;
}

static int request(struct owner *o, int fd, const char *cmd, char *answer, size_t cap)
{
	size_t len = strlen(cmd);
	ssize_t n;
	int ret;

	if (o->supplicant <= 1)
		return -EPIPE;
	n = send(fd, cmd, len, MSG_NOSIGNAL);
	if (n != (ssize_t)len)
		return n < 0 ? -errno : -EIO;
	ret = wait_in(fd, 1600);
	return ret ? ret : control_receive(o, fd, answer, cap);
}

static int exchange(struct owner *o, const char *cmd, char *answer, size_t cap)
{
	return request(o, o->control, cmd, answer, cap);
}

static void monitor_close(struct owner *o)
{
	if (o->monitor >= 0) {
		close(o->monitor);
		o->monitor = -1;
	}
	if (o->watching) {
		unlink(WL_EVENTS);
		o->watching = false;
	}
}

/* ATTACH has a separate credential-checked datagram endpoint. Optional
 * for ordinary STA/AP diagnostics, mandatory for Direct peer validation.
 */
static void monitor_open(struct owner *o)
{
	char reply[16];
	int ret = control_open(o, true);

	if (!ret)
		ret = request(o, o->monitor, "ATTACH", reply, sizeof(reply));
	if (!ret && strcmp(reply, "OK\n"))
		ret = -EPROTO;
	wl_wipe(reply, sizeof(reply));
	if (ret)
		monitor_close(o);
	o->report.progress.monitor = ret ? ret : 1;
}

static void monitor_read(struct owner *o)
{
	char message[4096];
	int i, ret;

	if (o->monitor < 0)
		return;
	for (i = 0; i < 16; ++i) {
		ret = control_receive(o, o->monitor, message, sizeof(message));
		if (!ret)
			wl_progress_event(&o->report.progress, message);
		if (!ret && !o->direct.error)
			o->direct.error = role_event(&o->direct, &o->report.role, message);
		wl_wipe(message, sizeof(message));
		if (ret == -EAGAIN || ret == -EINTR)
			break;
		if (ret) {
			o->report.progress.monitor = ret;
			monitor_close(o);
			break;
		}
	}
}

static int expect(struct owner *o, const char *cmd, const char *expected)
{
	char line[64];
	int ret = exchange(o, cmd, line, sizeof(line));

	if (!ret && strcmp(line, expected))
		ret = -EPROTO;
	wl_wipe(line, sizeof(line));
	return ret;
}

static int serve_one(struct owner *o);

static int admission(struct owner *o)
{
	struct pollfd p[] = {
		{ .fd = o->listener, .events = POLLIN },
		{ .fd = o->launcher, .events = POLLIN },
	};
	int ret = poll(p, 2, 0);

	if (ret < 0)
		return -errno;
	if (cancelled || o->quit || p[1].revents)
		return -ECANCELED;
	if (p[0].revents && serve_one(o))
		return -EIO;
	if (cancelled || o->quit)
		return -ECANCELED;
	return check_board(o, false);
}

#include "roles/roles.inc"

static int configure(struct owner *o, struct profile *p)
{
	char *const argv[] = { WPA, "-qqq", "-Dnl80211", "-i", o->link.name,
			       "-C", WL_CTRL, NULL };
	static const char hex[] = "0123456789abcdef";
	char cmd[160] = "SET_NETWORK 0 ssid ";
	size_t i, n = strlen(cmd);
	int ret;

	o->report.progress.step = WL_STEP_SPAWN;
	ret = spawn(&o->supplicant, argv, -1);
	if (!ret) {
		o->report.progress.step = WL_STEP_CONTROL;
		ret = control_open(o, false);
	}
	if (!ret) {
		o->report.progress.step = WL_STEP_CLI;
		ret = tool(o, true);
	}
	/* A credential must go only to our own live process. Authenticate
	 * the connected datagram endpoint before sending the profile.
	 */
	if (!ret) {
		o->report.progress.step = WL_STEP_PING;
		ret = expect(o, "PING", "PONG\n");
	}
	if (!ret) {
		o->report.progress.step = WL_STEP_PROFILE;
		ret = expect(o, "STA_AUTOCONNECT 0", "OK\n");
	}
	if (!ret && role_direct(o->report.role.kind))
		return role_pair(o);
	if (!ret)
		ret = expect(o, "ADD_NETWORK", "0\n");
	for (i = 0; p->ssid[i]; i++) {
		unsigned char c = (unsigned char)p->ssid[i];

		cmd[n++] = hex[c >> 4];
		cmd[n++] = hex[c & 15];
	}
	cmd[n] = 0;
	if (!ret)
		ret = expect(o, cmd, "OK\n");
	if (!ret)
		ret = o->report.role.kind == WL_AP ? role_ap_profile(o) :
		      expect(o, "SET_NETWORK 0 scan_ssid 1", "OK\n");
	if (!ret)
		ret = expect(o, "SET_NETWORK 0 proto RSN", "OK\n");
	if (!ret)
		ret = expect(o, "SET_NETWORK 0 pairwise CCMP", "OK\n");
	/* The operator selects a single group suite. No mixed list or
	 * implicit retry: ordinary WPA2 and SAE always require CCMP.
	 */
	if (!ret)
		ret = expect(o, o->report.mode == WL_MODE_WPA2_GROUP_TKIP ?
			     "SET_NETWORK 0 group TKIP" : "SET_NETWORK 0 group CCMP", "OK\n");
	if (!ret)
		ret = expect(o, o->report.mode == WL_MODE_WPA3 ? "SET_NETWORK 0 key_mgmt SAE" :
			     "SET_NETWORK 0 key_mgmt WPA-PSK", "OK\n");
	/* A station can receive IGTK. AP transmission of BIP requires a
	 * separate default-management-key path. Keep 2.11's WPA2 AP default.
	 */
	if (!ret && o->report.role.kind == WL_STATION)
		ret = expect(o, o->report.mode == WL_MODE_WPA3 ? "SET_NETWORK 0 ieee80211w 2" :
			     "SET_NETWORK 0 ieee80211w 1", "OK\n");
	/* The shared 8..63-byte passphrase form is supported by PSK and
	 * SAE. This is one private datagram, not a shell/config file.
	 */
	if (!ret) {
		int wrote = snprintf(cmd, sizeof(cmd), "SET_NETWORK 0 psk \"%s\"", p->secret);

		if (wrote < 0 || (size_t)wrote >= sizeof(cmd))
			ret = -EOVERFLOW;
		else
			ret = expect(o, cmd, "OK\n");
	}
	wl_wipe(cmd, sizeof(cmd));
	wl_wipe(p, sizeof(*p));
	if (!ret && o->report.role.kind == WL_AP) {
		ret = admission(o);
		if (!ret)
			ret = wlan_lan_prepare(&o->lan, &o->link, o->report.internet);
	}
	if (!ret) {
		monitor_open(o);
		o->report.progress.step = WL_STEP_BOARD;
		ret = admission(o);
	}
	if (!ret) {
		o->report.progress.step = WL_STEP_SELECT;
		ret = expect(o, "SELECT_NETWORK 0", "OK\n");
		o->report.progress.selected = !ret;
	}
	return cancelled ? -ECANCELED : ret;
}

/* Consume only the state, network number and negotiated protocol.
 * Never print or keep the supplicant's output.
 */
static int associated(struct owner *o)
{
	struct wl_progress *p = &o->report.progress;
	char reply[8192], carrier[8];
	int ret;

	p->step = WL_STEP_STATUS;
	ret = exchange(o, "STATUS", reply, sizeof(reply));
	if (!ret)
		ret = o->report.role.kind == WL_STATION ?
		      wl_progress_status(p, reply, o->report.mode) :
		      role_checked(o, reply, sizeof(reply));
	wl_wipe(reply, sizeof(reply));
	if (ret != 1)
		return ret;
	p->step = WL_STEP_CARRIER;
	ret = netfile(o->link.name, "carrier", carrier, sizeof(carrier));
	if (ret < 0)
		return ret;
	if (ret != 2 || (strcmp(carrier, "1\n") && strcmp(carrier, "0\n")))
		return -EPROTO;
	if (carrier[0] != '1')
		return 0;
	if (o->report.role.kind == WL_DIRECT_CLIENT || o->report.role.kind == WL_DIRECT_JOIN)
		o->report.role.authorized = true;
	p->carrier = true;
	return 1;
}

static int start_dhcp(struct owner *o)
{
	/* -f: foreground, -n: stop on initial failure. Never use the
	 * distribution hook. No hostname, default route or DNS changes
	 * are delegated to BusyBox.
	 */
	char *const args[] = { DHCP, "-f", "-n", "-t", "4", "-T", "3",
			       "-i", o->link.name, "-s", WL_HOOK, NULL };

	int ret;

	o->report.progress.step = WL_STEP_DHCP_START;
	o->report.phase = WL_DHCP;
	o->report.associated = true;
	ret = spawn(&o->dhcp, args, -1);
	if (!ret) {
		o->leasing = clock_ms();
		o->timeout = o->leasing + 18000;
		o->report.progress.step = WL_STEP_LEASE;
	}
	return ret;
}

static bool lease_peer(const struct owner *o, pid_t pid, const struct wl_request *q)
{
	struct stat client, phone;
	char path[64], text[4096], *line;
	long parent;
	int n;

	if (o->dhcp <= 1 || q->parent != o->dhcp ||
	    memcmp(q->name, o->link.name, sizeof(q->name)))
		return false;
	n = snprintf(path, sizeof(path), "/proc/%ld/exe", (long)pid);
	if (n < 1 || (size_t)n >= sizeof(path) || stat(path, &client) ||
	    stat("/sbin/phone", &phone) || client.st_dev != phone.st_dev ||
	    client.st_ino != phone.st_ino)
		return false;
	n = snprintf(path, sizeof(path), "/proc/%ld/status", (long)pid);
	if (n < 1 || (size_t)n >= sizeof(path) || read_file(path, text, sizeof(text)) < 0)
		return false;
	line = strstr(text, "\nPPid:");
	return line && sscanf(line, "\nPPid: %ld", &parent) == 1 &&
	       parent == (long)o->dhcp;
}

static int lease_event(struct owner *o, const struct wl_request *q)
{
	int ret;

	o->report.progress.step = WL_STEP_LEASE;
	o->report.progress.lease = q->op;
	if (q->op == WL_DECONFIG && !o->link.address && o->report.phase == WL_DHCP)
		return 0;
	if (q->op != WL_BOUND && q->op != WL_RENEW)
		return q->op == WL_INVALID ? -EINVAL : -EADDRNOTAVAIL;
	if (o->report.phase != WL_DHCP && o->report.phase != WL_ONLINE)
		return -ENOLINK;
	o->report.progress.step = WL_STEP_BOARD;
	ret = check_board(o, false);
	if (!ret) {
		ret = associated(o);
		if (ret != 1)
			return ret < 0 ? ret : -ENOLINK;
		o->report.progress.step = WL_STEP_APPLY;
		ret = wl_apply(&o->link, &q->offer);
	}
	if (!ret) {
		if (!o->online)
			o->online = clock_ms();
		o->expires = clock_ms() + (int64_t)q->offer.seconds * 1000;
		o->report.phase = WL_ONLINE;
		o->report.progress.step = WL_STEP_ONLINE;
	}
	return ret;
}

static int serve_one(struct owner *o)
{
	struct wl_request q;
	pid_t pid;
	int fd, ret = 0;

	fd = accept4(o->listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
	if (fd < 0)
		return errno == EAGAIN || errno == EINTR ? 0 : -errno;
	if (peer(fd, &pid) || wait_in(fd, 300) ||
	    recv(fd, &q, sizeof(q), MSG_TRUNC) != (ssize_t)sizeof(q) ||
	    q.magic != WL_MAGIC)
		goto out;
	if (q.op == WL_STOP) {
		o->quit = true;
		o->stopping = fd;
		return 0; /* Acknowledge only after both children and IP stop. */
	}
	if (q.op != WL_SHOW) {
		if (q.op < WL_DECONFIG || q.op > WL_INVALID || !lease_peer(o, pid, &q))
			goto out;
		ret = lease_event(o, &q);
		if (ret)
			o->report.error = ret;
	}
	send_report(o, fd);
out:
	wl_wipe(&q, sizeof(q));
	close(fd);
	return ret;
}

static int run_session(struct owner *o)
{
	bool server = role_server(o->report.role.kind);
	bool direct = role_direct(o->report.role.kind);
	int64_t next = 0;
	int ret;

	o->report.phase = WL_JOINING;
	o->joining = clock_ms();
	o->timeout = o->joining + (direct ? 60000 : 30000);
	while (!cancelled && !o->quit) {
		struct pollfd fds[] = {
			{ .fd = o->listener, .events = POLLIN },
			{ .fd = o->launcher, .events = POLLIN },
			{ .fd = o->monitor, .events = POLLIN },
			{ .fd = wlan_lan_fd(&o->lan), .events = POLLIN },
		};
		int64_t now = clock_ms();

		if (o->report.phase == WL_ONLINE)
			o->report.progress.step = WL_STEP_ONLINE;
		else if (o->report.phase == WL_DHCP)
			o->report.progress.step = WL_STEP_LEASE;
		else if (o->report.progress.last == WL_WPA_COMPLETED)
			o->report.progress.step = WL_STEP_CARRIER;
		else
			o->report.progress.step = WL_STEP_JOIN;

		if (now < 0)
			return -EIO;
		if (child_state(&o->supplicant) != 1 ||
		    (o->dhcp && child_state(&o->dhcp) != 1)) {
			o->report.progress.step = WL_STEP_CHILD;
			return -ECHILD;
		}
		if (direct && (o->monitor < 0 || o->direct.error))
			return o->direct.error ? o->direct.error : -EPIPE;
		if ((!server && o->report.phase == WL_ONLINE && now >= o->expires) ||
		    (o->report.phase != WL_ONLINE && now >= o->timeout))
			return -ETIMEDOUT;
		if (now >= next) {
			o->report.progress.step = WL_STEP_BOARD;
			ret = check_board(o, false);
			if (ret)
				return ret;
			ret = associated(o);
			if (ret < 0)
				return ret;
			if (!ret && (o->report.associated || o->lan.ready))
				return -ENOLINK;
			if (ret && !o->dhcp && !o->lan.ready) {
				o->report.progress.step = WL_STEP_BOARD;
				ret = admission(o);
				if (!ret)
					ret = server ? role_serve(o) : start_dhcp(o);
				if (ret)
					return ret;
			}
			if (o->report.phase == WL_ONLINE) {
				o->report.progress.step = WL_STEP_VERIFY;
				ret = wl_verify(&o->link);
				if (ret)
					return ret;
				o->report.progress.step = WL_STEP_ONLINE;
			} else if (o->report.phase == WL_DHCP) {
				o->report.progress.step = WL_STEP_LEASE;
			} else if (o->report.progress.last != WL_WPA_COMPLETED) {
				o->report.progress.step = WL_STEP_JOIN;
			}
			next = now + (o->report.phase == WL_ONLINE ? 2000 : 400);
		}
		if (o->lan.ready) {
			ret = wlan_lan_service(&o->lan);
			if (ret)
				return ret;
		}
		if (o->report.phase == WL_ONLINE && !o->announced) {
			ret = admission(o);
			if (ret)
				return ret;
			monitor_read(o);
			if (direct && (o->monitor < 0 || o->direct.error))
				return o->direct.error ? o->direct.error : -EPIPE;
			o->report.progress.step = WL_STEP_ONLINE;
			ret = send_report(o, o->launcher);
			close(o->launcher);
			o->launcher = -1;
			if (ret)
				return ret;
			o->announced = true;
			continue;
		}
		ret = poll(fds, 4, 200);
		if (ret < 0 && errno == EINTR)
			continue;
		if (ret < 0)
			return -errno;
		if (fds[1].revents)
			return -ECANCELED;
		if (fds[2].revents & (POLLHUP | POLLERR | POLLNVAL)) {
			o->report.progress.monitor = -EPIPE;
			monitor_close(o);
		} else if (fds[2].revents & POLLIN) {
			monitor_read(o);
		}
		if ((fds[0].revents | fds[3].revents) & (POLLHUP | POLLERR | POLLNVAL))
			return -EPIPE;
		if (fds[0].revents & POLLIN) {
			ret = serve_one(o);
			if (ret)
				return ret;
		}
	}
	return o->announced ? 0 : -ECANCELED;
}

static int cleanup(struct owner *o)
{
	int ret, stop;

	o->report.phase = WL_DRAIN;
	monitor_close(o);
	/* Try to stop delivery first, even if the link must be torn down
	 * after a fault. wlan_lan_stop repeats quiesce and verifies undo.
	 */
	ret = wlan_lan_quiesce(&o->lan);
	if (ret && !o->report.error)
		o->report.error = ret;
	if (o->report.role.kind != WL_STATION)
		role_release(o);
	ret = terminate(&o->dhcp);
	if (o->control >= 0) {
		close(o->control);
		o->control = -1;
	}
	if (o->bound) {
		unlink(WL_CLI);
		o->bound = false;
	}
	stop = terminate(&o->supplicant);
	if (ret || stop)
		return ret ? ret : stop;
	o->report.associated = false;
	/* After a forced exit clean up only our session's private socket.
	 * This directory was created exclusively before the child existed.
	 */
	{
		char path[128];
		struct stat st;
		int n = snprintf(path, sizeof(path), "%s/%s", WL_CTRL, o->link.name);

		if (n > 0 && (size_t)n < sizeof(path) && !lstat(path, &st) &&
		    S_ISSOCK(st.st_mode) && !st.st_uid)
			unlink(path);
	}
	/* Even after a forced supplicant exit, keep the LAN filter until
	 * the original interface is confirmed down or has disappeared.
	 */
	ret = wl_clear(&o->link, true);
	if (!ret)
		ret = wlan_lan_stop(&o->lan);
	if (!ret && rmdir(WL_CTRL) && errno != ENOENT)
		ret = -errno;
	return ret;
}

static void close_others(int keep, int launcher)
{
	DIR *dir = opendir("/proc/self/fd");
	struct dirent *e;
	int fd;

	if (!dir)
		_exit(1);
	while ((e = readdir(dir))) {
		if (!isdigit((unsigned char)e->d_name[0]))
			continue;
		fd = atoi(e->d_name);
		if (fd > 2 && fd != dirfd(dir) && fd != keep && fd != launcher)
			close(fd);
	}
	closedir(dir);
}

static void owner_main(struct owner *o, struct profile *p, int ownerfd)
{
	int ret;

	close_others(ownerfd, o->launcher);
	if (setsid() < 0 || detach_io() || private_process())
		_exit(1);
	umask(0077);
	signal(SIGCHLD, SIG_DFL);
	signal(SIGPIPE, SIG_IGN);
	signal(SIGTERM, stop_signal);
	signal(SIGINT, stop_signal);
	signal(SIGHUP, stop_signal);
	o->started = clock_ms();
	o->report.phase = WL_STARTING;
	if (mkdir(WL_CTRL, 0700)) {
		o->report.error = -errno;
		send_report(o, o->launcher);
		_exit(1);
	}
	o->listener = listen_local();
	if (o->listener < 0) {
		o->report.error = o->listener;
		rmdir(WL_CTRL);
		send_report(o, o->launcher);
		_exit(1);
	}
	ret = send_report(o, o->launcher);
	if (!ret) {
		o->report.progress.step = WL_STEP_BOARD;
		ret = check_board(o, false);
	}
	if (!ret) {
		o->report.progress.step = WL_STEP_IW;
		ret = tool(o, false);
	}
	if (!ret) {
		o->report.progress.step = WL_STEP_BOARD;
		ret = admission(o);
	}
	if (!ret) {
		o->report.progress.step = WL_STEP_UP;
		ret = wl_up(&o->link);
	}
	if (!ret)
		ret = configure(o, p);
	wl_wipe(p, sizeof(*p));
	if (!ret && o->report.role.kind != WL_DIRECT_FIND)
		ret = run_session(o);
	monitor_read(o);
	o->report.error = ret;
	snapshot(o, &o->report.progress);
	for (;;) {
		int64_t before = clock_ms();

		o->report.cleanup = cleanup(o);
		o->report.progress.cleanup_ms = duration_ms(before, clock_ms());
		o->report.phase = o->report.cleanup ? WL_FAULT : WL_OFF;
		if (o->launcher >= 0) {
			send_report(o, o->launcher);
			close(o->launcher);
			o->launcher = -1;
		}
		if (o->stopping >= 0) {
			send_report(o, o->stopping);
			close(o->stopping);
			o->stopping = -1;
		}
		if (!o->report.cleanup)
			break;
		/* Preserve the original receipts on disputed ownership.
		 * A signal may have interrupted the initial cleanup. Keep
		 * answering SHOW and STOP until an explicit disconnect succeeds.
		 */
		o->quit = false;
		while (!o->quit) {
			ret = wait_in(o->listener, 1000);
			if (!ret)
				serve_one(o);
			else if (ret != -ETIMEDOUT && ret != -EINTR)
				_exit(1);
		}
	}
	if (!o->report.cleanup)
		unlink(WL_SOCK);
	close(o->listener);
	close(ownerfd);
	_exit(o->report.cleanup || o->report.error ? 1 : 0);
}

static int input_line(char *dst, size_t size, bool printable)
{
	size_t offset = 0;
	bool bad = false;

	while (!cancelled) {
		unsigned char byte;
		ssize_t got = read(STDIN_FILENO, &byte, 1);

		if (got != 1)
			return got < 0 ? -errno : -EPIPE;
		if (byte == '\n') {
			dst[offset] = 0;
			return bad || !offset ? -EINVAL : 0;
		}
		if (offset >= size - 1 || byte < 32 || byte == 127 ||
		    (printable && byte > 126)) {
			bad = true;
			continue;
		}
		dst[offset++] = (char)byte;
	}
	return -ECANCELED;
}

static int read_profile(struct profile *p)
{
	static const int sigs[] = { SIGTERM, SIGHUP, SIGINT, SIGQUIT, SIGTSTP };
	struct sigaction sa = { .sa_handler = stop_signal };
	struct sigaction previous[sizeof(sigs) / sizeof(sigs[0])];
	bool tty = isatty(STDIN_FILENO), changed = false;
	struct termios old, quiet;
	size_t n = 0;
	int ret = 0;

	cancelled = 0;
	sigemptyset(&sa.sa_mask);
	while (n < sizeof(sigs) / sizeof(sigs[0])) {
		if (sigaction(sigs[n], &sa, &previous[n])) {
			ret = -errno;
			goto out;
		}
		n++;
	}
	if (tty) {
		if (tcgetattr(STDIN_FILENO, &old)) {
			ret = -errno;
			goto out;
		}
		quiet = old;
		quiet.c_lflag &= ~(ECHO | ECHONL);
		quiet.c_lflag |= ICANON | ISIG;
		quiet.c_iflag &= ~(INLCR | IGNCR);
		quiet.c_iflag |= ICRNL;
		if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &quiet)) {
			ret = -errno;
			goto out;
		}
		changed = true;
		fputs("SSID (hidden) > ", stderr);
	}
	ret = input_line(p->ssid, sizeof(p->ssid), false);
	if (!ret) {
		if (tty)
			fputs("\nPassphrase (hidden) > ", stderr);
		ret = input_line(p->secret, sizeof(p->secret), true);
		if (!ret && strlen(p->secret) < 8)
			ret = -EINVAL;
	}
out:
	if (changed) {
		int restore;

		do {
			restore = tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
		} while (restore < 0 && errno == EINTR);
		if (restore < 0 && !ret)
			ret = -errno;
		fputc('\n', stderr);
	}
	while (n) {
		n--;
		sigaction(sigs[n], &previous[n], NULL);
	}
	return cancelled ? -ECANCELED : ret;
}

static void show(const struct wl_report *r)
{
	static const char *const phase[] = {
		"off", "starting", "joining", "dhcp", "online", "cleanup", "fault"
	};

	printf("wlan=%s profile=%s internet=%u up=%u associated=%u dhcp=%u "
	       "address=%u subnet=%u default=%u dns=%s error=%d cleanup=%d\n",
	       phase[r->phase], r->phase == WL_OFF ? "none" :
	       wl_mode_name(r->mode), (unsigned int)r->internet,
	       (unsigned int)r->user_up, (unsigned int)r->associated,
	       (unsigned int)r->dhcp, (unsigned int)r->address,
	       (unsigned int)!!(r->routes & WL_LOCAL),
	       (unsigned int)!!(r->routes & WL_DEFAULT),
	       r->dns ? "owned" : r->existing ? "existing" : "none",
	       r->error, r->cleanup);
	role_show(&r->role);
	if (r->role.kind != WL_DIRECT_FIND)
		wl_show_progress(&r->progress, r->mode);
}

static int owner_absent(void)
{
	struct stat st;
	int fd = gate(WL_OWNER_LOCK);
	int ret;

	if (fd < 0)
		return fd;
	ret = !lstat(WL_SOCK, &st) ? -ESTALE : errno == ENOENT ? 0 : -errno;
	close(fd);
	return ret;
}

/* The same short gate excludes connect while sleep or a hardware stop
 * is pending. It is never held while reading credentials or joining.
 */
int wlan_stop_guard(void)
{
	struct wl_request q = { .magic = WL_MAGIC, .op = WL_STOP };
	struct wl_report r = {};
	int guard = gate(WL_ADMIN_LOCK);
	int ret, i;

	if (guard < 0)
		return guard;
	ret = owner_absent();
	if (ret == -EBUSY) {
		ret = wl_call(&q, &r, TIMEOUT_CONTROL);
		if (ret && ret != -ECONNREFUSED && ret != -ENOENT && ret != -EPIPE)
			goto fail;
		if (!ret && (r.phase != WL_OFF || r.cleanup)) {
			ret = r.cleanup ? r.cleanup : -EBUSY;
			goto fail;
		}
		for (i = 0; i < 40; i++) {
			ret = owner_absent();
			if (ret != -EBUSY)
				break;
			poll(NULL, 0, 25);
		}
	}
	if (!ret)
		return guard;
fail:
	close(guard);
	return ret;
}

int wlan_disconnect(void)
{
	int guard = wlan_stop_guard();

	if (guard < 0)
		return guard;
	close(guard);
	return 0;
}

static int connect_session(enum wl_role role, enum wl_mode mode, bool internet)
{
	struct owner owner = {
		.listener = -1, .control = -1, .monitor = -1, .launcher = -1, .stopping = -1,
		.report = { .internet = internet, .mode = mode, .role = { .kind = role } },
		.link = { .internet = role == WL_STATION && internet },
	};
	struct wl_report report = {};
	struct profile p = {};
	int pair[2] = { -1, -1 };
	int guard = -1, lock = -1, ret;
	pid_t pid;

	ret = owner_absent();
	if (!ret)
		ret = discover(&owner);
	if (!ret && role != WL_STATION) {
		if (strcmp(owner.link.name, "wlan0") || mode != WL_MODE_WPA2 ||
		    (internet && role != WL_AP))
			ret = -EINVAL;
		else
			ret = role_terminal();
	}
	if (!ret) {
		char path[96];
		struct stat st;
		int n = snprintf(path, sizeof(path), "/run/wpa_supplicant/%s",
				 owner.link.name);

		if (n < 1 || (size_t)n >= sizeof(path))
			ret = -EINVAL;
		else if (!lstat(path, &st) || errno != ENOENT)
			ret = -EBUSY;
	}
	if (!ret && !role_direct(role))
		ret = read_profile(&p);
	if (ret)
		goto out;
	guard = gate(WL_ADMIN_LOCK);
	if (guard < 0) {
		ret = guard;
		goto out;
	}
	ret = check_board(&owner, false);
	if (!ret)
		ret = owner_absent();
	if (!ret)
		ret = trusted_dir(WL_DIR, true);
	if (ret)
		goto out;
	lock = gate(WL_OWNER_LOCK);
	if (lock < 0) {
		ret = lock;
		goto out;
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair)) {
		ret = -errno;
		goto out;
	}
	pid = fork();
	if (pid < 0) {
		ret = -errno;
		goto out;
	}
	if (!pid) {
		owner.launcher = pair[1];
		owner_main(&owner, &p, lock);
		_exit(1);
	}
	wl_wipe(&p, sizeof(p));
	close(pair[1]);
	pair[1] = -1;
	close(lock);
	lock = -1;
	ret = receive_report(pair[0], &report, 3500);
	close(guard);
	guard = -1;
	if (!ret && report.error)
		ret = report.error;
	if (!ret && report.phase != WL_STARTING)
		ret = -EPROTO;
	if (!ret && role_direct(role))
		ret = role_prompt(pair[0], role);
	if (!ret)
		ret = receive_report(pair[0], &report, role_direct(role) ? 90000 : TIMEOUT_START);
	if (!ret) {
		show(&report);
		if (report.cleanup || report.error || report.role.kind != role ||
		    report.phase != (role == WL_DIRECT_FIND ? WL_OFF : WL_ONLINE))
			ret = report.cleanup ? report.cleanup :
			      report.error ? report.error : -ENETDOWN;
	}
out:
	wl_wipe(&p, sizeof(p));
	if (guard >= 0)
		close(guard);
	if (lock >= 0)
		close(lock);
	if (pair[0] >= 0)
		close(pair[0]);
	if (pair[1] >= 0)
		close(pair[1]);
	return ret;
}

int wlan_command(int argc, char **argv)
{
	struct wl_request q = { .magic = WL_MAGIC, .op = WL_SHOW };
	struct wl_report report = {};
	int ret;

	if (private_process())
		return 2;
	if (argc == 3 && !strcmp(argv[2], "link")) {
		ret = owner_absent();
		if (ret == -EBUSY)
			ret = wl_call(&q, &report, TIMEOUT_CONTROL);
		if (!ret) {
			show(&report);
			return report.phase == WL_FAULT ? 1 : 0;
		}
	} else if (argc == 3 && !strcmp(argv[2], "disconnect")) {
		ret = wlan_disconnect();
		if (!ret)
			show(&report);
	} else if ((argc == 4 || argc == 5) && !strcmp(argv[2], "connect") &&
		   (argc == 4 || !strcmp(argv[4], "internet"))) {
		enum wl_mode mode;

		for (mode = WL_MODE_WPA2; mode < WL_MODE_COUNT; mode++)
			if (!strcmp(argv[3], wl_mode_name(mode)))
				break;
		if (mode == WL_MODE_COUNT)
			return 2;
		if (mode == WL_MODE_WPA2_GROUP_TKIP)
			fputs("WPA2 compatibility: CCMP unicast, legacy TKIP group only.\n", stderr);
		ret = connect_session(WL_STATION, mode, argc == 5);
	} else if ((argc == 4 || argc == 5) && !strcmp(argv[2], "ap") &&
		   !strcmp(argv[3], "start") && (argc == 4 || !strcmp(argv[4], "internet"))) {
		ret = connect_session(WL_AP, WL_MODE_WPA2, argc == 5);
	} else if (argc == 4 && !strcmp(argv[2], "direct")) {
		enum wl_role role;

		if (!strcmp(argv[3], "find"))
			role = WL_DIRECT_FIND;
		else if (!strcmp(argv[3], "go"))
			role = WL_DIRECT_GO;
		else if (!strcmp(argv[3], "client"))
			role = WL_DIRECT_CLIENT;
		else if (!strcmp(argv[3], "join"))
			role = WL_DIRECT_JOIN;
		else
			return 2;
		ret = connect_session(role, WL_MODE_WPA2, false);
	} else {
		if (argc >= 3 && !strcmp(argv[2], "connect"))
			fputs("usage: phone wifi connect wpa2|wpa3|wpa2-group-tkip [internet]\n", stderr);
		return 2;
	}
	if (ret)
		fprintf(stderr, "wlan operation failed (%d)\n", ret);
	return ret ? 1 : 0;
}
