// SPDX-License-Identifier: GPL-2.0-only
/* Directly connected Ethernet clients only. The kernel validates IP and
 * UDP. Never accept a relay, execute a hook, trust a requested DNS/router,
 * or put a client's identifier, MAC or hostname in status or on disk.
 */
#define _GNU_SOURCE
#include "internal.h"
#include <arpa/inet.h>
#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum {
	DISCOVER = 1, OFFER, REQUEST, DECLINE, ACK, NAK, RELEASE,
	CLIENT = 68, SERVER = 67, OPTIONS = 240, MAX_REPLY = 548,
};
enum {
	MASK = 1, ROUTER = 3, DNS = 6, MTU = 26, REQUESTED = 50, LEASE = 51,
	OVERLOAD = 52, MESSAGE = 53, SERVER_ID = 54, CLIENT_ID = 61, END = 255,
};

struct client {
	uint32_t current, wanted, server;
	unsigned int type, id_len;
	const unsigned char *id;
};

struct dhcp_reply {
	unsigned char bytes[MAX_REPLY];
	uint32_t dest;
};

union packet_control {
	struct cmsghdr align;
	unsigned char bytes[CMSG_SPACE(sizeof(struct in_pktinfo))];
};

static uint32_t word(const unsigned char *p)
{
	uint32_t v;

	memcpy(&v, p, sizeof(v));
	return ntohl(v);
}

static bool parse(const unsigned char *p, size_t n, uint32_t src, struct client *c)
{
	size_t pos = OPTIONS;

	if (n <= OPTIONS || p[0] != 1 || p[1] != 1 || p[2] != 6 || p[3] ||
	    word(p + 16) || word(p + 20) || word(p + 24) ||
	    (p[28] & 1) || (!word(p + 28) && !p[32] && !p[33]) ||
	    word(p + 236) != UINT32_C(0x63825363))
		return false;
	c->current = word(p + 12);
	if (c->current != src || (src && (src < LAN_FIRST || src > LAN_LAST)))
		return false;
	while (pos < n) {
		unsigned int key = p[pos++], len;

		if (!key)
			continue;
		if (key == END)
			return c->type != 0;
		if (pos >= n)
			return false;
		len = p[pos++];
		if (len > n - pos)
			return false;
		switch (key) {
		case MESSAGE:
			if (len != 1 || c->type || !p[pos])
				return false;
			c->type = p[pos];
			break;
		case SERVER_ID:
			if (len != 4 || c->server || word(p + pos) != LAN_HOST)
				return false;
			c->server = LAN_HOST;
			break;
		case REQUESTED:
			if (len != 4 || c->wanted || !word(p + pos))
				return false;
			c->wanted = word(p + pos);
			break;
		case CLIENT_ID:
			if (len < 2 || c->id)
				return false;
			c->id = p + pos;
			c->id_len = len;
			break;
		case OVERLOAD: /* no alternate option area in sname/file */
			return false;
		}
		pos += len;
	}
	return false;
}

static void option(unsigned char *reply, size_t *pos, unsigned int key,
		   const void *data, unsigned int len)
{
	reply[(*pos)++] = key;
	reply[(*pos)++] = len;
	memcpy(reply + *pos, data, len);
	*pos += len;
}

static void option32(unsigned char *reply, size_t *pos, unsigned int key, uint32_t value)
{
	uint32_t net = htonl(value);

	option(reply, pos, key, &net, sizeof(net));
}

