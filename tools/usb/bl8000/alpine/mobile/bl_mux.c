// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000, native Alpine userspace. GSM 07.10 basic framing on the CCCI
 * char device, not an N_GSM line discipline. See TRANSPORT-RU.md for
 * the Android and Image offsets behind this implementation.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "bl_mux.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>
#include "../char-node.h"

#define MUX_PORT "/dev/ttyC0"
#define MUX_VERSION "/sys/kernel/ccci/version"
#define MUX_MINOR 3U
#define MUX_SYSFS_MAGIC 0x62656572UL
#define MUX_CHAT_MS 5000
#define MUX_ACK_MS 5000
#define MUX_IO_MS 1000
#define MUX_STOP_MS 3000

static void clear_bytes(void *ptr, size_t n)
{
	volatile unsigned char *p = ptr;

	while (n--)
		*p++ = 0;
}

enum {
	FLAG = 0xf9, PF = 0x10, EA = 0x01, CR = 0x02,
	SABM = 0x2f, UA = 0x63, DM = 0x0f, DISC = 0x43,
	UIH = 0xef, UI = 0x03,
	MCC_NSC = 0x11, MCC_TEST = 0x21, MCC_RLS = 0x41,
	MCC_FCOFF = 0x61, MCC_PN = 0x81, MCC_FCON = 0xa1,
	MCC_CLD = 0xc1, MCC_MSC = 0xe1,
};

/* Only data paths present on the 2-SIM build. The control channel is
 * private. DLCI 26/27 is only used by the closed SS dispatcher. No
 * raw terminal, engineering console or VT device is registered.
 */
static bool permitted(int dlci)
{
	return (dlci >= 1 && dlci <= 10) || dlci == 26 || dlci == 27 ||
	       (dlci >= 42 && dlci <= 45) ||
	       (dlci >= 54 && dlci <= 61);
}

static int64_t now_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_BOOTTIME, &ts))
		return -1;
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int64_t until_ms(int ms)
{
	int64_t now = now_ms();

	return now < 0 ? -1 : now + ms;
}

static int remaining(int64_t limit)
{
	int64_t now = now_ms();

	if (now < 0 || limit < 0)
		return -EIO;
	if (limit <= now)
		return 0;
	return limit - now > INT_MAX ? INT_MAX : (int)(limit - now);
}

static int wait_fd(int fd, short events, int64_t limit)
{
	struct pollfd pfd = { .fd = fd, .events = events };
	int ms, ret;

	for (;;) {
		ms = remaining(limit);
		if (ms < 0)
			return ms;
		ret = poll(&pfd, 1, ms);
		if (ret < 0 && errno == EINTR) {
			if (!ms)
				return 0;
			continue;
		}
		if (ret < 0)
			return -errno;
		if (!ret)
			return 0;
		if (pfd.revents & (POLLERR | POLLNVAL | POLLHUP))
			return -ENOLINK;
		return (pfd.revents & events) ? 1 : -EIO;
	}
}

static int read_attribute(const char *path, char *buf, size_t cap)
{
	struct statfs fs;
	ssize_t n;
	int fd, ret;

	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0)
		return -errno;
	if (fstatfs(fd, &fs) < 0)
		ret = -errno;
	else if ((unsigned long)fs.f_type != MUX_SYSFS_MAGIC)
		ret = -ENODEV;
	else {
		do {
			n = read(fd, buf, cap - 1);
		} while (n < 0 && errno == EINTR);
		if (n < 0)
			ret = -errno;
		else if (!n || (size_t)n >= cap - 1 || buf[n - 1] != '\n' ||
			 memchr(buf, 0, (size_t)n))
			ret = -EPROTO;
		else {
			buf[n] = 0;
			ret = 0;
		}
	}
	close(fd);
	return ret;
}

/* Image +0x1dd7400, +0x8be580. Verify the kernel's own registration
 * instead of opening an arbitrary character special file with this name.
 */
