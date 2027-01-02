// SPDX-License-Identifier: GPL-2.0-only
/* One local AF_UNIX owner, root on both ends. No network listener or
 * arbitrary AT input. The service is started explicitly after HS2. */
#define _GNU_SOURCE
#include "session.h"
#include "handset.h"
#include "../phone.h"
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
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

static const struct sockaddr_un endpoint = {
	.sun_family = AF_UNIX, .sun_path = RUN "radio.sock",
};
static volatile sig_atomic_t stop;

static void signal_stop(int sig)
{
	(void)sig;
	stop = 1;
}

static int private_process(void)
{
	struct rlimit limit = { 0, 0 };

	if (getuid() || geteuid())
		return -EPERM;
	if (setrlimit(RLIMIT_CORE, &limit) || prctl(PR_SET_DUMPABLE, 0))
		return -errno;
	return 0;
}

/* Survey output is transient and may reveal the user's surroundings.
 * Require the same controlling terminal on all three descriptors. */
static bool survey_terminal(void)
{
	struct stat in, out, err;

	return isatty(STDIN_FILENO) && isatty(STDOUT_FILENO) && isatty(STDERR_FILENO) &&
	       !fstat(STDIN_FILENO, &in) && !fstat(STDOUT_FILENO, &out) &&
	       !fstat(STDERR_FILENO, &err) && in.st_rdev == out.st_rdev &&
	       in.st_rdev == err.st_rdev && tcgetpgrp(STDIN_FILENO) == getpgrp();
}

static int peer(int fd)
{
	struct ucred u = { 0 };
	socklen_t n = sizeof(u);

	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &u, &n) < 0)
		return -errno;
	return n == sizeof(u) && u.uid == 0 && u.pid > 0 ? 0 : -EPERM;
}

static int wait_read(int fd, int timeout_ms)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	int ret = poll(&p, 1, timeout_ms);

	if (ret < 0)
		return -errno;
	if (!ret)
		return -ETIMEDOUT;
	return (p.revents & POLLIN) ? 0 : -ENOLINK;
}

static int listen_local(void)
{
	struct stat st;
	int fd, ret;

	if (lstat(RUN ".", &st) || !S_ISDIR(st.st_mode) ||
	    st.st_uid || (st.st_mode & 0022))
		return -EPERM;
	/* Only the owner of the lifetime lock can remove a stale socket. */
	if (!lstat(endpoint.sun_path, &st)) {
		if (st.st_uid || !S_ISSOCK(st.st_mode))
			return -EEXIST;
		if (unlink(endpoint.sun_path))
			return -errno;
	} else if (errno != ENOENT) {
		return -errno;
	}
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -errno;
	if (bind(fd, (const struct sockaddr *)&endpoint, sizeof(endpoint))) {
		ret = -errno;
		close(fd);
		return ret;
	}
	if (chmod(endpoint.sun_path, 0600) || listen(fd, 4)) {
		ret = -errno;
		close(fd);
		unlink(endpoint.sun_path);
		return ret;
	}
	return fd;
}

bool client_connected(const struct session *s)
{
	struct pollfd p = { .fd = s->client_fd, .events = POLLIN | POLLRDHUP };

	return p.fd >= 3 && poll(&p, 1, 0) == 0;
}

