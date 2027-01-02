// SPDX-License-Identifier: GPL-2.0-only
/* Linux host test only, no device opens. The peer uses the stock EEA
 * muxd table on stdin, not the recurrence from the transport under test.
 */
#ifdef NDEBUG
#error This test requires assertions
#endif
#include "../alpine/mobile/bl_mux.c"
#include <assert.h>
#include <sys/socket.h>
#include <sys/wait.h>

static const unsigned char ids[] = {
	1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 26, 27, 42, 43, 44, 45,
	54, 55, 56, 57, 58, 59, 60, 61
};
static unsigned char table[256], sample[513];
static unsigned int callbacks;
static int channel;
static size_t length;

static unsigned char stock(const unsigned char *p, size_t n)
{
	unsigned char c = 255;

	while (n--)
		c = table[c ^ *p++];
	return (unsigned char)(255 - c);
}

static size_t frame(unsigned char *b, int dlci, int ctrl, int cr,
		    const void *p, size_t len)
{
	size_t h = len < 128 ? 4 : 5;

	assert(len <= 513 && dlci >= 0 && dlci < 64);
	b[0] = 0xf9;
	b[1] = dlci * 4 + (cr ? 3 : 1);
	b[2] = ctrl;
	b[3] = (len % 128) * 2 + (len < 128);
	if (h == 5)
		b[4] = len / 128;
	if (len)
		memcpy(b + h, p, len);
	b[h + len] = stock(b + 1, h - 1 + (ctrl == 3 ? len : 0));
	b[h + len + 1] = 0xf9;
	return h + len + 2;
}

static void expect(int fd, const void *expected, size_t n)
{
	unsigned char buf[1100];

	assert(read(fd, buf, sizeof(buf)) == (ssize_t)n);
	assert(memcmp(buf, expected, n) == 0);
}

static void send_bytes(int fd, const void *buf, size_t n)
{
	assert(write(fd, buf, n) == (ssize_t)n);
}

static void rx(void *opaque, int dlci, const unsigned char *buf, size_t n)
{
	assert(opaque == sample && dlci == channel && n == length);
	assert(!memcmp(buf, sample, n));
	++callbacks;
}

static int pair(struct bl_mux *m)
{
	int f[2];

	assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, f) == 0);
	assert(fcntl(f[0], F_SETFL, O_NONBLOCK) == 0);
	*m = (struct bl_mux) { .fd = f[0], .owner = getpid(),
			       .receive = rx, .opaque = sample };
	for (int i = 0; i < 64; ++i)
		m->n1[i] = 512;
	return f[1];
}