static int check_identity(const struct stat *st)
{
	char path[80], major_line[40], text[1024], *p, *next;
	bool have_name = false, have_major = false, have_minor = false;
	unsigned int maj;
	int ret;

	if (!S_ISCHR(st->st_mode) || minor(st->st_rdev) != MUX_MINOR)
		return -ENODEV;
	if (st->st_uid || (st->st_mode & 0077))
		return -EACCES;
	maj = major(st->st_rdev);
	if (!maj)
		return -ENODEV;
	ret = read_attribute(MUX_VERSION, text, sizeof(text));
	if (ret)
		return ret;
	if (strcmp(text, "6\n"))
		return -EPROTONOSUPPORT;
	snprintf(path, sizeof(path), "/sys/dev/char/%u:%u/uevent",
		 maj, MUX_MINOR);
	snprintf(major_line, sizeof(major_line), "MAJOR=%u", maj);
	ret = read_attribute(path, text, sizeof(text));
	if (ret)
		return ret;
	for (p = text; *p; p = next) {
		next = strchr(p, '\n');
		if (!next)
			return -EPROTO;
		*next++ = 0;
		if (!strncmp(p, "DEVNAME=", 8)) {
			if (have_name || strcmp(p, "DEVNAME=ttyC0"))
				return -ENODEV;
			have_name = true;
		} else if (!strncmp(p, "MAJOR=", 6)) {
			if (have_major || strcmp(p, major_line))
				return -ENODEV;
			have_major = true;
		} else if (!strncmp(p, "MINOR=", 6)) {
			if (have_minor || strcmp(p, "MINOR=3"))
				return -ENODEV;
			have_minor = true;
		}
	}
	return have_name && have_major && have_minor ? 0 : -ENODEV;
}