static void serve(struct session *s, int listener)
{
	struct request r = {};
	struct response *answer;
	struct pollfd waiting;
	ssize_t n;
	int fd;

	fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
	if (fd < 0)
		return;
	if (peer(fd) || wait_read(fd, speech_busy(s) ? 10 : 1000))
		goto done;
	n = recv(fd, &r, sizeof(r), MSG_TRUNC);
	if (n != (ssize_t)sizeof(r) || r.magic != IPC_MAGIC ||
	    r.size > sizeof(r.data))
		goto done;
	waiting = (struct pollfd){ .fd = fd, .events = POLLIN | POLLRDHUP };
	if (poll(&waiting, 1, 0) != 0)
		goto done;
	answer = calloc(1, sizeof(*answer));
	if (!answer)
		goto done;
	answer->magic = IPC_MAGIC;
	s->client_fd = fd;
	answer->result = radio_dispatch(s, &r, answer);
	s->client_fd = -1;
	if (r.op == OP_STOP && s->exiting) {
		int closing = session_detach(s);

		s->exiting = true;
		s->cme = s->cms = -1;
		answer->result = answer->result ?: closing;
		print_reply(answer, "radio=stopped close_error=%d\n", closing);
	}
	memset(s->guard, 0, sizeof(s->guard));
	s->call_slot = 0;
	s->changing_network = false;
	if (answer->result)
		print_reply(answer, "error=%d cme=%d cms=%d transport=%d\n",
			    answer->result, s->cme, s->cms, s->failed);
	/* A disconnected client never causes a replay of an operation. */
	(void)send(fd, answer, offsetof(struct response, text) + answer->size,
		   MSG_NOSIGNAL);
	wipe(answer, sizeof(*answer));
	free(answer);
done:
	wipe(&r, sizeof(r));
	close(fd);
}

static int daemon_child(unsigned int major, int ready, int lock)
{
	struct sigaction sa = { .sa_handler = signal_stop };
	struct session *s = calloc(1, sizeof(*s));
	int fd = -1, nullfd, ret = s ? 0 : -ENOMEM;

	umask(0077);
	sigemptyset(&sa.sa_mask);
	if (signal(SIGPIPE, SIG_IGN) == SIG_ERR || setsid() < 0 ||
	    sigaction(SIGTERM, &sa, NULL) ||
	    sigaction(SIGINT, &sa, NULL) || sigaction(SIGHUP, &sa, NULL))
		ret = -errno;
	nullfd = open("/dev/null", O_RDWR | O_CLOEXEC);
	if (nullfd < 0 || dup2(nullfd, 0) < 0 || dup2(nullfd, 1) < 0 ||
	    dup2(nullfd, 2) < 0)
		ret = -errno;
	if (nullfd > 2)
		close(nullfd);
	if (!ret)
		ret = session_attach(s, major, lock);
	if (!ret)
		ret = radio_initialize(s);
	if (!ret && stop)
		ret = -ECANCELED;
	if (!ret) {
		fd = listen_local();
		if (fd < 0)
			ret = fd;
	}
	if (write(ready, &ret, sizeof(ret)) != (ssize_t)sizeof(ret))
		ret = -EPIPE;
	close(ready);
	while (!ret && !stop && !s->exiting && !s->failed) {
		struct pollfd p[3] = {
			{ .fd = fd, .events = POLLIN },
			{ .fd = s->mux.fd, .events = POLLIN },
			{ .fd = speech_fd(s), .events = POLLIN },
		};
		int n = poll(p, 3, speech_wait(s, 200));

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 || (p[0].revents | p[1].revents) & (POLLERR | POLLHUP | POLLNVAL)) {
			ret = -ENOLINK;
			break;
		}
		ret = session_pump(s, 0);
		if (!ret && (p[0].revents & POLLIN))
			serve(s, fd);
		if (!ret && !s->exiting && !s->failed && !stop)
			speech_verify(s);
	}
	if (fd >= 0) {
		close(fd);
		unlink(endpoint.sun_path);
	}
	if (s) {
		int result = session_detach(s);

		if (!ret)
			ret = result;
		free(s);
	}
	return ret != 0;
}

