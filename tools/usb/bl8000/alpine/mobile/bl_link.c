// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000 / 4.19.191. Single-owner provisioning of an existing raw CCMNI.
 * No shell, ioctl, sysctl, packet transmission, policy rules or global
 * address/route flush. The kernel supplies the immutable port identity.
 */
#include "bl_link.h"

#include <arpa/inet.h>
#include <errno.h>
#include <linux/if.h>
#include <linux/if_addr.h>
#include <linux/if_arp.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <poll.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

enum { V4, V6, LL6, NLOCAL };
enum { BUF_LEN = 65536, OP_MS = 1800, MTU_MAX = 1500 };
#define BIT_AT(i) (1U << (i))

_Static_assert(BL_PDN_V4 == BIT_AT(V4) && BL_PDN_V6 == BIT_AT(V6),
	       "PDN route mask must match the two routable address slots");

struct channel {
	int fd;
	uint32_t seq, port;
	int64_t until;
	unsigned char *rx;
	bool uncertain;
};

struct request {
	struct nlmsghdr h;
	union {
		struct ifinfomsg link;
		struct ifaddrmsg addr;
		struct rtmsg route;
	} u;
	unsigned char space[128];
};

struct plan {
	struct bl_link_address local[NLOCAL];
	int mtu;
};

struct snapshot {
	const struct bl_link *link;
	const struct plan *plan;
	int ifindex, mtu, mode;
	bool up, carrier, foreign, conflict, pending;
	unsigned int addresses, routes, defaults;
	struct ifa_cacheinfo stamps[NLOCAL];
};

typedef int (*reader)(const struct nlmsghdr *, struct snapshot *);

static int64_t now_ms(void)
{
	struct timespec t;

	if (clock_gettime(CLOCK_MONOTONIC, &t))
		return -1;
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int open_channel(struct channel *ch)
{
	struct sockaddr_nl addr = { .nl_family = AF_NETLINK };
	socklen_t len = sizeof(addr);
	int64_t now = now_ms();
	int ret;

	if (now < 0)
		return -errno;
	*ch = (struct channel){ .until = now + OP_MS };
	ch->fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK,
			NETLINK_ROUTE);
	if (ch->fd < 0)
		return -errno;
	if (bind(ch->fd, (struct sockaddr *)&addr, sizeof(addr)) ||
	    getsockname(ch->fd, (struct sockaddr *)&addr, &len)) {
		ret = -errno;
		goto fail;
	}
	if (len != sizeof(addr) || addr.nl_family != AF_NETLINK ||
	    !addr.nl_pid || addr.nl_groups) {
		ret = -EPROTO;
		goto fail;
	}
	ch->port = addr.nl_pid;
	ch->rx = malloc(BUF_LEN);
	if (ch->rx)
		return 0;
	ret = -ENOMEM;
fail:
	close(ch->fd);
	return ret;
}

static int finish(struct channel *ch, struct bl_link *link, int ret)
{
	if (ch->uncertain)
		link->uncertain = true;
	free(ch->rx);
	close(ch->fd);
	return ret;
}

static void start(struct request *r, uint16_t type, uint16_t flags, size_t bytes)
{
	memset(r, 0, sizeof(*r));
	r->h.nlmsg_type = type;
	r->h.nlmsg_flags = NLM_F_REQUEST | flags;
	r->h.nlmsg_len = NLMSG_LENGTH(bytes);
}

static int put(struct request *r, uint16_t type, const void *data, size_t len)
{
	size_t at = NLMSG_ALIGN(r->h.nlmsg_len);
	struct rtattr *a;

	if (at > sizeof(*r) || len > sizeof(r->space) ||
	    RTA_SPACE(len) > sizeof(*r) - at)
		return -E2BIG;
	a = (struct rtattr *)((unsigned char *)r + at);
	a->rta_type = type;
	a->rta_len = RTA_LENGTH(len);
	memcpy(RTA_DATA(a), data, len);
	r->h.nlmsg_len = at + RTA_SPACE(len);
	return 0;
}