static int acquire_port(void)
{
	struct stat before, after;
	int fd, ret;

	ret = bl_wait_char_node(MUX_PORT, "/sys/class/ccci_node/ttyC0",
			     2000, &before);
	if (ret)
		return ret;
	ret = check_identity(&before);
	if (ret)
		return ret;
	fd = open(MUX_PORT, O_RDWR | O_NONBLOCK | O_NOFOLLOW |
		  O_NOCTTY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	if (flock(fd, LOCK_EX | LOCK_NB))
		ret = errno == EWOULDBLOCK ? -EBUSY : -errno;
	else if (fstat(fd, &after))
		ret = -errno;
	else if (before.st_rdev != after.st_rdev || before.st_dev != after.st_dev ||
		 before.st_ino != after.st_ino)
		ret = -ESTALE;
	else
		ret = check_identity(&after);
	if (!ret) {
		/* Do not consume a previous owner's queued response or attach
		 * to an existing MUX session using plain AT.
		 */
		ret = wait_fd(fd, POLLIN, until_ms(0));
		if (ret > 0)
			ret = -EBUSY;
	}
	if (ret) {
		close(fd);
		return ret;
	}
	return fd;
}

/* CCCI port_dev_write has a 3456-byte ceiling. Each complete basic
 * frame fits in one write. A short successful write is ambiguous. Never
 * append or retransmit user data after a broken frame.
 */
static int write_packet(int fd, const void *buf, size_t len, int64_t limit,
			bool control)
{
	int ret;
	ssize_t n;

	for (;;) {
		ret = remaining(limit);
		if (ret <= 0)
			return ret < 0 ? ret : -ETIMEDOUT;
		n = write(fd, buf, len);
		if (n >= 0)
			return (size_t)n == len ? 0 : -EIO;
		if (errno == EINTR && control)
			continue;
		if (errno != EAGAIN || !control)
			return -errno;
		/* port_char_dev_poll registers rx_wq only. Room can become
		 * available with no wakeup on the write side.
		 */
		{
			int64_t next = until_ms(10);

			ret = wait_fd(fd, POLLOUT, next < limit ? next : limit);
			if (ret < 0)
				return ret;
		}
	}
}

/* One port stream, including the bytes following the last textual OK. */
static int fill(struct bl_mux *m, int64_t limit)
{
	ssize_t n;
	int ret;

	if (m->pos < m->end)
		return 1;
	for (;;) {
		ret = wait_fd(m->fd, POLLIN, limit);
		if (ret <= 0)
			return ret;
		n = read(m->fd, m->input, sizeof(m->input));
		if (n >= 0)
			break;
		if (errno != EINTR && errno != EAGAIN)
			return -errno;
		ret = remaining(limit);
		if (ret <= 0)
			return ret;
	}
	if (!n)
		return -ECONNRESET;
	m->pos = 0;
	m->end = (size_t)n;
	return 1;
}

static int chat(struct bl_mux *m, const char *command, bool mux)
{
	char tx[48], line[256];
	size_t n = 0;
	int ret;
	int64_t limit = until_ms(MUX_CHAT_MS);
	bool ready = false;

	/* A second completion already in the previous chunk cannot be
	 * associated with a command we have not yet sent.
	 */
	while (m->pos < m->end) {
		unsigned char c = m->input[m->pos++];

		if (c != '\r' && c != '\n')
			return -EPROTO;
	}
	ret = snprintf(tx, sizeof(tx), "%s\r", command);
	if (ret < 1 || (size_t)ret >= sizeof(tx))
		return -EINVAL;
	m->touched = true;
	ret = write_packet(m->fd, tx, (size_t)ret, limit, true);
	if (ret)
		return ret;
	for (;;) {
		unsigned char ch;

		ret = remaining(limit);
		if (ret <= 0)
			return ret < 0 ? ret : -ETIMEDOUT;
		ret = fill(m, limit);
		if (ret <= 0)
			return ret < 0 ? ret : -ETIMEDOUT;
		ch = m->input[m->pos++];
		if (ch != '\r' && ch != '\n') {
			if (ch < 32 || ch > 126 || n >= sizeof(line) - 1)
				return -EPROTO;
			line[n++] = (char)ch;
			continue;
		}
		if (!n)
			continue;
		line[n] = 0;
		n = 0;
		if (!strcmp(line, command))
			continue;
		if (mux && !strcmp(line, "+CMUX: READY")) {
			ready = true;
			continue;
		}
		if (!strcmp(line, "OK")) {
			if (mux && !ready) {
				/* Thumb +0xdf78..0xdfa8, old modem settle. */
				int64_t settle = until_ms(1000);

				while ((ret = remaining(settle)) > 0)
					if (poll(NULL, 0, ret) < 0 && errno != EINTR)
						return -errno;
				if (ret < 0)
					return ret;
			}
			return 0;
		}
		if (!strcmp(line, "ERROR") || !strncmp(line, "+CME ERROR", 10) ||
		    !strncmp(line, "+CMS ERROR", 10))
			return -EPROTO;
		/* Boot indications are not completions. Do not log them. */
		if (line[0] != '+')
			return -EPROTO;
	}
}

/* Reflected GSM FCS, same recurrence as the table at muxd +0x5030.
 * UIH protects the address, control and basic length octet(s) only.
 * UI also covers the information field on reception (+0xb11a).
 */
static unsigned char fcs(const unsigned char *buf, size_t n)
{
	unsigned char c = 0xff;
	size_t i;
	unsigned int j;

	for (i = 0; i < n; ++i) {
		c ^= buf[i];
		for (j = 0; j < 8; ++j)
			c = (unsigned char)((c >> 1) ^ ((c & 1U) ? 0xe0U : 0));
	}
	return (unsigned char)~c;
}

static int transmit(struct bl_mux *m, unsigned int dlci, unsigned char ctrl,
		    const unsigned char *buf, size_t len, int64_t limit,
		    bool control)
{
	unsigned char frame[BL_MUX_N1 + 7];
	size_t n = 4;
	int ret;

	if (dlci >= BL_MUX_DLCIS || len > BL_MUX_N1 || (len && !buf))
		return -EINVAL;
	frame[0] = FLAG;
	frame[1] = (unsigned char)((dlci << 2) | CR | EA);
	frame[2] = ctrl;
	frame[3] = (unsigned char)((len & 127U) << 1);
	if (len < 128)
		frame[3] |= EA;
	else
		frame[n++] = (unsigned char)(len >> 7);
	if (len)
		memcpy(frame + n, buf, len);
	frame[n + len] = fcs(frame + 1, n - 1);
	frame[n + len + 1] = FLAG;
	ret = write_packet(m->fd, frame, n + len + 2, limit, control);
	clear_bytes(frame, n + len + 2);
	if (!ret)
		m->tx_frames++;
	return ret;
}

static int command_frame(struct bl_mux *m, unsigned int dlci,
			 unsigned char ctrl, int64_t limit)
{
	return transmit(m, dlci, ctrl | PF, NULL, 0, limit, true);
}

static int unsupported(struct bl_mux *m, unsigned char type, int64_t limit)
{
	const unsigned char response[] = { MCC_NSC, 3, type };

	return transmit(m, 0, UIH, response, sizeof(response), limit, true);
}

/* MCC lengths have an EA bit on each octet. This is a different field
 * from the basic frame length. The BL8000 handles one MCC per frame.
 */
static int handle_mcc(struct bl_mux *m, unsigned char *p, size_t len,
		      unsigned char pf, int64_t limit)
{
	unsigned char type, *body;
	unsigned int id, n1, size;
	size_t h = 2;
	int ret;

	if (len < 2 || !(p[0] & EA))
		return -EBADMSG;
	type = (unsigned char)(p[0] & ~CR);
	size = p[1] >> 1;
	if (!(p[1] & EA)) {
		if (len < 3 || !(p[2] & EA) || !size)
			return -EBADMSG;
		size = (size << 7) | (p[2] >> 1);
		h++;
	}
	if (len - h != size)
		return -EBADMSG;
	body = p + h;
	if (!(p[0] & CR)) {
		/* A response never generates a response to a response. */
		if (type == MCC_CLD && m->stopping && !size)
			m->cld_ack = true;
		else if (type == MCC_CLD)
			return -ECONNRESET;
		else if (type == MCC_NSC && m->stopping)
			return -EOPNOTSUPP;
		return 0;
	}

	switch (type) {
	case MCC_MSC:
		if ((size != 2 && size != 3) || !(body[0] & EA) ||
		    !(body[size - 1] & EA))
			return -EBADMSG;
		id = body[0] >> 2;
		if (!permitted((int)id))
			return unsupported(m, p[0], limit);
		/* V.24 FC=1 stops transmission on this DLCI. Idempotent. */
		m->paused[id] = !!(body[1] & 2);
		break;
	case MCC_FCON:
	case MCC_FCOFF:
		if (size)
			return -EBADMSG;
		m->flow_off = type == MCC_FCOFF;
		break;
	case MCC_PN:
		if (size != 8)
			return -EBADMSG;
		id = body[0];
		n1 = (unsigned int)body[4] | ((unsigned int)body[5] << 8);
		/* No advanced mode, credit-based flow or larger frame sizes. */
		if (!permitted((int)id) || body[1] || body[7] || !n1)
			return unsupported(m, p[0], limit);
		if (n1 > BL_MUX_N1)
			n1 = BL_MUX_N1;
		body[4] = (unsigned char)n1;
		body[5] = (unsigned char)(n1 >> 8);
		m->n1[id] = (uint16_t)n1;
		break;
	case MCC_RLS:
		if (size != 2 || !(body[0] & EA))
			return -EBADMSG;
		break;
	case MCC_TEST:
		break;
	case MCC_CLD:
		if (size)
			return -EBADMSG;
		break;
	default:
		return unsupported(m, p[0], limit);
	}
	p[0] = type;
	ret = transmit(m, 0, (unsigned char)(UIH | (type == MCC_MSC ? pf : 0)),
		       p, len, limit, true);
	if (ret)
		return ret;
	if (type == MCC_CLD) {
		m->remote_closes++;
		if (!m->stopping)
			return -ECONNRESET;
		m->cld_ack = true;
	}
	return 0;
}

static int dispatch(struct bl_mux *m, int64_t limit)
{
	unsigned char *f = m->frame;
	unsigned int dlci = f[0] >> 2;
	unsigned char ctrl = (unsigned char)(f[1] & ~PF);
	enum bl_mux_channel_state state = m->state[dlci];
	size_t h = f[2] & EA ? 3 : 4;
	size_t n = m->need - h - 2;
	int ret;

	if (f[m->need - 1] != FLAG ||
	    f[m->need - 2] != fcs(f, h + (ctrl == UI ? n : 0)))
		return -EBADMSG;
	if (ctrl != UIH && ctrl != UI && n)
		return -EBADMSG;
	m->rx_frames++;
	switch (ctrl) {
	case UA:
		if (state == BL_MUX_OPENING)
			m->state[dlci] = BL_MUX_OPEN;
		else if (state == BL_MUX_CLOSING)
			m->state[dlci] = BL_MUX_CLOSED;
		else
			m->duplicate_ack++;
		return 0;
	case DM:
		if (state == BL_MUX_CLOSING) {
			m->state[dlci] = BL_MUX_CLOSED;
			return 0;
		}
		if (state == BL_MUX_OPENING) {
			m->state[dlci] = BL_MUX_REFUSED;
			m->refused++;
			return 0;
		}
		return state == BL_MUX_OPEN ? -ECONNRESET : 0;
	case SABM:
		/* An unsolicited restart of an established link invalidates
		 * outstanding transactions. Never adopt an unrequested DLCI.
		 */
		if (state == BL_MUX_OPEN)
			return -ECONNRESET;
		if (state != BL_MUX_OPENING || m->stopping)
			return command_frame(m, dlci, DM, limit);
		return command_frame(m, dlci, UA, limit);
	case DISC:
		if (state == BL_MUX_CLOSED || state == BL_MUX_REFUSED)
			return command_frame(m, dlci, DM, limit);
		ret = command_frame(m, dlci, UA, limit);
		if (ret)
			return ret;
		m->remote_closes++;
		m->state[dlci] = BL_MUX_CLOSED;
		return m->stopping ? 0 : -ECONNRESET;
	case UI:
	case UIH:
		if (state == BL_MUX_CLOSING && m->stopping)
			return 0;
		if (state == BL_MUX_OPENING && dlci)
			return -EPROTO;
		if (state != BL_MUX_OPEN && state != BL_MUX_OPENING)
			return command_frame(m, dlci, DM, limit);
		if (!n)
			return 0;
		if (!dlci)
			return handle_mcc(m, f + h, n, f[1] & PF, limit);
		if (!permitted((int)dlci) || n > m->n1[dlci])
			return -EPROTO;
		if (!m->stopping)
			m->receive(m->opaque, (int)dlci, f + h, n);
		return 0;
	default:
		return -EPROTO;
	}
}

/* A length-delimited basic frame may contain 0xf9 in either the payload
 * or FCS. Accept shared boundary flags and runs of fill flags. Never try
 * to recover an interrupted AT transaction by guessing a new boundary.
 */
static int feed(struct bl_mux *m, unsigned char byte, int64_t limit)
{
	unsigned int n;
	int ret;

	if (!m->used && byte == FLAG) {
		m->synced = true;
		return 0;
	}
	if (!m->synced)
		return byte == '\r' || byte == '\n' ? 0 : -EPROTO;
	if (!m->used) {
		if (!(byte & EA))
			return -EBADMSG;
		m->partial_deadline = until_ms(MUX_ACK_MS);
		if (m->partial_deadline < 0)
			return -EIO;
	}
	if (m->used >= sizeof(m->frame))
		return -EMSGSIZE;
	m->frame[m->used++] = byte;
	if (m->used == 3 && (m->frame[2] & EA))
		m->need = 3 + (m->frame[2] >> 1) + 2;
	if (m->used == 4 && !(m->frame[2] & EA)) {
		n = (m->frame[2] >> 1) + ((unsigned int)m->frame[3] << 7);
		if (n < 128 || n > BL_MUX_N1)
			return -EMSGSIZE;
		m->need = 4 + n + 2;
	}
	if (!m->need || m->used < m->need)
		return 0;
	ret = dispatch(m, limit);
	clear_bytes(m->frame, m->used);
	m->need = 0;
	m->used = 0;
	m->partial_deadline = 0;
	return ret;
}


static int failed(struct bl_mux *m, int error)
{
	if (!m->error)
		m->error = error;
	if (error == -EBADMSG || error == -EMSGSIZE || error == -EPROTO)
		m->bad_frames++;
	m->online = false;
	return m->error;
}

/* Read at most one kernel chunk per call. The caller controls fairness
 * with its own event loop. Partial frames retain their original deadline.
 */
static int pump(struct bl_mux *m, int64_t limit)
{
	uint64_t old = m->rx_frames;
	int64_t answer_limit;
	int ret;

	if (m->used && m->partial_deadline < limit)
		limit = m->partial_deadline;
	ret = fill(m, limit);
	if (ret < 0)
		return ret;
	if (m->used && remaining(m->partial_deadline) <= 0)
		return -ETIMEDOUT;
	if (!ret)
		return 0;
	answer_limit = until_ms(MUX_IO_MS);
	if (m->stopping && limit < answer_limit)
		answer_limit = limit;
	while (m->pos < m->end) {
		unsigned char byte = m->input[m->pos];

		m->input[m->pos++] = 0;
		ret = feed(m, byte, answer_limit);
		if (ret)
			return ret;
	}
	return (int)(m->rx_frames - old);
}

static int open_channel(struct bl_mux *m, unsigned int dlci)
{
	int64_t limit;
	int ret = 0;

	if (m->state[dlci] == BL_MUX_OPEN)
		return 0;
	if (m->state[dlci] == BL_MUX_REFUSED)
		return -ECONNREFUSED;
	if (m->state[dlci] != BL_MUX_CLOSED)
		return -EBUSY;
	/* Consume stale UA or DM before associating a new acknowledgement
	 * with SABM. Do not send over an incomplete frame.
	 */
	limit = until_ms(MUX_IO_MS);
	while (m->pos < m->end || m->used ||
	       (ret = wait_fd(m->fd, POLLIN, until_ms(0))) > 0) {
		ret = remaining(limit);
		if (ret <= 0)
			return failed(m, ret < 0 ? ret : -ETIMEDOUT);
		ret = pump(m, limit);
		if (ret < 0)
			return failed(m, ret);
	}
	if (ret < 0)
		return failed(m, ret);
	limit = until_ms(MUX_ACK_MS);
	m->state[dlci] = BL_MUX_OPENING;
	ret = command_frame(m, dlci, SABM, limit);
	if (ret)
		return failed(m, ret);
	while (m->state[dlci] == BL_MUX_OPENING) {
		ret = remaining(limit);
		if (ret <= 0)
			return failed(m, ret < 0 ? ret : -ETIMEDOUT);
		ret = pump(m, limit);
		if (ret < 0)
			return failed(m, ret);
	}
	if (m->state[dlci] == BL_MUX_REFUSED)
		return -ECONNREFUSED;
	return m->state[dlci] == BL_MUX_OPEN ? 0 : failed(m, -ENOLINK);
}

static int enter(struct bl_mux *m)
{
	if (!m)
		return -EINVAL;
	if (!m->owner || m->fd < 0)
		return -ENOTCONN;
	if (m->owner != getpid())
		return -EPERM;
	if (m->busy)
		return -EBUSY;
	if (m->error)
		return m->error;
	if (!m->online || m->state[0] != BL_MUX_OPEN)
		return -ENOLINK;
	m->busy = true;
	return 0;
}

static void release_port(struct bl_mux *m)
{
	if (m->fd >= 0)
		close(m->fd);
	m->fd = -1;
	m->owner = 0;
	m->busy = false;
	m->stopping = false;
	m->online = false;
	m->receive = NULL;
	m->opaque = NULL;
	m->pos = m->end = m->used = m->need = 0;
	memset(m->input, 0, sizeof(m->input));
	memset(m->frame, 0, sizeof(m->frame));
	memset(m->state, 0, sizeof(m->state));
}

int bl_mux_start(struct bl_mux *m, bl_mux_rx_fn rx, void *arg)
{
	unsigned int i;
	int ret;

	if (!m || !rx)
		return -EINVAL;
	if (m->owner)
		return -EBUSY;
	*m = (struct bl_mux)BL_MUX_INIT;
	ret = acquire_port();
	if (ret < 0)
		return failed(m, ret);
	m->fd = ret;
	m->owner = getpid();
	m->busy = true;
	m->receive = rx;
	m->opaque = arg;
	for (i = 0; i < BL_MUX_DLCIS; ++i)
		m->n1[i] = BL_MUX_N1;

	/* The stock 2-SIM muxd's fixed transport negotiation only. */
	ret = chat(m, "AT", false);
	if (!ret)
		ret = chat(m, "ATZ", false);
	if (!ret)
		ret = chat(m, "ATE0", false);
	if (!ret)
		ret = chat(m, "AT+CMUX=0,0,5,512", true);
	if (!ret)
		ret = open_channel(m, 0);
	if (ret) {
		if (!m->error)
			failed(m, ret);
		release_port(m);
		return ret;
	}
	m->online = true;
	m->busy = false;
	return 0;
}

int bl_mux_open(struct bl_mux *m, int dlci)
{
	int ret;

	if (dlci && !permitted(dlci))
		return -EINVAL;
	ret = enter(m);
	if (ret)
		return ret;
	ret = open_channel(m, (unsigned int)dlci);
	m->busy = false;
	return ret;
}

int bl_mux_read(struct bl_mux *m, int timeout_ms)
{
	int ret;

	if (timeout_ms < 0)
		return -EINVAL;
	ret = enter(m);
	if (ret)
		return ret;
	ret = pump(m, until_ms(timeout_ms));
	if (ret < 0)
		failed(m, ret);
	m->busy = false;
	return ret;
}

int bl_mux_write(struct bl_mux *m, int dlci, const void *data, size_t len)
{
	int ret;

	if (!permitted(dlci) || !data || !len)
		return -EINVAL;
	ret = enter(m);
	if (ret)
		return ret;
	if (m->state[dlci] != BL_MUX_OPEN)
		ret = -ENOTCONN;
	else if (len > m->n1[dlci])
		ret = -EMSGSIZE;
	else if (m->used && remaining(m->partial_deadline) <= 0)
		ret = failed(m, -ETIMEDOUT);
	else if (m->flow_off || m->paused[dlci] || m->used || m->pos < m->end)
		ret = -EAGAIN;
	else {
		/* Consume a previously delivered stop/reset before the next
		 * command. Do not invoke a callback inside the sender.
		 */
		ret = wait_fd(m->fd, POLLIN, until_ms(0));
		if (ret > 0)
			ret = -EAGAIN;
		else if (!ret)
			ret = transmit(m, (unsigned int)dlci, UIH, data, len,
				       until_ms(MUX_IO_MS), false);
		if (ret < 0 && ret != -EAGAIN)
			failed(m, ret);
	}
	m->busy = false;
	return ret;
}

static int close_channels(struct bl_mux *m)
{
	const unsigned char close_down[] = { MCC_CLD | CR, EA };
	int64_t limit = until_ms(MUX_STOP_MS);
	unsigned int i;
	int ret;

	m->stopping = true;
	for (i = 1; i < BL_MUX_DLCIS; ++i) {
		if (m->state[i] != BL_MUX_OPEN)
			continue;
		m->state[i] = BL_MUX_CLOSING;
		ret = command_frame(m, i, DISC, limit);
		if (ret)
			return ret;
	}
	for (i = 1; i < BL_MUX_DLCIS; ++i) {
		while (m->state[i] == BL_MUX_CLOSING) {
			ret = remaining(limit);
			if (ret <= 0)
				return ret < 0 ? ret : -ETIMEDOUT;
			ret = pump(m, limit);
			if (ret < 0)
				return ret;
			if (m->cld_ack || m->state[0] != BL_MUX_OPEN)
				return 0;
		}
	}
	ret = transmit(m, 0, UIH, close_down, sizeof(close_down), limit, true);
	if (ret)
		return ret;
	while (!m->cld_ack && m->state[0] == BL_MUX_OPEN) {
		ret = remaining(limit);
		if (ret <= 0)
			return ret < 0 ? ret : -ETIMEDOUT;
		ret = pump(m, limit);
		if (ret < 0)
			return ret;
	}
	return 0;
}

void bl_mux_stop(struct bl_mux *m)
{
	int ret;

	if (!m || !m->owner || m->busy)
		return;
	if (m->owner == getpid() && m->online && !m->error &&
	    m->state[0] == BL_MUX_OPEN) {
		m->busy = true;
		ret = close_channels(m);
		if (ret)
			failed(m, ret);
	}
	release_port(m);
}