static int launch(unsigned int major)
{
	int lock, ready[2], ret, result;
	pid_t pid;

	ret = ensure_standard_fds();
	if (ret)
		return ret;
	lock = open(RUN "radio.lock", O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (lock < 0)
		return -errno;
	if (flock(lock, LOCK_EX | LOCK_NB)) {
		ret = -errno;
		goto done;
	}
	if (pipe2(ready, O_CLOEXEC)) {
		ret = -errno;
		goto done;
	}
	pid = fork();
	if (pid == 0) {
		int code;

		close(ready[0]);
		code = daemon_child(major, ready[1], lock);
		close(lock);
		_exit(code);
	}
	ret = pid < 0 ? -errno : 0;
	close(ready[1]);
	if (!ret) {
		ret = wait_read(ready[0], 210000);
		if (!ret && read(ready[0], &result, sizeof(result)) != (ssize_t)sizeof(result))
			ret = -EPIPE;
		if (ret && !waitpid(pid, NULL, WNOHANG))
			kill(pid, SIGTERM);
		if (!ret)
			ret = result;
	}
	close(ready[0]);
done:
	close(lock);
	if (ret == -EXDEV)
		fputs("Main protocol mismatch. No slot switched. Check the DSDS mapping.\n", stderr);
	if (!major && ret == -ENODATA)
		fputs("No matching pair of ES3G replies. Primary SIM is unknown.\n", stderr);
	if (ret)
		fprintf(stderr, "Radio attach failed (%d)\n", ret);
	return ret;
}

int radio_exchange(struct request *r, unsigned int timeout)
{
	struct response answer = {};
	ssize_t n;
	int ret, fd;

	ret = private_process();
	if (ret)
		return ret;
	if ((r->op == OP_SCAN || r->op == OP_USSD_READ) && !survey_terminal())
		return -ENOTTY;
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -errno;
	if (connect(fd, (const struct sockaddr *)&endpoint, sizeof(endpoint))) {
		ret = -errno;
		goto done;
	}
	ret = peer(fd);
	if (ret)
		goto done;
	r->magic = IPC_MAGIC;
	n = send(fd, r, sizeof(*r), MSG_NOSIGNAL);
	if (n != (ssize_t)sizeof(*r)) {
		ret = n < 0 ? -errno : -EIO;
		goto done;
	}
	ret = wait_read(fd, timeout > INT_MAX ? INT_MAX : (int)timeout);
	if (ret)
		goto ambiguous;
	n = recv(fd, &answer, sizeof(answer), MSG_TRUNC);
	if (n < 0 || answer.magic != IPC_MAGIC || answer.size >= sizeof(answer.text) ||
	    (size_t)n != offsetof(struct response, text) + answer.size) {
		ret = -EPROTO;
		goto ambiguous;
	}
	if ((r->op == OP_SCAN || r->op == OP_USSD_READ) && !survey_terminal()) {
		ret = -ENOTTY;
		goto done;
	}
	if (answer.size && fwrite(answer.text, 1, answer.size, stdout) != answer.size) {
		ret = -EIO;
		goto ambiguous;
	}
	ret = answer.result;
	if (!ret && r->op == OP_GUARD) {
		r->md_session = answer.md_session;
		r->service_epoch = answer.service_epoch;
		r->card_generation = answer.card_generation;
		r->primary = answer.primary;
		r->changes = answer.changes;
		r->rings = answer.rings;
	}
	goto done;
ambiguous:
	fputs("Radio response lost. Check state before any new action.\n", stderr);
done:
	close(fd);
	wipe(&answer, sizeof(answer));
	return ret;
}

int check_card_before_input(struct request *r, bool pin)
{
	struct request guard = { .op = OP_GUARD, .slot = r->slot, .arg = pin };
	int ret = radio_exchange(&guard, 30000);

	if (ret)
		return ret;
	r->md_session = guard.md_session;
	r->service_epoch = guard.service_epoch;
	r->card_generation = guard.card_generation;
	r->primary = guard.primary;
	r->changes = guard.changes;
	r->rings = guard.rings;
	return 0;
}

int read_line_private(char *s, size_t size, const char *prompt, bool hidden)
{
	struct termios term, quiet;
	sigset_t block, old;
	bool tty = isatty(STDIN_FILENO);
	int ret = 0;
	size_t n = 0;

	if (hidden && !tty)
		return -ENOTTY;
	if (private_process())
		return -EPERM;
	if (hidden) {
		if (tcgetattr(STDIN_FILENO, &term))
			return -errno;
		quiet = term;
		quiet.c_lflag &= ~(ECHO | ECHONL);
		quiet.c_lflag |= ICANON;
		sigemptyset(&block);
		sigaddset(&block, SIGINT);
		sigaddset(&block, SIGQUIT);
		sigaddset(&block, SIGTERM);
		sigaddset(&block, SIGHUP);
		sigaddset(&block, SIGTSTP);
		if (sigprocmask(SIG_BLOCK, &block, &old))
			return -errno;
		if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &quiet)) {
			ret = -errno;
			sigprocmask(SIG_SETMASK, &old, NULL);
			return ret;
		}
	}
	if (tty)
		fprintf(stderr, "%s ", prompt);
	for (;;) {
		unsigned char ch;
		ssize_t got;

		if (hidden) {
			sigset_t pending;
			int rc = wait_read(STDIN_FILENO, 150);

			if (sigpending(&pending) || sigismember(&pending, SIGINT) ||
			    sigismember(&pending, SIGQUIT) ||
			    sigismember(&pending, SIGTERM) || sigismember(&pending, SIGHUP) ||
			    sigismember(&pending, SIGTSTP)) {
				ret = -EINTR;
				break;
			}
			if (rc == -ETIMEDOUT)
				continue;
			if (rc) {
				ret = rc;
				break;
			}
		}
		got = read(STDIN_FILENO, &ch, 1);

		if (got <= 0) {
			ret = got < 0 ? -errno : -ECANCELED;
			break;
		}
		if (ch == '\n')
			break;
		if (!ch || ch == '\r' || n + 1 >= size)
			ret = -EMSGSIZE;
		if (!ret)
			s[n++] = ch;
	}
	if (hidden) {
		if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &term))
			ret = -errno;
		fputc('\n', stderr);
		sigprocmask(SIG_SETMASK, &old, NULL);
	}
	if (ret || !n) {
		wipe(s, size);
		return ret ?: -EINVAL;
	}
	s[n] = 0;
	return 0;
}