static int walk(struct channel *ch, struct request *req, uint16_t expected,
		reader read_one, struct snapshot *snap)
{
	struct sockaddr_nl kernel = { .nl_family = AF_NETLINK };
	bool dump = read_one && (req->h.nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP;
	struct pollfd pfd = { .fd = ch->fd, .events = POLLIN };
	ssize_t n;
	int64_t now;

	now = now_ms();
	if (now < 0)
		return -errno;
	if (now >= ch->until)
		return -ETIMEDOUT;
	req->h.nlmsg_seq = ++ch->seq;
	req->h.nlmsg_pid = ch->port;
	n = sendto(ch->fd, req, req->h.nlmsg_len, 0,
		   (struct sockaddr *)&kernel, sizeof(kernel));
	if (n < 0)
		return -errno;
	/* A command that went on the wire is never retransmitted. */
	ch->uncertain = !read_one;
	if ((size_t)n != req->h.nlmsg_len)
		return -EIO;

	for (;;) {
		struct sockaddr_nl from = { 0 };
		struct iovec io = { .iov_base = ch->rx, .iov_len = BUF_LEN };
		struct msghdr m = {
			.msg_name = &from, .msg_namelen = sizeof(from),
			.msg_iov = &io, .msg_iovlen = 1,
		};
		size_t left;
		const unsigned char *cursor;
		int ret;

		now = now_ms();
		if (now < 0)
			return -errno;
		if (now >= ch->until)
			return -ETIMEDOUT;
		ret = poll(&pfd, 1, (int)(ch->until - now));
		if (ret < 0 && errno == EINTR)
			continue;
		if (ret < 0)
			return -errno;
		if (!ret)
			return -ETIMEDOUT;
		if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) ||
		    !(pfd.revents & POLLIN))
			return -EIO;
		n = recvmsg(ch->fd, &m, 0);
		if (n < 0 && (errno == EAGAIN || errno == EINTR))
			continue;
		if (n < 0)
			return -errno;
		if (!n || (m.msg_flags & (MSG_TRUNC | MSG_CTRUNC)))
			return -EMSGSIZE;
		if (m.msg_namelen != sizeof(from) || from.nl_family != AF_NETLINK ||
		    from.nl_pid || from.nl_groups)
			return -EPROTO;

		cursor = ch->rx;
		left = (size_t)n;
		while (left) {
			const struct nlmsghdr *h = (const struct nlmsghdr *)cursor;
			size_t step;

			if (left < NLMSG_HDRLEN || h->nlmsg_len < NLMSG_HDRLEN ||
			    h->nlmsg_len > left)
				return -EBADMSG;
			step = NLMSG_ALIGN(h->nlmsg_len);
			if (step > left || h->nlmsg_seq != ch->seq ||
			    (h->nlmsg_pid && h->nlmsg_pid != ch->port))
				return -EPROTO;
			if (h->nlmsg_flags & NLM_F_DUMP_INTR)
				return -EINTR;
			if (h->nlmsg_type == NLMSG_ERROR) {
				struct nlmsgerr e;

				if (h->nlmsg_len < NLMSG_LENGTH(sizeof(e)))
					return -EBADMSG;
				memcpy(&e, NLMSG_DATA(h), sizeof(e));
				if (e.msg.nlmsg_seq != ch->seq ||
				    e.msg.nlmsg_type != req->h.nlmsg_type ||
				    e.error > 0 || (read_one && !e.error))
					return -EPROTO;
				ch->uncertain = false;
				return e.error;
			}
			if (h->nlmsg_type == NLMSG_DONE) {
				int status = 0;

				if (!dump || step != left)
					return -EPROTO;
				if (h->nlmsg_len >= NLMSG_LENGTH(sizeof(status)))
					memcpy(&status, NLMSG_DATA(h), sizeof(status));
				else if (h->nlmsg_len != NLMSG_HDRLEN)
					return -EBADMSG;
				return status > 0 ? -EPROTO : status;
			}
			if (!read_one || h->nlmsg_type != expected)
				return -EPROTO;
			ret = read_one(h, snap);
			if (ret)
				return ret;
			if (!dump)
				return step == left ? 0 : -EPROTO;
			cursor += step;
			left -= step;
		}
	}
}

static int attrs(const void *data, size_t len, const struct rtattr **fields,
		 unsigned int max)
{
	const unsigned char *p = data;

	memset(fields, 0, (max + 1U) * sizeof(*fields));
	while (len) {
		const struct rtattr *a = (const struct rtattr *)p;
		unsigned int type;
		size_t step;

		if (len < sizeof(*a) || a->rta_len < RTA_LENGTH(0))
			return -EBADMSG;
		step = RTA_ALIGN(a->rta_len);
		if (step > len)
			return -EBADMSG;
		type = a->rta_type & NLA_TYPE_MASK;
		if (type && type <= max) {
			if (fields[type])
				return -EBADMSG;
			fields[type] = a;
		}
		len -= step;
		p += step;
	}
	return 0;
}

static bool bytes_of(const struct rtattr *a, size_t n)
{
	return a && RTA_PAYLOAD(a) == n;
}

static bool exact(const struct rtattr *a, const void *buf, size_t n)
{
	return bytes_of(a, n) && !memcmp(RTA_DATA(a), buf, n);
}

static bool get32(const struct rtattr *a, uint32_t *value)
{
	if (!bytes_of(a, sizeof(*value)))
		return false;
	memcpy(value, RTA_DATA(a), sizeof(*value));
	return true;
}

static int parse_mode(const struct rtattr *spec, int *mode)
{
	const struct rtattr *af[AF_INET6 + 1], *ip6[IFLA_INET6_MAX + 1];
	uint8_t v;
	int ret;

	*mode = -1;
	if (!spec)
		return 0;
	ret = attrs(RTA_DATA(spec), RTA_PAYLOAD(spec), af, AF_INET6);
	if (ret || !af[AF_INET6])
		return ret;
	ret = attrs(RTA_DATA(af[AF_INET6]), RTA_PAYLOAD(af[AF_INET6]),
		    ip6, IFLA_INET6_MAX);
	if (ret)
		return ret;
	if (!bytes_of(ip6[IFLA_INET6_ADDR_GEN_MODE], sizeof(v)))
		return -EOPNOTSUPP;
	memcpy(&v, RTA_DATA(ip6[IFLA_INET6_ADDR_GEN_MODE]), sizeof(v));
	if (v > IN6_ADDR_GEN_MODE_RANDOM)
		return -EOPNOTSUPP;
	*mode = v;
	return 0;
}

static int name_for(int id, char name[IFNAMSIZ])
{
	int n;

	if (id < 0 || id == 8 || id > 20)
		return -EXDEV;
	n = snprintf(name, IFNAMSIZ, "ccmni%d", id);
	return n < 0 || n >= IFNAMSIZ ? -EINVAL : 0;
}