static void wait_ok(pid_t pid)
{
	int status;

	assert(waitpid(pid, &status, 0) == pid);
	assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void control(int peer, int dlci, int request, int reply)
{
	unsigned char b[520];
	size_t n = frame(b, dlci, request, 1, NULL, 0);

	expect(peer, b, n);
	n = frame(b, dlci, reply, 1, NULL, 0);
	send_bytes(peer, b, n);
}

static void roundtrip(int peer, struct bl_mux *m)
{
	static const size_t sizes[] = { 1, 2, 127, 128, 255, 256, 511, 512 };
	unsigned char b[1040];
	size_t n;

	for (int i = 0; i < 64; i++) {
		if (memchr(ids, i, sizeof(ids)))
			continue;
		assert(bl_mux_write(m, i, sample, 1) == -EINVAL);
		if (i)
			assert(bl_mux_open(m, i) == -EINVAL);
	}
	for (size_t i = 0; i < sizeof(ids); i++) {
		channel = ids[i];
		assert(bl_mux_write(m, channel, sample, 513) == -EMSGSIZE);
		for (size_t j = 0; j < sizeof(sizes)/sizeof(*sizes); j++) {
			unsigned int before = callbacks;
			size_t split = 2 + j % 4;

			length = sizes[j];
			assert(bl_mux_write(m, channel, sample, length) == 0);
			n = frame(b, channel, 0xef, 1, sample, length);
			expect(peer, b, n);
			n = frame(b, channel, 0xef, 0, sample, length);
			send_bytes(peer, b, split);
			assert(bl_mux_read(m, 2000) == 0 && before == callbacks);
			assert(bl_mux_write(m, channel, sample, 1) == -EAGAIN);
			send_bytes(peer, b + split, n - split);
			assert(bl_mux_read(m, 2000) == 1 && callbacks == before + 1);
		}
	}
	assert(callbacks == 24 * 8);
	/* Share a delimiter between a UIH and a UI frame. */
	n = frame(b, channel, 0xef, 0, sample, length);
	n += frame(b + n - 1, channel, 3, 0, sample, length) - 1;
	send_bytes(peer, b, n);
	assert(bl_mux_read(m, 2000) == 2 && callbacks == 194);
	for (int on = 0; on <= 1; on++) {
		unsigned char flow[] = { on ? 0xa3 : 0x63, 1 };

		n = frame(b, 0, 0xef, 0, flow, sizeof(flow));
		send_bytes(peer, b, n);
		assert(bl_mux_read(m, 2000) == 1 && m->flow_off == !on);
		flow[0] -= 2;
		n = frame(b, 0, 0xef, 1, flow, sizeof(flow));
		expect(peer, b, n);
		if (!on)
			assert(bl_mux_write(m, 1, sample, 1) == -EAGAIN);
	}
	assert(!m->bad_frames && !m->error);
}

static void session(void)
{
	static const char *const chat_req[] = {
		"AT", "ATZ", "ATE0", "AT+CMUX=0,0,5,512"
	};
	struct bl_mux m;
	int peer = pair(&m);
	pid_t pid = fork();

	assert(pid >= 0);
	if (!pid) {
		close(m.fd);
		for (int i = 0; i < 4; i++) {
			char buf[64];
			int n = snprintf(buf, sizeof(buf), "%s\r", chat_req[i]);

			assert(n > 0 && (size_t)n < sizeof(buf));
			expect(peer, buf, (size_t)n);
			if (i < 3)
				send_bytes(peer, buf, (size_t)n);
			else
				send_bytes(peer, "+CMUX: READY\r\n", 14);
			send_bytes(peer, "OK\r\n", 4);
		}
		control(peer, 0, 0x3f, 0x73);
		for (size_t i = 0; i < sizeof(ids); i++)
			control(peer, ids[i], 0x3f, 0x73);
		_exit(0);
	}
	for (int i = 0; i < 4; i++)
		assert(chat(&m, chat_req[i], i == 3) == 0);
	assert(open_channel(&m, 0) == 0);
	m.online = true;
	for (size_t i = 0; i < sizeof(ids); i++)
		assert(bl_mux_open(&m, ids[i]) == 0);
	wait_ok(pid);
	roundtrip(peer, &m);
	pid = fork();
	assert(pid >= 0);
	if (!pid) {
		unsigned char b[520], cld[] = { 0xc3, 1 };
		size_t n;

		close(m.fd);
		for (size_t i = 0; i < sizeof(ids); i++)
			control(peer, ids[i], 0x53, 0x73);
		n = frame(b, 0, 0xef, 1, cld, sizeof(cld));
		expect(peer, b, n);
		cld[0] = 0xc1;
		n = frame(b, 0, 0xef, 0, cld, sizeof(cld));
		send_bytes(peer, b, n);
		_exit(0);
	}
	bl_mux_stop(&m);
	assert(m.fd == -1 && !m.error && m.cld_ack);
	wait_ok(pid);
	close(peer);
}

static void failures(void)
{
	const int errors[] = { -ECONNRESET, -EBADMSG, -EMSGSIZE, -ETIMEDOUT, -ENOLINK };

	for (size_t i = 0; i < sizeof(errors)/sizeof(*errors); i++) {
		struct bl_mux m;
		int peer = pair(&m);
		unsigned char b[520];
		size_t n;

		m.online = true;
		m.state[0] = m.state[1] = BL_MUX_OPEN;
		m.state[2] = BL_MUX_OPENING;
		n = frame(b, 2, 0x1f, 1, NULL, 0);
		send_bytes(peer, b, n);
		assert(bl_mux_read(&m, 2000) == 1 && m.refused == 1);
		assert(bl_mux_open(&m, 2) == -ECONNREFUSED);
		if (i == 0) {
			n = frame(b, 1, 0x53, 0, NULL, 0);
			send_bytes(peer, b, n);
		} else if (i == 1) {
			n = frame(b, 1, 0xef, 0, sample, 511);
			b[n - 2] ^= 1;
			send_bytes(peer, b, n);
		} else if (i == 2) {
			n = frame(b, 1, 0xef, 0, sample, 513);
			send_bytes(peer, b, n);
		} else if (i == 3) {
			frame(b, 1, 0xef, 0, sample, 128);
			send_bytes(peer, b, 4);
			assert(bl_mux_read(&m, 2000) == 0);
			m.partial_deadline = now_ms() - 1;
		} else {
			close(peer);
			peer = -1;
		}
		assert(bl_mux_read(&m, 2000) == errors[i]);
		assert(!m.online && m.error == errors[i] && callbacks == 194);
		assert(bl_mux_write(&m, 1, sample, 1) == errors[i]);
		assert(bl_mux_read(&m, 0) == errors[i]);
		if (i == 0) {
			assert(m.remote_closes == 1);
			n = frame(b, 1, 0x73, 1, NULL, 0);
			expect(peer, b, n);
		}
		bl_mux_stop(&m);
		if (peer >= 0) {
			assert(read(peer, b, sizeof(b)) == 0);
			close(peer);
		}
	}
}

int main(void)
{
	alarm(35);
	assert(fread(table, 1, sizeof(table), stdin) == sizeof(table));
	assert(fgetc(stdin) == EOF && !ferror(stdin));
	for (size_t i = 0; i < sizeof(sample); i++)
		sample[i] = (unsigned char)(0xf9 + i);
	session();
	failures();
	puts("CMUX: AT setup, 24 DLCIs, 192 split UIH, UI, flow, close, refusal, "
	     "FCS, length, timeout and disconnect passed with a local peer");
	return 0;
}