int read_uint(const char *text, unsigned int maximum, uint32_t *result)
{
	unsigned int v = 0;

	if (!text || !*text)
		return -EINVAL;
	for (; *text; ++text) {
		unsigned int d = (unsigned char)*text - '0';

		if (d > 9 || d > maximum || v > (maximum - d) / 10)
			return -EINVAL;
		v = v * 10 + d;
	}
	*result = v;
	return 0;
}

struct call_action {
	const char *name;
	enum operation op;
	bool pair;
	const char *confirm;
};

static int additional_call(struct request *r, int argc, char **argv)
{
	static const struct call_action actions[] = {
		{ "tone", OP_TONE, false, NULL },
		{ "hold", OP_HOLD, false, NULL },
		{ "resume", OP_RESUME, false, NULL },
		{ "swap", OP_SWAP, true, NULL },
		{ "take", OP_TAKE, true, NULL },
		{ "dismiss", OP_DISMISS, true, NULL },
		{ "merge", OP_MERGE, true, "JOIN" },
		{ "private", OP_PRIVATE, false, NULL },
		{ "transfer", OP_TRANSFER, true, "TRANSFER" },
		{ "second", OP_SECOND, false, NULL },
		{ "replace", OP_REPLACE, true, "REPLACE" },
	};
	const struct call_action *item = NULL;
	size_t i;
	int ret;

	for (i = 0; i < sizeof(actions) / sizeof(*actions); ++i)
		if (!strcmp(argv[2], actions[i].name)) {
			item = &actions[i];
			break;
		}
	if (!item || argc != (item->pair ? 6 : 5) ||
	    read_uint(argv[4], 255, &r->arg) || !r->arg)
		return -EINVAL;
	if (item->pair && (read_uint(argv[5], 255, &r->flags) ||
			   !r->flags || r->arg == r->flags))
		return -EINVAL;
	r->op = item->op;
	ret = check_card_before_input(r, false);
	if (ret)
		return ret;
	if (r->op == OP_TONE) {
		ret = read_line_private(r->data, 2, "Tone (one digit, * or #):", true);
		if (ret)
			return ret;
		if (!r->data[0] || !strchr("0123456789*#", r->data[0]))
			return -EINVAL;
		r->size = 1;
	} else if (r->op == OP_SECOND) {
		return read_line_private(r->address, sizeof(r->address), "Second number:", true);
	} else if (item->confirm) {
		char answer[16] = {};

		if (!survey_terminal())
			return -ENOTTY;
		fprintf(stderr, "SIM %u: %s calls %u and %u. Operator charges may apply.\n",
			r->slot, item->name, r->arg, r->flags);
		fprintf(stderr, "Type %s to confirm. ", item->confirm);
		ret = read_line_private(answer, sizeof(answer), "Confirmation:", false);
		if (!ret && strcmp(answer, item->confirm))
			ret = -ECANCELED;
		wipe(answer, sizeof(answer));
	}
	return ret;
}