static int read_device(const struct nlmsghdr *h, struct snapshot *s)
{
	const struct ifinfomsg *m = NLMSG_DATA(h);
	const struct rtattr *a[IFLA_MAX + 1];
	const struct bl_link *l = s->link;
	char name[IFNAMSIZ], port[IFNAMSIZ];
	uint32_t mtu, lo, hi, tx, rx, parent;
	uint8_t carrier;
	int n, ret;

	if (h->nlmsg_len < NLMSG_LENGTH(sizeof(*m)))
		return -EBADMSG;
	ret = attrs(IFLA_RTA(m), IFLA_PAYLOAD(h), a, IFLA_MAX);
	if (ret)
		return ret;
	ret = name_for(l->net_if, name);
	if (ret)
		return ret;
	n = snprintf(port, sizeof(port), "bl8000-md1-%u", (unsigned)l->net_if);
	if (n < 0 || (size_t)n >= sizeof(port))
		return -EINVAL;
	if (m->ifi_index <= 0 || (l->ifindex && m->ifi_index != l->ifindex) ||
	    m->ifi_type != ARPHRD_RAWIP || !(m->ifi_flags & IFF_NOARP) ||
	    (m->ifi_flags & (IFF_BROADCAST | IFF_LOOPBACK | IFF_SLAVE |
			     IFF_MASTER | IFF_POINTOPOINT)) ||
	    !exact(a[IFLA_IFNAME], name, strlen(name) + 1) ||
	    !exact(a[IFLA_PHYS_PORT_NAME], port, (size_t)n + 1) ||
	    a[IFLA_MASTER] || (a[IFLA_ADDRESS] && RTA_PAYLOAD(a[IFLA_ADDRESS])) ||
	    (a[IFLA_LINK] && (!get32(a[IFLA_LINK], &parent) ||
			       parent != (unsigned int)m->ifi_index)) ||
	    !get32(a[IFLA_NUM_TX_QUEUES], &tx) || tx != 2 ||
	    (a[IFLA_NUM_RX_QUEUES] &&
	     (!get32(a[IFLA_NUM_RX_QUEUES], &rx) || rx != 1)) ||
	    !get32(a[IFLA_MIN_MTU], &lo) || lo != 68 ||
	    !get32(a[IFLA_MAX_MTU], &hi) || hi != MTU_MAX ||
	    !get32(a[IFLA_MTU], &mtu) || mtu < lo || mtu > hi ||
	    !bytes_of(a[IFLA_CARRIER], sizeof(carrier)))
		return -EXDEV;
	memcpy(&carrier, RTA_DATA(a[IFLA_CARRIER]), sizeof(carrier));
	s->ifindex = m->ifi_index;
	s->up = !!(m->ifi_flags & IFF_UP);
	s->carrier = !!carrier;
	s->mtu = (int)mtu;
	return parse_mode(a[IFLA_AF_SPEC], &s->mode);
}

static int family(unsigned int slot)
{
	return slot == V4 ? AF_INET : AF_INET6;
}

static size_t width(unsigned int slot)
{
	return slot == V4 ? sizeof(struct in_addr) : sizeof(struct in6_addr);
}

static int read_address(const struct nlmsghdr *h, struct snapshot *s)
{
	const struct ifaddrmsg *m = NLMSG_DATA(h);
	const struct rtattr *a[IFA_MAX + 1], *local;
	const struct bl_link_address *owned;
	const struct bl_link *l = s->link;
	struct ifa_cacheinfo ci;
	unsigned int slot, i;
	uint32_t flags;
	int ret;

	if (h->nlmsg_len < NLMSG_LENGTH(sizeof(*m)))
		return -EBADMSG;
	if (m->ifa_family != AF_INET && m->ifa_family != AF_INET6)
		return 0;
	ret = attrs(IFA_RTA(m), IFA_PAYLOAD(h), a, IFA_MAX);
	if (ret)
		return ret;
	local = a[IFA_LOCAL] ? a[IFA_LOCAL] : a[IFA_ADDRESS];
	slot = m->ifa_family == AF_INET ? V4 : V6;
	if (!bytes_of(local, width(slot)))
		return -EBADMSG;
	if (m->ifa_index != (unsigned int)s->ifindex) {
		/* Never take a local address away from a different interface. */
		for (i = V4; i <= V6; i++) {
			const struct bl_link_address *p = s->plan ?
				&s->plan->local[i] : &l->local[i];

			if (p->present && exact(local, p->bytes, width(i)))
				s->conflict = true;
		}
		return 0;
	}
	if (slot == V6 && m->ifa_scope == RT_SCOPE_LINK)
		slot = LL6;
	owned = &l->local[slot];
	if (!owned->present || (s->addresses & BIT_AT(slot)) ||
	    !exact(local, owned->bytes, width(slot)) ||
	    !exact(a[IFA_ADDRESS], owned->bytes, width(slot)) ||
	    m->ifa_prefixlen != owned->prefix ||
	    m->ifa_scope != (slot == LL6 ? RT_SCOPE_LINK : RT_SCOPE_UNIVERSE) ||
	    (slot == V4 && !exact(a[IFA_LABEL], l->label, strlen(l->label) + 1)) ||
	    a[IFA_BROADCAST] || a[IFA_ANYCAST] ||
	    !get32(a[IFA_FLAGS], &flags) ||
	    !bytes_of(a[IFA_CACHEINFO], sizeof(ci))) {
		s->foreign = true;
		return 0;
	}
	memcpy(&ci, RTA_DATA(a[IFA_CACHEINFO]), sizeof(ci));
	if ((flags & ~(IFA_F_TENTATIVE | IFA_F_DADFAILED)) !=
	    (IFA_F_PERMANENT | IFA_F_NOPREFIXROUTE) ||
	    ci.ifa_valid != UINT32_MAX || ci.ifa_prefered != UINT32_MAX ||
	    (owned->stamped && (ci.cstamp != owned->created ||
				 ci.tstamp != owned->updated))) {
		s->foreign = true;
		return 0;
	}
	s->addresses |= BIT_AT(slot);
	s->stamps[slot] = ci;
	if (flags & IFA_F_DADFAILED)
		s->conflict = true;
	if (flags & IFA_F_TENTATIVE)
		s->pending = true;
	return 0;
}

static int has_nexthop(const struct rtattr *a, int index, bool *uses_link)
{
	const unsigned char *p;
	size_t len;

	if (!a)
		return 0;
	p = RTA_DATA(a);
	len = RTA_PAYLOAD(a);
	while (len) {
		const struct rtnexthop *nh = (const struct rtnexthop *)p;
		size_t step;

		if (len < sizeof(*nh) || nh->rtnh_len < sizeof(*nh))
			return -EBADMSG;
		step = RTNH_ALIGN(nh->rtnh_len);
		if (step > len)
			return -EBADMSG;
		if (nh->rtnh_ifindex == index)
			*uses_link = true;
		len -= step;
		p += step;
	}
	return 0;
}

/* Only these link-local kernel routes are consequences of our own
 * RTM_SETLINK/NEWADDR. Never issue DELROUTE for any of them. In 4.19
 * IFA_F_NOPREFIXROUTE suppresses the subnet route but IPv4 still creates
 * broadcast entries. With CONFIG_IPV6_MULTIPLE_TABLES=n the IPv6 local
 * table aliases main.
 */