static size_t encode(struct dhcp_reply *out, const struct lan_mobile *m,
		     const unsigned char *p, const struct client *c,
		     unsigned char type, uint32_t addr)
{
	unsigned char *reply = out->bytes;
	size_t pos = OPTIONS;

	/* Bounds for one message, server ID, lease, mask, router, three DNS,
	 * MTU, a full-size client identifier (echoed verbatim) and END.
	 */
	_Static_assert(OPTIONS + 3 + 6 + 6 + 6 + 6 + 14 + 4 + 257 + 1 <= MAX_REPLY,
		       "DHCP reply must fit the minimum IPv4 datagram");
	if (c->id_len > 255 || (m->ifindex && (!m->count || m->count > 3)))
		return 0;
	*out = (struct dhcp_reply){
		.bytes = { 2, 1, 6 },
		.dest = c->current && type == ACK ? c->current : INADDR_BROADCAST,
	};
	memcpy(reply + 4, p + 4, 4);      /* xid */
	reply[10] = type == NAK ? 0x80 : p[10] & 0x80;
	memcpy(reply + 28, p + 28, 6);    /* chaddr */
	memcpy(reply + 236, p + 236, 4);  /* cookie */
	option(reply, &pos, MESSAGE, &type, 1);
	option32(reply, &pos, SERVER_ID, LAN_HOST);
	if (c->id)
		option(reply, &pos, CLIENT_ID, c->id, c->id_len);
	if (type != NAK) {
		uint32_t yiaddr = htonl(addr);

		memcpy(reply + 16, &yiaddr, sizeof(yiaddr));
		option32(reply, &pos, LEASE, LAN_LEASE);
		option32(reply, &pos, MASK, LAN_MASK);
		if (m->ifindex) {
			uint16_t mtu = htons(m->mtu);

			option32(reply, &pos, ROUTER, LAN_HOST);
			option(reply, &pos, DNS, m->nameservers, m->count * 4);
			option(reply, &pos, MTU, &mtu, sizeof(mtu));
		}
	}
	reply[pos++] = END;
	return pos < 300 ? 300 : pos;
}

static size_t dispatch(struct lan_state *s, const unsigned char *p, size_t len,
		       uint32_t src, int64_t now, struct dhcp_reply *out)
{
	struct client c = { 0 };
	struct lan_lease *lease;
	unsigned int i, match = LAN_COUNT, available = LAN_COUNT;
	uint32_t addr;

	if (!parse(p, len, src, &c))
		return 0;
	for (i = 0; i < LAN_COUNT; i++) {
		lease = &s->leases[i];
		if (lease->expires <= now) {
			*lease = (struct lan_lease){ 0 };
			if (available == LAN_COUNT || c.wanted == LAN_FIRST + i)
				available = i;
		} else if (!memcmp(lease->mac, p + 28, 6)) {
			match = i;
		}
	}
	if (c.type == DISCOVER) {
		if (c.current || c.server)
			return 0;
		if (match == LAN_COUNT)
			match = available;
		if (match == LAN_COUNT)
			return 0;
		lease = &s->leases[match];
		if (!lease->bound)
			lease->expires = now + 30;
		memcpy(lease->mac, p + 28, 6);
		return encode(out, &s->mobile, p, &c, OFFER, LAN_FIRST + match);
	}
	if (match == LAN_COUNT) {
		/* INIT-REBOOT for a different subnet. Stay silent about
		 * unknown assignments inside this subnet (RFC 2131 4.3.2).
		 */
		if (c.type == REQUEST && !c.current && c.wanted && !c.server &&
		    (c.wanted & LAN_MASK) != LAN_NET)
			return encode(out, &s->mobile, p, &c, NAK, 0);
		return 0;
	}
	lease = &s->leases[match];
	addr = LAN_FIRST + match;
	if (c.type == RELEASE && c.server && c.current == addr && !c.wanted) {
		*lease = (struct lan_lease){ 0 };
	} else if (c.type == DECLINE && c.server && !c.current && c.wanted == addr) {
		*lease = (struct lan_lease){ .expires = now + 60 };
	} else if (c.type == REQUEST) {
		if (c.current ? (c.server || c.wanted || !lease->bound) : !c.wanted)
			return 0;
		if ((c.current ? c.current : c.wanted) != addr)
			return encode(out, &s->mobile, p, &c, NAK, 0);
		lease->bound = true;
		lease->expires = now + LAN_LEASE;
		return encode(out, &s->mobile, p, &c, ACK, addr);
	}
	return 0;
}