static int arguments(struct request *r, int argc, char **argv)
{
	const char *op = argc > 2 ? argv[2] : "status";
	bool call = !strcmp(argv[1], "call");
	int ret;

	if (argc == 3 && !strcmp(argv[1], "radio") && !strcmp(op, "report")) {
		r->op = OP_CELL_REPORT;
		return 0;
	}
	if (!strcmp(argv[1], "ussd")) {
		char confirm[12] = {};

		if ((argc != 4 && argc != 5) || read_uint(argv[3], SLOTS, &r->slot) ||
		    !valid_slot(r->slot))
			return -EINVAL;
		if (argc == 4 && !strcmp(op, "status")) {
			r->op = OP_USSD_STATUS;
			return 0;
		}
		if (!survey_terminal())
			return -ENOTTY;
		if (argc == 4 && !strcmp(op, "start"))
			r->op = OP_USSD_START;
		else if (argc == 5 && !read_uint(argv[4], UINT_MAX, &r->arg) && r->arg) {
			if (!strcmp(op, "read"))
				r->op = OP_USSD_READ;
			else if (!strcmp(op, "reply"))
				r->op = OP_USSD_REPLY;
			else if (!strcmp(op, "cancel"))
				r->op = OP_USSD_CANCEL;
			else
				return -EINVAL;
		} else {
			return -EINVAL;
		}
		ret = check_card_before_input(r, false);
		if (ret || r->op == OP_USSD_READ || r->op == OP_USSD_CANCEL)
			return ret;
		ret = read_line_private(r->data, USSD_MAX_DIGITS + 1, "USSD (digits, * and #):", true);
		if (!ret) {
			r->size = strlen(r->data);
			fprintf(stderr, "SIM %u. Service changes or charges are possible.\n", r->slot);
			ret = read_line_private(confirm, sizeof(confirm), "Type USSD to send:", false);
		}
		if (!ret && strcmp(confirm, "USSD"))
			ret = -ECANCELED;
		wipe(confirm, sizeof(confirm));
		return ret;
	}
	if (!strcmp(argv[1], "ims")) {
		if (argc != 4 || read_uint(argv[3], SLOTS, &r->slot) || !valid_slot(r->slot))
			return -EINVAL;
		if (!strcmp(op, "status"))
			r->op = OP_IMS_STATUS;
		else if (!strcmp(op, "probe"))
			r->op = OP_IMS_PROBE;
		else if (!strcmp(op, "watch"))
			r->op = OP_IMS_WATCH;
		else if (!strcmp(op, "on") || !strcmp(op, "off")) {
			char word[12] = {};
			bool enable = !strcmp(op, "on");

			if (!survey_terminal())
				return -ENOTTY;
			r->op = enable ? OP_IMS_ON : OP_IMS_OFF;
			ret = check_card_before_input(r, false);
			if (ret)
				return ret;
			fprintf(stderr, "SIM %u: request IMS %s. Service and charges may change.\n",
				r->slot, op);
			ret = read_line_private(word, sizeof(word), enable ? "Type IMS-ON:" :
						"Type IMS-OFF:", false);
			if (!ret && strcmp(word, enable ? "IMS-ON" : "IMS-OFF"))
				ret = -ECANCELED;
			wipe(word, sizeof(word));
			return ret;
		} else {
			return -EINVAL;
		}
		return 0;
	}
	if (!strcmp(argv[1], "voice")) {
		if (argc <= 3 && !strcmp(op, "status"))
			r->op = OP_VOICE_STATUS;
		else if (argc == 3 && !strcmp(op, "prepare"))
			r->op = OP_VOICE_PREPARE;
		else if (argc == 3 && !strcmp(op, "stop"))
			r->op = OP_VOICE_QUIET;
		else if (argc == 5 && (!strcmp(op, "start") || !strcmp(op, "group") ||
				       !strcmp(op, "ims"))) {
			if (read_uint(argv[3], 2, &r->slot) || !valid_slot(r->slot) ||
			    read_uint(argv[4], 255, &r->arg) || !r->arg)
				return -EINVAL;
			r->op = !strcmp(op, "group") ? OP_VOICE_GROUP :
				!strcmp(op, "ims") ? OP_VOICE_IMS : OP_VOICE_START;
		} else if (argc == 4 && !strcmp(op, "mute")) {
			r->op = OP_VOICE_MUTE;
			if (!strcmp(argv[3], "mic"))
				r->arg = 1;
			else if (!strcmp(argv[3], "ear"))
				r->arg = 2;
			else if (!strcmp(argv[3], "both"))
				r->arg = 3;
			else if (strcmp(argv[3], "off"))
				return -EINVAL;
		} else
			return -EINVAL;
		return 0;
	}
	if (!call && (!strcmp(op, "status") || !strcmp(op, "probe")) && argc <= 4) {
		r->op = !strcmp(op, "probe") ? OP_PROBE : OP_STATUS;
		if (argc < 4)
			return 0;
	}
	if (!call && argc == 3 && (!strcmp(op, "stop") || !strcmp(op, "off"))) {
		r->op = !strcmp(op, "off") ? OP_DISABLE : OP_STOP;
		return 0;
	}
	if (!call && argc == 4 && !strcmp(op, "on")) {
		r->op = OP_ENABLE;
		if (!strcmp(argv[3], "both"))
			r->arg = 3;
		else if (read_uint(argv[3], 2, &r->arg) || !r->arg)
			return -EINVAL;
		return 0;
	}
	if (argc < 4 || read_uint(argv[3], 2, &r->slot) || !valid_slot(r->slot))
		return -EINVAL;
	if (r->op == OP_STATUS || r->op == OP_PROBE)
		return 0;
	if (!call) {
		if (argc == 4 && !strcmp(op, "modes"))
			r->op = OP_MODES;
		else if (argc == 4 && !strcmp(op, "access"))
			r->op = OP_ACCESS;
		else if (argc == 4 && !strcmp(op, "scan")) {
			if (!survey_terminal())
				return -ENOTTY;
			r->op = OP_SCAN;
			ret = check_card_before_input(r, false);
			if (ret)
				return ret;
			fputs("Operator scan may occupy the radio service for 15 minutes. "
			      "Keep this terminal private. No network will be selected.\n", stderr);
		} else if (argc == 5 && !strcmp(op, "mode")) {
			r->op = OP_SET_MODE;
			return read_uint(argv[4], 33, &r->arg);
		} else if (argc == 4 && !strcmp(op, "auto"))
			r->op = OP_AUTO;
		else if ((argc == 4 || argc == 5) && !strcmp(op, "manual")) {
			/* The optional AcT is kept separate from the operator.
			 * Do not put the latter in argv or shell history. */
			r->op = OP_MANUAL;
			if (argc == 5) {
				r->flags = 1;
				if (!strcmp(argv[4], "gsm"))
					r->arg = 0;
				else if (!strcmp(argv[4], "umts"))
					r->arg = 2;
				else if (!strcmp(argv[4], "lte"))
					r->arg = 7;
				else if (!strcmp(argv[4], "nr"))
					r->arg = 11;
				else
					return -EINVAL;
			}
			ret = check_card_before_input(r, false);
			if (ret)
				return ret;
			ret = read_line_private(r->data, 7, "Operator MCC+MNC (5 or 6 digits)", false);
			if (ret)
				return ret;
			r->size = (uint32_t)strlen(r->data);
			if (!bl_radio_plmn_valid(r->data, r->size))
				return -EINVAL;
		} else if (argc == 4 && !strcmp(op, "pin")) {
			r->op = OP_PIN;
			ret = check_card_before_input(r, true);
			if (ret)
				return ret;
			ret = read_line_private(r->data, 9, "SIM PIN (one attempt)", true);
			if (ret)
				return ret;
			r->size = (uint32_t)strlen(r->data);
		} else {
			return -EINVAL;
		}
		return 0;
	}
	if (argc == 4 && !strcmp(op, "watch")) {
		r->op = OP_CALL_WATCH;
		return check_card_before_input(r, false);
	}
	if (argc == 5 && (!strcmp(op, "admit") || !strcmp(op, "decline"))) {
		if (read_uint(argv[4], UINT32_MAX, &r->arg) || !r->arg)
			return -EINVAL;
		r->op = !strcmp(op, "admit") ? OP_ADMIT : OP_DECLINE;
		return check_card_before_input(r, false);
	}
	if (argc == 4 && !strcmp(op, "list"))
		r->op = OP_CALLS;
	else if (argc == 4 && !strcmp(op, "dial")) {
		r->op = OP_DIAL;
		ret = check_card_before_input(r, false);
		if (ret)
			return ret;
		return read_line_private(r->address, sizeof(r->address), "Number", false);
	} else if (argc == 4 && !strcmp(op, "answer"))
		r->op = OP_ANSWER;
	else if (argc == 4 && !strcmp(op, "reject"))
		r->op = OP_REJECT;
	else if (argc == 5 && !strcmp(op, "hangup")) {
		r->op = OP_HANGUP;
		return read_uint(argv[4], 255, &r->arg);
	} else {
		return additional_call(r, argc, argv);
	}
	return 0;
}