static bool automatic_route(const struct snapshot *s, const struct rtmsg *r,
			    uint32_t table, const struct rtattr *dst)
{
	const struct bl_link *l = s->link;
	bool v4 = r->rtm_family == AF_INET;
	unsigned int i;

	if (!l->up || r->rtm_protocol != RTPROT_KERNEL ||
	    (table != RT_TABLE_LOCAL && (v4 || table != RT_TABLE_MAIN)))
		return false;
	if (!v4 && r->rtm_type == RTN_MULTICAST && r->rtm_dst_len == 8) {
		static const uint8_t multicast[16] = { 0xff };

		return exact(dst, multicast, sizeof(multicast));
	}
	if (r->rtm_dst_len != (v4 ? 32 : 128))
		return false;
	if (r->rtm_type == RTN_LOCAL) {
		for (i = V4; i < NLOCAL; i++)
			if ((s->addresses & BIT_AT(i)) &&
			    exact(dst, l->local[i].bytes, width(i)))
				return true;
	}
	if (r->rtm_type == RTN_BROADCAST && v4 &&
	    (s->addresses & BIT_AT(V4)) && l->local[V4].prefix > 0 &&
	    l->local[V4].prefix < 31) {
		uint32_t addr, mask;

		memcpy(&addr, l->local[V4].bytes, sizeof(addr));
		mask = htonl(UINT32_MAX << (32 - l->local[V4].prefix));
		addr &= mask;
		if (exact(dst, &addr, sizeof(addr)))
			return true;
		addr |= ~mask;
		return exact(dst, &addr, sizeof(addr));
	}
	return false;
}

static int read_route(const struct nlmsghdr *h, struct snapshot *s)
{
	const struct rtmsg *r = NLMSG_DATA(h);
	const struct rtattr *a[RTA_MAX + 1];
	const struct bl_link *l = s->link;
	const struct bl_link_address *planned;
	uint32_t table, oif = 0, metric = 0;
	unsigned int slot, bit;
	bool uses, is_default, own;
	int ret;

	if (h->nlmsg_len < NLMSG_LENGTH(sizeof(*r)))
		return -EBADMSG;
	if (r->rtm_family != AF_INET && r->rtm_family != AF_INET6)
		return 0;
	ret = attrs(RTM_RTA(r), RTM_PAYLOAD(h), a, RTA_MAX);
	if (ret)
		return ret;
	table = r->rtm_table;
	if ((a[RTA_TABLE] && !get32(a[RTA_TABLE], &table)) ||
	    (a[RTA_OIF] && !get32(a[RTA_OIF], &oif)) ||
	    (a[RTA_PRIORITY] && !get32(a[RTA_PRIORITY], &metric)))
		return -EBADMSG;
	uses = oif == (unsigned int)s->ifindex;
	ret = has_nexthop(a[RTA_MULTIPATH], s->ifindex, &uses);
	if (ret)
		return ret;
	slot = r->rtm_family == AF_INET ? V4 : V6;
	bit = BIT_AT(slot);
	planned = s->plan ? &s->plan->local[slot] : &l->local[slot];
	/* A policy rule might consult a different table after main. Do not
	 * add a default that would make its existing fallback unreachable. */
	is_default = !r->rtm_dst_len && table != RT_TABLE_LOCAL;
	own = is_default && table == RT_TABLE_MAIN && (l->routes & bit) &&
	      oif == (unsigned int)s->ifindex && metric == l->metric &&
	      r->rtm_protocol == RTPROT_STATIC && r->rtm_type == RTN_UNICAST &&
	      r->rtm_scope == (slot == V4 ? RT_SCOPE_LINK : RT_SCOPE_UNIVERSE) &&
	      !r->rtm_tos && !r->rtm_src_len && !a[RTA_GATEWAY] &&
	      !a[RTA_MULTIPATH] && !a[RTA_VIA] && !a[RTA_ENCAP] &&
	      !a[RTA_IIF] && !a[RTA_SRC] && !a[RTA_DST] && !a[RTA_FLOW] &&
	      !a[RTA_METRICS] && !a[RTA_EXPIRES] && !a[RTA_MARK] &&
	      !a[RTA_NEWDST] && !a[RTA_ENCAP_TYPE] &&
	      !(r->rtm_flags & RTM_F_CLONED) &&
	      l->local[slot].present &&
	      exact(a[RTA_PREFSRC], l->local[slot].bytes, width(slot));
	if (own) {
		if (s->routes & bit)
			return -EEXIST;
		s->routes |= bit;
	} else {
		if (is_default)
			s->defaults |= bit;
		if (uses && (a[RTA_MULTIPATH] ||
		    !automatic_route(s, r, table, a[RTA_DST])))
			s->foreign = true;
		if (!uses && planned->present &&
		    exact(a[RTA_PREFSRC], planned->bytes, width(slot)))
			s->foreign = true;
	}
	return 0;
}

static int device(struct channel *ch, struct snapshot *s)
{
	struct request r;
	char name[IFNAMSIZ];
	int ret;

	start(&r, RTM_GETLINK, 0, sizeof(r.u.link));
	r.u.link.ifi_index = s->link->ifindex;
	if (!r.u.link.ifi_index) {
		ret = name_for(s->link->net_if, name);
		if (ret)
			return ret;
		ret = put(&r, IFLA_IFNAME, name, strlen(name) + 1);
		if (ret)
			return ret;
	}
	return walk(ch, &r, RTM_NEWLINK, read_device, s);
}

/* All three reads must complete. Recheck the physical port at both ends
 * of the dump so a removed or renamed interface is never accepted.
 */