static int deliver(struct lan_state *s, struct dhcp_reply *out, size_t len)
{
	union packet_control control = { 0 };
	struct sockaddr_in peer = {
		.sin_family = AF_INET, .sin_port = htons(CLIENT),
		.sin_addr.s_addr = htonl(out->dest),
	};
	struct in_pktinfo info = {
		.ipi_ifindex = s->link->ifindex, .ipi_spec_dst.s_addr = htonl(LAN_HOST),
	};
	struct iovec iov = { .iov_base = out->bytes, .iov_len = len };
	struct msghdr msg = {
		.msg_name = &peer, .msg_namelen = sizeof(peer),
		.msg_iov = &iov, .msg_iovlen = 1,
		.msg_control = control.bytes, .msg_controllen = sizeof(control.bytes),
	};
	struct cmsghdr *h = CMSG_FIRSTHDR(&msg);
	ssize_t n;

	/* No neighbour entry exists during initial acquisition. Broadcast
	 * initial replies without changing ARP tables. Pin both source and
	 * interface even if the local address disappears between checks.
	 */
	h->cmsg_level = IPPROTO_IP;
	h->cmsg_type = IP_PKTINFO;
	h->cmsg_len = CMSG_LEN(sizeof(info));
	memcpy(CMSG_DATA(h), &info, sizeof(info));
	n = sendmsg(s->sock, &msg, MSG_NOSIGNAL);
	if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == ENOBUFS))
		return 0;
	return n < 0 ? -errno : (size_t)n != len ? -EIO : 0;
}

int lan_dhcp_open(struct lan_state *s)
{
	const struct sockaddr_in local = { .sin_family = AF_INET, .sin_port = htons(SERVER) };
	const char *dev = s->link->name;
	int one = 1;

	s->sock = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_UDP);
	if (s->sock < 0)
		return -errno;
	if (setsockopt(s->sock, SOL_SOCKET, SO_BINDTODEVICE, dev, strlen(dev) + 1) ||
	    setsockopt(s->sock, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one)) ||
	    setsockopt(s->sock, IPPROTO_IP, IP_PKTINFO, &one, sizeof(one)) ||
	    bind(s->sock, (const struct sockaddr *)&local, sizeof(local)))
		return -errno;
	return wl_identify(dev, s->link->ifindex);
}

int lan_dhcp_read(struct lan_state *s, int64_t now)
{
	unsigned int budget;

	/* Bound work per owner iteration, including for malformed traffic. */
	for (budget = 0; budget < 16; budget++) {
		unsigned char packet[1500];
		union packet_control control;
		struct sockaddr_in src = { 0 };
		struct iovec iov = { .iov_base = packet, .iov_len = sizeof(packet) };
		struct msghdr msg = {
			.msg_name = &src, .msg_namelen = sizeof(src),
			.msg_iov = &iov, .msg_iovlen = 1,
			.msg_control = control.bytes, .msg_controllen = sizeof(control.bytes),
		};
		struct cmsghdr *h;
		struct in_pktinfo info;
		struct dhcp_reply out;
		size_t len;
		ssize_t n = recvmsg(s->sock, &msg, 0);
		int ret;

		if (n < 0)
			return errno == EAGAIN || errno == EINTR ? 0 : -errno;
		if (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC) ||
		    msg.msg_namelen != sizeof(src) || src.sin_family != AF_INET ||
		    src.sin_port != htons(CLIENT))
			continue;
		h = CMSG_FIRSTHDR(&msg);
		if (!h || h->cmsg_level != IPPROTO_IP || h->cmsg_type != IP_PKTINFO ||
		    h->cmsg_len != CMSG_LEN(sizeof(info)))
			continue;
		memcpy(&info, CMSG_DATA(h), sizeof(info));
		if (info.ipi_ifindex != s->link->ifindex ||
		    (ntohl(info.ipi_addr.s_addr) != INADDR_BROADCAST &&
		     ntohl(info.ipi_addr.s_addr) != LAN_HOST))
			continue;
		len = dispatch(s, packet, (size_t)n, ntohl(src.sin_addr.s_addr), now, &out);
		ret = len ? deliver(s, &out, len) : 0;
		wl_wipe(&out, sizeof(out));
		wl_wipe(packet, (size_t)n);
		if (ret)
			return ret;
	}
	return 0;
}