int radio_command(int argc, char **argv)
{
	struct request r = {};
	int ret;

	if (private_process())
		return 2;
	if (argc == 4 && !strcmp(argv[1], "radio") && !strcmp(argv[2], "start")) {
		if (strcmp(argv[3], "auto") &&
		    (read_uint(argv[3], 2, &r.arg) || !valid_slot(r.arg)))
			return 2;
		ret = launch(r.arg);
		if (ret)
			return 1;
		r.op = OP_STATUS;
	} else {
		ret = arguments(&r, argc, argv);
		if (ret) {
			wipe(&r, sizeof(r));
			fputs("Invalid radio request or input. See phone help.\n", stderr);
			return 2;
		}
	}
	if (r.op == OP_CELL_REPORT) {
		struct stat st;

		if (lstat(endpoint.sun_path, &st) && errno == ENOENT) {
			puts("radio=offline");
			return 0;
		}
		ret = radio_exchange(&r, 8000);
	} else {
		ret = radio_exchange(&r, r.op == OP_SCAN || r.op == OP_MANUAL || r.op == OP_AUTO ?
				     OPERATOR_CLIENT_MS : 300000U);
	}
	wipe(&r, sizeof(r));
	if (ret)
		fprintf(stderr, "Radio operation failed (%d)\n", ret);
	return ret ? 1 : 0;
}