static int scan(struct channel *ch, const struct bl_link *l,
		const struct plan *plan, struct snapshot *s)
{
	struct snapshot last = { .link = l };
	struct request r;
	int ret;

	*s = (struct snapshot){ .link = l, .plan = plan };
	ret = device(ch, s);
	if (ret)
		return ret;
	start(&r, RTM_GETADDR, NLM_F_DUMP, sizeof(r.u.addr));
	ret = walk(ch, &r, RTM_NEWADDR, read_address, s);
	if (ret)
		return ret;
	start(&r, RTM_GETROUTE, NLM_F_DUMP, sizeof(r.u.route));
	ret = walk(ch, &r, RTM_NEWROUTE, read_route, s);
	if (ret)
		return ret;
	ret = device(ch, &last);
	if (ret)
		return ret;
	if (last.ifindex != s->ifindex || last.up != s->up ||
	    last.carrier != s->carrier || last.mtu != s->mtu ||
	    last.mode != s->mode)
		return -ESTALE;
	return 0;
}

enum change { CHANGE_UP, CHANGE_MTU, CHANGE_MODE };

static int change_link(struct channel *ch, struct bl_link *l,
		       enum change field, int value)
{
	/* 4.19 inet6_set_link_af walks AF_SPEC -> AF_INET6 -> u8 mode. */
	struct {
		struct rtattr family, mode;
		uint8_t value, pad[3];
	} spec = { 0 };
	struct request r;
	uint32_t mtu;
	int ret = 0;

	start(&r, RTM_SETLINK, NLM_F_ACK, sizeof(r.u.link));
	r.u.link.ifi_index = l->ifindex;
	switch (field) {
	case CHANGE_UP:
		r.u.link.ifi_change = IFF_UP;
		r.u.link.ifi_flags = value ? IFF_UP : 0;
		break;
	case CHANGE_MTU:
		mtu = value;
		ret = put(&r, IFLA_MTU, &mtu, sizeof(mtu));
		break;
	case CHANGE_MODE:
		spec.family.rta_type = AF_INET6;
		spec.family.rta_len = sizeof(spec);
		spec.mode.rta_type = IFLA_INET6_ADDR_GEN_MODE;
		spec.mode.rta_len = RTA_LENGTH(sizeof(spec.value));
		spec.value = value;
		ret = put(&r, IFLA_AF_SPEC, &spec, sizeof(spec));
		break;
	}
	if (!ret)
		ret = walk(ch, &r, 0, NULL, NULL);
	if (ret)
		return ret;
	switch (field) {
	case CHANGE_UP:
		l->up = !!value;
		break;
	case CHANGE_MTU:
		l->mtu = value;
		break;
	case CHANGE_MODE:
		l->mode = value;
		break;
	}
	return 0;
}

static int change_address(struct channel *ch, struct bl_link *l, unsigned int i,
			  const struct bl_link_address *add)
{
	const struct bl_link_address *p = add ? add : &l->local[i];
	struct request r;
	uint32_t flags = IFA_F_NOPREFIXROUTE;
	int ret;

	start(&r, add ? RTM_NEWADDR : RTM_DELADDR,
	      NLM_F_ACK | (add ? NLM_F_CREATE | NLM_F_EXCL : 0),
	      sizeof(r.u.addr));
	r.u.addr.ifa_index = l->ifindex;
	r.u.addr.ifa_family = family(i);
	r.u.addr.ifa_prefixlen = p->prefix;
	r.u.addr.ifa_scope = i == LL6 ? RT_SCOPE_LINK : RT_SCOPE_UNIVERSE;
	ret = put(&r, IFA_ADDRESS, p->bytes, width(i));
	if (!ret && i == V4)
		ret = put(&r, IFA_LOCAL, p->bytes, width(i));
	if (!ret && i == V4)
		ret = put(&r, IFA_LABEL, l->label, strlen(l->label) + 1);
	if (!ret && add)
		ret = put(&r, IFA_FLAGS, &flags, sizeof(flags));
	if (!ret)
		ret = walk(ch, &r, 0, NULL, NULL);
	if (!ret)
		l->local[i] = add ? *add : (struct bl_link_address){ 0 };
	return ret;
}

/* Raw IP transmits the L3 packet directly to the modem. The bearer is
 * not an Ethernet link. No ARP gateway, gateway host route or RA proxy.
 */
static int change_default(struct channel *ch, struct bl_link *l, unsigned int i,
			  bool add)
{
	struct request r;
	uint32_t oif = l->ifindex;
	int ret;

	start(&r, add ? RTM_NEWROUTE : RTM_DELROUTE,
	      NLM_F_ACK | (add ? NLM_F_CREATE | NLM_F_EXCL : 0),
	      sizeof(r.u.route));
	r.u.route.rtm_family = family(i);
	r.u.route.rtm_type = RTN_UNICAST;
	r.u.route.rtm_table = RT_TABLE_MAIN;
	r.u.route.rtm_protocol = RTPROT_STATIC;
	r.u.route.rtm_scope = i == V4 ? RT_SCOPE_LINK : RT_SCOPE_UNIVERSE;
	ret = put(&r, RTA_OIF, &oif, sizeof(oif));
	if (!ret)
		ret = put(&r, RTA_PRIORITY, &l->metric, sizeof(l->metric));
	if (!ret)
		ret = put(&r, RTA_PREFSRC, l->local[i].bytes, width(i));
	if (!ret)
		ret = walk(ch, &r, 0, NULL, NULL);
	if (!ret) {
		if (add)
			l->routes |= BIT_AT(i);
		else
			l->routes &= ~BIT_AT(i);
	}
	return ret;
}

static int validate(const struct bl_link *l, const struct bl_pdn_context *c)
{
	if (!c || !l)
		return -EINVAL;
	if (l->closing || l->cleared || c->released)
		return -ESTALE;
	if (l->uncertain)
		return -EUCLEAN;
	if (!c->candidate || !c->have_ifst)
		return -EAGAIN;
	if (c->aid < 0 || c->trans_id < 0 ||
	    c->trans_id % 100 != c->net_if ||
	    c->net_if == 8 || c->net_if > 20)
		return -EXDEV;
	if (l->ifindex &&
	    (l->net_if != c->net_if || l->aid != c->aid ||
	     l->trans_id != c->trans_id || l->family != c->family))
		return -EXDEV;
	if (c->family < BL_PDN_V4 || c->family > BL_PDN_V4V6 ||
	    (c->ip.have_v4 && !(c->family & BL_PDN_V4)) ||
	    ((c->ip.have_v6 || c->ip.have_ll6) && !(c->family & BL_PDN_V6)))
		return -EAFNOSUPPORT;
	if (!c->ip.have_v4 && !c->ip.have_v6 && !c->ip.have_ll6)
		return -EAGAIN;
	return 0;
}

static int ipv4_plan(struct bl_link_address *p, const struct bl_pdn_ip *ip)
{
	uint32_t addr = ntohl(ip->v4.s_addr);
	int prefix = ip->prefix4 == -1 ? 32 : ip->prefix4;
	uint32_t mask;

	if (prefix < 1 || prefix > 32)
		return -ERANGE;
	if (!(addr >> 24) || (addr >> 24) == 127 || (addr >> 24) >= 224 ||
	    (addr >> 16) == 0xa9fe)
		return -EADDRNOTAVAIL;
	/* Protect the separate USB management /30, including broadcast
	 * and network addresses created by the IPv4 notifier. */
	mask = UINT32_MAX << (32 - (prefix > 30 ? 30 : prefix));
	if (!((addr ^ UINT32_C(0xc0a84d00)) & mask))
		return -EADDRINUSE;
	memcpy(p->bytes, &ip->v4, sizeof(ip->v4));
	p->prefix = prefix;
	p->present = true;
	return 0;
}

static int ipv6_plan(struct bl_link_address *p, const struct in6_addr *v,
		     int prefix, bool link_local)
{
	if (prefix == -1)
		prefix = 64;
	if (prefix < 1 || prefix > 128)
		return -ERANGE;
	if (IN6_IS_ADDR_UNSPECIFIED(v) || IN6_IS_ADDR_MULTICAST(v) ||
	    IN6_IS_ADDR_LOOPBACK(v) || IN6_IS_ADDR_V4MAPPED(v) ||
	    (bool)IN6_IS_ADDR_LINKLOCAL(v) != link_local)
		return -EADDRNOTAVAIL;
	memcpy(p->bytes, v, sizeof(*v));
	p->prefix = prefix;
	p->present = true;
	return 0;
}

static int make_plan(struct plan *p, const struct bl_pdn_context *c,
		     int original_mtu)
{
	const struct bl_pdn_ip *ip = &c->ip;
	bool has6 = ip->have_v6 || ip->have_ll6;
	int generic, v4, v6, ret = 0;

	*p = (struct plan){ 0 };
	if (ip->have_v4)
		ret = ipv4_plan(&p->local[V4], ip);
	if (!ret && ip->have_v6)
		ret = ipv6_plan(&p->local[V6], &ip->v6, ip->prefix6, false);
	if (!ret && ip->have_ll6)
		ret = ipv6_plan(&p->local[LL6], &ip->ll6, ip->prefix_ll6, true);
	if (ret)
		return ret;
	if (c->mtu < -1 || c->mtu > MTU_MAX || (c->mtu > 0 && c->mtu < 68) ||
	    c->mtu4 < -1 || c->mtu6 < -1)
		return -EMSGSIZE;
	generic = c->mtu > 0 ? c->mtu : original_mtu;
	v4 = c->mtu4 > 0 ? c->mtu4 : generic;
	v6 = c->mtu6 > 0 ? c->mtu6 : generic;
	if ((ip->have_v4 && (v4 < 68 || v4 > MTU_MAX)) ||
	    (has6 && (v6 < 1280 || v6 > MTU_MAX)))
		return -EMSGSIZE;
	/* One netdevice MTU. Use the lower confirmed ceiling for a
	 * dual-stack bearer. A missing per-family value uses EPDN new.
	 */
	p->mtu = ip->have_v4 ? v4 : v6;
	if (has6 && v6 < p->mtu)
		p->mtu = v6;
	return has6 && p->mtu < 1280 ? -EMSGSIZE : 0;
}

static int acquire(struct channel *ch, struct bl_link *l,
		   const struct bl_pdn_context *c, struct plan *p)
{
	struct bl_link next = {
		.net_if = c->net_if, .aid = c->aid, .trans_id = c->trans_id,
		.family = c->family,
	};
	struct snapshot s;
	uint32_t cookie;
	int ret, len;

	ret = make_plan(p, c, MTU_MAX);
	if (!ret)
		ret = scan(ch, &next, p, &s);
	if (ret)
		return ret;
	if (s.up || s.carrier || s.foreign || s.addresses || s.routes)
		return -EBUSY;
	if (s.conflict)
		return -EADDRINUSE;
	ret = make_plan(p, c, s.mtu);
	if (ret)
		return ret;
	next.ifindex = s.ifindex;
	next.mtu = next.original_mtu = s.mtu;
	next.mode = next.original_mode = s.mode;
	/* The label and metric are local ownership discriminators. Neither
	 * is a credential. The label fits IFNAMSIZ even for ccmni20. */
	cookie = ((uint32_t)ch->until ^ (ch->port * UINT32_C(2654435761)) ^
		  (uint32_t)c->trans_id) & UINT32_C(0x00ffffff);
	next.metric = UINT32_C(0x01000000) | cookie;
	len = snprintf(next.label, sizeof(next.label), "ccmni%u:%06x",
		       (unsigned int)next.net_if, (unsigned int)cookie);
	if (len < 0 || (size_t)len >= sizeof(next.label))
		return -EINVAL;
	*l = next;
	return 0;
}

static unsigned int owned_mask(const struct bl_link *l)
{
	unsigned int i, mask = 0;

	for (i = 0; i < NLOCAL; i++)
		if (l->local[i].present)
			mask |= BIT_AT(i);
	return mask;
}

/* The 4.19 raw-IP device has IFF_NOARP. IPv6 address readiness can
 * still complete asynchronously after the netlink ACK. Wait only for
 * our own tentative address, never set NODAD or accept a failed DAD.
 */
static int current(struct channel *ch, struct bl_link *l, const struct plan *p)
{
	struct snapshot s;
	unsigned int i, retry = 0;
	int ret;

	for (;;) {
		ret = scan(ch, l, p, &s);
		if (ret)
			return ret;
		if (s.foreign)
			return -EBUSY;
		if (s.addresses != owned_mask(l) || s.routes != l->routes ||
		    s.up != l->up || s.mtu != l->mtu || s.mode != l->mode)
			return -ESTALE;
		if (s.carrier != s.up)
			return -ENETDOWN;
		if (s.defaults & l->routes)
			return -EEXIST;
		for (i = 0; i < NLOCAL; i++) {
			struct bl_link_address *a = &l->local[i];

			if (a->present && !a->stamped) {
				a->created = s.stamps[i].cstamp;
				a->updated = s.stamps[i].tstamp;
				a->stamped = true;
			}
		}
		if (s.conflict)
			return -EADDRINUSE;
		if (!s.pending)
			return 0;
		if (++retry > 20)
			return -EAGAIN;
		{
			const struct timespec delay = { .tv_nsec = 10000000 };

			if (nanosleep(&delay, NULL))
				return -errno;
		}
	}
}

static int report(struct bl_link *l, struct bl_eif_link *out)
{
	const struct bl_link_address *a = l->local;
	struct bl_eif_link v = {
		.net_if = l->net_if, .up = l->up, .mtu = l->mtu,
		.cleared = l->cleared, .expected_mtu = l->up ? l->mtu : 0,
		.ip = { .prefix4 = -1, .prefix6 = -1, .prefix_ll6 = -1 },
	};

	if (l->cleared) {
		if (l->up || owned_mask(l) || l->routes ||
		    l->mtu != l->original_mtu || l->mode != l->original_mode)
			return -EBUSY;
	} else if (!l->configured || !l->up || !owned_mask(l)) {
		return -EAGAIN;
	}
	if (a[V4].present) {
		v.ip.have_v4 = true;
		v.ip.prefix4 = a[V4].prefix;
		memcpy(&v.ip.v4, a[V4].bytes, sizeof(v.ip.v4));
	}
	if (a[V6].present) {
		v.ip.have_v6 = true;
		v.ip.prefix6 = a[V6].prefix;
		memcpy(&v.ip.v6, a[V6].bytes, sizeof(v.ip.v6));
	}
	if (a[LL6].present) {
		v.ip.have_ll6 = true;
		v.ip.prefix_ll6 = a[LL6].prefix;
		memcpy(&v.ip.ll6, a[LL6].bytes, sizeof(v.ip.ll6));
	}
	v.verified = true;
	*out = v;
	return 0;
}

static int compare_plan(const struct bl_link *l, const struct plan *p,
			bool final)
{
	unsigned int i;

	/* NETDEV_CHANGEMTU can destroy or create inet6_dev when crossing
	 * 1280. Do not make an irreversible change to an existing setup.
	 */
	if ((l->original_mode >= 0 && p->mtu < 1280) ||
	    (l->original_mtu < 1280 && p->mtu >= 1280))
		return -EMSGSIZE;
	if (l->original_mode < 0 &&
	    (p->local[V6].present || p->local[LL6].present))
		return -EAFNOSUPPORT;
	if (final && l->mtu != p->mtu)
		return -ESTALE;
	for (i = 0; i < NLOCAL; i++) {
		const struct bl_link_address *a = &l->local[i];
		const struct bl_link_address *b = &p->local[i];

		/* A prefix refinement may replace our own address before
		 * installing routes. An unrelated address is never adopted.
		 */
		if (a->present && (!b->present ||
				   memcmp(a->bytes, b->bytes, width(i))))
			return -ESTALE;
		if ((final || (l->routes & BIT_AT(i))) &&
		    (a->present != b->present ||
		     (a->present && a->prefix != b->prefix)))
			return -ESTALE;
	}
	return 0;
}

static int provision(struct channel *ch, struct bl_link *l,
		     const struct bl_pdn_context *c, struct bl_eif_link *out)
{
	struct plan p;
	unsigned int i;
	int ret;

	ret = l->ifindex ? make_plan(&p, c, l->original_mtu) :
		acquire(ch, l, c, &p);
	if (!ret)
		ret = compare_plan(l, &p, false);
	if (!ret)
		ret = current(ch, l, &p);
	if (ret)
		return ret;
	l->configured = false;
	/* Prevent a synthetic EUI-64 from the zero-length RAWIP MAC.
	 * Never enable IPv6 when the interface did not expose IPv6.
	 */
	if (l->mode >= 0 && l->mode != IN6_ADDR_GEN_MODE_NONE) {
		ret = change_link(ch, l, CHANGE_MODE, IN6_ADDR_GEN_MODE_NONE);
		if (!ret)
			ret = current(ch, l, &p);
		if (ret)
			return ret;
	}
	if (l->mtu != p.mtu) {
		ret = change_link(ch, l, CHANGE_MTU, p.mtu);
		if (!ret)
			ret = current(ch, l, &p);
		if (ret)
			return ret;
	}
	if (!l->up) {
		ret = change_link(ch, l, CHANGE_UP, 1);
		if (!ret)
			ret = current(ch, l, &p);
		if (ret)
			return ret;
	}
	for (i = 0; i < NLOCAL; i++) {
		if (!p.local[i].present ||
		    (l->local[i].present && l->local[i].prefix == p.local[i].prefix))
			continue;
		if (l->local[i].present) {
			ret = change_address(ch, l, i, NULL);
			if (!ret)
				ret = current(ch, l, &p);
			if (ret)
				return ret;
		}
		ret = change_address(ch, l, i, &p.local[i]);
		if (!ret)
			ret = current(ch, l, &p);
		if (ret)
			return ret;
	}
	ret = compare_plan(l, &p, true);
	if (ret)
		return ret;
	l->configured = true;
	return report(l, out);
}

int bl_link_apply(struct bl_link *l, const struct bl_pdn_context *c,
		  struct bl_eif_link *out)
{
	struct channel ch;
	int ret;

	if (!out)
		return -EINVAL;
	*out = (struct bl_eif_link){ 0 };
	ret = validate(l, c);
	if (!ret)
		ret = open_channel(&ch);
	if (ret)
		return ret;
	ret = provision(&ch, l, c, out);
	return finish(&ch, l, ret);
}

int bl_link_verify(struct bl_link *l, struct bl_eif_link *out)
{
	struct channel ch;
	int ret;

	if (!out)
		return -EINVAL;
	*out = (struct bl_eif_link){ 0 };
	if (!l || !l->ifindex)
		return -ENODATA;
	if (l->uncertain)
		return -EUCLEAN;
	if (l->closing && !l->cleared)
		return -ESHUTDOWN;
	ret = open_channel(&ch);
	if (ret)
		return ret;
	ret = current(&ch, l, NULL);
	if (!ret)
		ret = report(l, out);
	return finish(&ch, l, ret);
}

int bl_link_routes(struct bl_link *l, const struct bl_pdn_context *c)
{
	struct channel ch;
	struct plan p;
	struct snapshot s;
	unsigned int i, want;
	int ret;

	ret = validate(l, c);
	if (ret)
		return ret;
	if (!l->configured || !l->ifindex || !l->up)
		return -ENETDOWN;
	ret = bl_pdn_ready(c, BL_PDN_ANY);
	if (!ret)
		ret = make_plan(&p, c, l->original_mtu);
	if (!ret)
		ret = compare_plan(l, &p, true);
	if (ret)
		return ret;
	/* A link-local IPv6 address alone is not an external route. */
	want = owned_mask(l) & (BIT_AT(V4) | BIT_AT(V6));
	if (!want)
		return -EADDRNOTAVAIL;
	ret = open_channel(&ch);
	if (ret)
		return ret;
	ret = current(&ch, l, &p);
	for (i = V4; !ret && i <= V6; i++) {
		if (!(want & BIT_AT(i)) || (l->routes & BIT_AT(i)))
			continue;
		/* No existing default may be hidden, including one in the
		 * fall-through default table. Never use NLM_F_REPLACE.
		 */
		ret = scan(&ch, l, &p, &s);
		if (!ret && (s.defaults & want))
			ret = -EEXIST;
		if (!ret && (s.foreign || s.conflict || s.pending || !s.up ||
		    !s.carrier || s.mtu != l->mtu || s.mode != l->mode ||
		    s.addresses != owned_mask(l) || s.routes != l->routes))
			ret = -ESTALE;
		if (!ret)
			ret = change_default(&ch, l, i, true);
		if (!ret)
			ret = current(&ch, l, &p);
	}
	if (!ret && l->routes != want)
		ret = -ESTALE;
	return finish(&ch, l, ret);
}

/* Stop is not a second application attempt. Lost state may already
 * have been removed by the kernel. A changed owner, address stamp,
 * device, mode or third-party route forbids destructive reconciliation.
 */
static int reconcile(struct channel *ch, struct bl_link *l)
{
	struct snapshot s;
	unsigned int i;
	int ret = scan(ch, l, NULL, &s);

	if (ret)
		return ret;
	if (s.foreign || (s.up && !l->up) || (!s.up && s.carrier))
		return -EBUSY;
	if ((s.mtu != l->mtu && s.mtu != l->original_mtu) ||
	    (s.mode != l->mode && s.mode != l->original_mode))
		return -ESTALE;
	for (i = 0; i < NLOCAL; i++) {
		struct bl_link_address *a = &l->local[i];

		/* A route may briefly outlive its source. Retain the
		 * matching RTA_PREFSRC bytes for its guarded deletion.
		 */
		if (!((s.addresses | s.routes) & BIT_AT(i)))
			*a = (struct bl_link_address){ 0 };
		else if (!a->stamped)
			return -EUCLEAN;
	}
	l->routes &= s.routes;
	l->up = s.up;
	l->mtu = s.mtu;
	l->mode = s.mode;
	return 0;
}

static int rollback(struct channel *ch, struct bl_link *l, struct bl_eif_link *out)
{
	int i, ret;

	/* Re-check the full inventory before EACH delete. In particular
	 * inet_del_ifa can drop secondary IPv4 addresses with a primary,
	 * and DOWN can flush external routes. Never rely on a stale list.
	 */
	ret = reconcile(ch, l);
	if (ret)
		return ret;
	for (i = V6; i >= V4; i--) {
		if (!(l->routes & BIT_AT(i)))
			continue;
		ret = change_default(ch, l, i, false);
		if (!ret)
			ret = reconcile(ch, l);
		if (ret)
			return ret;
	}
	for (i = LL6; i >= V4; i--) {
		if (!l->local[i].present)
			continue;
		ret = change_address(ch, l, (unsigned int)i, NULL);
		if (!ret)
			ret = reconcile(ch, l);
		if (ret)
			return ret;
	}
	if (l->up) {
		ret = change_link(ch, l, CHANGE_UP, 0);
		if (!ret)
			ret = reconcile(ch, l);
		if (ret)
			return ret;
	}
	if (l->mtu != l->original_mtu) {
		ret = change_link(ch, l, CHANGE_MTU, l->original_mtu);
		if (!ret)
			ret = reconcile(ch, l);
		if (ret)
			return ret;
	}
	if (l->mode != l->original_mode) {
		ret = change_link(ch, l, CHANGE_MODE, l->original_mode);
		if (!ret)
			ret = reconcile(ch, l);
		if (ret)
			return ret;
	}
	ret = current(ch, l, NULL);
	if (ret)
		return ret;
	l->uncertain = false;
	l->cleared = true;
	return report(l, out);
}

int bl_link_clear(struct bl_link *l, struct bl_eif_link *out)
{
	struct channel ch;
	int ret;

	if (!out)
		return -EINVAL;
	*out = (struct bl_eif_link){ 0 };
	if (!l)
		return -EINVAL;
	if (!l->ifindex)
		return 0;
	if (l->cleared)
		return bl_link_verify(l, out);
	l->configured = false;
	l->closing = true;
	ret = open_channel(&ch);
	if (ret)
		return ret;
	ret = rollback(&ch, l, out);
	return finish(&ch, l, ret);
}
