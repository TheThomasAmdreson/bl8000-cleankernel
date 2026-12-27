// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000 STATION IPv4 receipts, derived from the existing native
 * mobile/bl_link.c rtnetlink transport. Never replace an address or
 * route. The USB management /30 is reserved even when unplugged.
 */
#define _GNU_SOURCE
#include "wlan.h"
#include <fcntl.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/statfs.h>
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

enum { BUF_LEN = 65536, OP_MS = 1800 };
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

struct snapshot {
	const struct wl_link *link;
	bool up, carrier, foreign, overlap, existing_default, address;
	unsigned int routes;
	struct ifa_cacheinfo stamps;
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

static int finish(struct channel *ch, int ret)
{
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

/* Shared by the cellular owner only for the installation transaction.
 * Do not hold this across a modem, supplicant or DHCP handshake.
 */
int wl_network_lock(void)
{
	struct stat st;
	struct statfs fs;
	int fd, err;

	if (lstat("/run/bl8000", &st) || !S_ISDIR(st.st_mode) ||
	    st.st_uid || (st.st_mode & 0022))
		return -EPERM;
	fd = open(WL_NET_LOCK, O_RDWR | O_NONBLOCK | O_CREAT | O_CLOEXEC |
		  O_NOFOLLOW, 0600);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid ||
	    st.st_nlink != 1 || (st.st_mode & 0077) ||
	    fstatfs(fd, &fs) || (unsigned long)fs.f_type != 0x01021994UL) {
		close(fd);
		return -EPERM;
	}
	if (flock(fd, LOCK_EX | LOCK_NB)) {
		err = errno;
		close(fd);
		return err == EWOULDBLOCK ? -EBUSY : -err;
	}
	return fd;
}

static int link_info(const struct nlmsghdr *h, struct snapshot *s)
{
	const struct ifinfomsg *m = NLMSG_DATA(h);
	const struct wl_link *l = s->link;
	const struct rtattr *a[IFLA_MAX + 1];
	uint32_t parent;
	uint8_t carrier;
	int ret;

	if (h->nlmsg_len < NLMSG_LENGTH(sizeof(*m)))
		return -EBADMSG;
	ret = attrs(IFLA_RTA(m), IFLA_PAYLOAD(h), a, IFLA_MAX);
	if (ret)
		return ret;
	if (m->ifi_index != l->ifindex || m->ifi_type != ARPHRD_ETHER ||
	    (m->ifi_flags & (IFF_LOOPBACK | IFF_MASTER | IFF_SLAVE |
			     IFF_POINTOPOINT | IFF_NOARP)) ||
	    !(m->ifi_flags & IFF_BROADCAST) || a[IFLA_MASTER] ||
	    !exact(a[IFLA_IFNAME], l->name, strlen(l->name) + 1) ||
	    (a[IFLA_LINK] && (!get32(a[IFLA_LINK], &parent) ||
	     parent != (unsigned int)l->ifindex)) ||
	    !bytes_of(a[IFLA_CARRIER], 1))
		return -EXDEV;
	memcpy(&carrier, RTA_DATA(a[IFLA_CARRIER]), 1);
	s->up = !!(m->ifi_flags & IFF_UP);
	s->carrier = !!carrier;
	return 0;
}

static uint8_t prefix(const struct wl_offer *ip)
{
	return (uint8_t)__builtin_popcount(ip->mask.s_addr);
}

static bool overlap(const struct wl_offer *ip, uint32_t address, uint8_t plen)
{
	uint32_t mask;

	if (!ip->seconds || plen > 32)
		return false;
	mask = plen ? htonl(UINT32_MAX << (32 - plen)) : 0;
	return !((ip->address.s_addr ^ address) & mask & ip->mask.s_addr);
}

static int address_info(const struct nlmsghdr *h, struct snapshot *s)
{
	const struct ifaddrmsg *m = NLMSG_DATA(h);
	const struct rtattr *a[IFA_MAX + 1], *local;
	const struct wl_link *l = s->link;
	const struct wl_offer *ip = &l->lease;
	uint32_t flags, addr, broadcast = ip->address.s_addr | ~ip->mask.s_addr;
	struct ifa_cacheinfo stamp;
	int ret;

	if (h->nlmsg_len < NLMSG_LENGTH(sizeof(*m)))
		return -EBADMSG;
	if (m->ifa_family != AF_INET) {
		if (m->ifa_index == (unsigned int)l->ifindex)
			s->foreign = true;
		return 0;
	}
	ret = attrs(IFA_RTA(m), IFA_PAYLOAD(h), a, IFA_MAX);
	if (ret)
		return ret;
	local = a[IFA_LOCAL] ? a[IFA_LOCAL] : a[IFA_ADDRESS];
	if (!get32(local, &addr) || m->ifa_prefixlen > 32)
		return -EBADMSG;
	if (m->ifa_index != (unsigned int)l->ifindex) {
		if (overlap(ip, addr, m->ifa_prefixlen))
			s->overlap = true;
		return 0;
	}
	if (!l->address || s->address || addr != ip->address.s_addr ||
	    m->ifa_prefixlen != prefix(ip) || m->ifa_scope != RT_SCOPE_UNIVERSE ||
	    !exact(a[IFA_ADDRESS], &addr, sizeof(addr)) ||
	    !exact(a[IFA_BROADCAST], &broadcast, sizeof(broadcast)) ||
	    !exact(a[IFA_LABEL], l->label, strlen(l->label) + 1) ||
	    !get32(a[IFA_FLAGS], &flags) ||
	    flags != (IFA_F_PERMANENT | IFA_F_NOPREFIXROUTE) ||
	    !bytes_of(a[IFA_CACHEINFO], sizeof(stamp))) {
		s->foreign = true;
		return 0;
	}
	memcpy(&stamp, RTA_DATA(a[IFA_CACHEINFO]), sizeof(stamp));
	if (stamp.ifa_valid != UINT32_MAX || stamp.ifa_prefered != UINT32_MAX ||
	    (l->stamped && (stamp.cstamp != l->created || stamp.tstamp != l->updated))) {
		s->foreign = true;
		return 0;
	}
	s->stamps = stamp;
	s->address = true;
	return 0;
}

static int route_info(const struct nlmsghdr *h, struct snapshot *s)
{
	const struct rtmsg *r = NLMSG_DATA(h);
	const struct rtattr *a[RTA_MAX + 1];
	const struct wl_link *l = s->link;
	const struct wl_offer *ip = &l->lease;
	uint32_t network = ip->address.s_addr & ip->mask.s_addr;
	uint32_t broadcast = network | ~ip->mask.s_addr;
	uint32_t dst = 0, table, oif = 0, metric = 0;
	unsigned int which = 0;
	bool uses;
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
	uses = oif == (unsigned int)l->ifindex;
	ret = has_nexthop(a[RTA_MULTIPATH], l->ifindex, &uses);
	if (ret)
		return ret;
	if (r->rtm_family == AF_INET6) {
		/* IPv6 is disabled only on this station. Do not acquire
		 * or replace any IPv6 address, default or resolver.
		 */
		if (uses)
			s->foreign = true;
		return 0;
	}
	if (r->rtm_dst_len > 32 ||
	    (r->rtm_dst_len && !get32(a[RTA_DST], &dst)))
		return -EBADMSG;
	if (uses && !a[RTA_MULTIPATH] && s->address &&
	    table == RT_TABLE_LOCAL && r->rtm_protocol == RTPROT_KERNEL &&
	    r->rtm_dst_len == 32 &&
	    ((r->rtm_type == RTN_LOCAL && dst == ip->address.s_addr) ||
	     (r->rtm_type == RTN_BROADCAST && (dst == network || dst == broadcast))))
		return 0;
	if (oif == (unsigned int)l->ifindex && metric == l->metric &&
	    table == RT_TABLE_MAIN && r->rtm_protocol == RTPROT_DHCP &&
	    r->rtm_type == RTN_UNICAST && !r->rtm_tos && !r->rtm_src_len &&
	    !a[RTA_MULTIPATH] && !a[RTA_VIA] && !a[RTA_ENCAP] && !a[RTA_IIF] &&
	    !a[RTA_SRC] && !a[RTA_FLOW] && !a[RTA_METRICS] && !a[RTA_MARK] &&
	    !a[RTA_NEWDST] && !a[RTA_EXPIRES] && !a[RTA_ENCAP_TYPE] &&
	    !(r->rtm_flags & RTM_F_CLONED) &&
	    exact(a[RTA_PREFSRC], &ip->address, sizeof(ip->address))) {
		if (!r->rtm_dst_len && !a[RTA_DST] &&
		    r->rtm_scope == RT_SCOPE_UNIVERSE &&
		    exact(a[RTA_GATEWAY], &ip->router, sizeof(ip->router)))
			which = WL_DEFAULT;
		else if (r->rtm_dst_len == prefix(ip) && dst == network &&
			 r->rtm_scope == RT_SCOPE_LINK && !a[RTA_GATEWAY])
			which = WL_LOCAL;
	}
	if (l->routes & which) {
		if (s->routes & which)
			return -EEXIST;
		s->routes |= which;
		return 0;
	}
	if (uses)
		s->foreign = true;
	if (!r->rtm_dst_len && table != RT_TABLE_LOCAL)
		s->existing_default = true;
	else if (r->rtm_dst_len && overlap(ip, dst, r->rtm_dst_len))
		s->overlap = true;
	return 0;
}

static int device(struct channel *ch, struct snapshot *s)
{
	struct request r;

	start(&r, RTM_GETLINK, 0, sizeof(r.u.link));
	r.u.link.ifi_index = s->link->ifindex;
	return walk(ch, &r, RTM_NEWLINK, link_info, s);
}

static int inspect(struct channel *ch, const struct wl_link *l, struct snapshot *s)
{
	struct snapshot last = { .link = l };
	struct request r;
	int ret;

	*s = (struct snapshot){ .link = l };
	ret = wl_identify(l->name, l->ifindex);
	if (!ret)
		ret = device(ch, s);
	if (ret)
		return ret;
	start(&r, RTM_GETADDR, NLM_F_DUMP, sizeof(r.u.addr));
	ret = walk(ch, &r, RTM_NEWADDR, address_info, s);
	if (ret)
		return ret;
	start(&r, RTM_GETROUTE, NLM_F_DUMP, sizeof(r.u.route));
	ret = walk(ch, &r, RTM_NEWROUTE, route_info, s);
	if (!ret)
		ret = device(ch, &last);
	if (!ret && (last.up != s->up || last.carrier != s->carrier))
		ret = -EAGAIN;
	if (!ret)
		ret = wl_identify(l->name, l->ifindex);
	return ret;
}

static int set_link(struct channel *ch, struct wl_link *l, bool up)
{
	struct request r;
	int ret;

	start(&r, RTM_NEWLINK, NLM_F_ACK, sizeof(r.u.link));
	r.u.link.ifi_index = l->ifindex;
	r.u.link.ifi_change = IFF_UP;
	r.u.link.ifi_flags = up ? IFF_UP : 0;
	ret = walk(ch, &r, 0, NULL, NULL);
	if (!ret)
		l->raised = up;
	else if (up && ch->uncertain)
		l->raised = true; /* Reinspect before any rollback. */
	return ret;
}

static int set_address(struct channel *ch, struct wl_link *l, bool add)
{
	const struct wl_offer *ip = &l->lease;
	uint32_t broadcast = ip->address.s_addr | ~ip->mask.s_addr;
	uint32_t flags = IFA_F_NOPREFIXROUTE;
	struct request r;
	int ret;

	start(&r, add ? RTM_NEWADDR : RTM_DELADDR,
	      NLM_F_ACK | (add ? NLM_F_CREATE | NLM_F_EXCL : 0), sizeof(r.u.addr));
	r.u.addr.ifa_index = l->ifindex;
	r.u.addr.ifa_family = AF_INET;
	r.u.addr.ifa_scope = RT_SCOPE_UNIVERSE;
	r.u.addr.ifa_prefixlen = prefix(ip);
	ret = put(&r, IFA_ADDRESS, &ip->address, sizeof(ip->address));
	if (!ret)
		ret = put(&r, IFA_LOCAL, &ip->address, sizeof(ip->address));
	if (!ret)
		ret = put(&r, IFA_LABEL, l->label, strlen(l->label) + 1);
	if (!ret && add)
		ret = put(&r, IFA_BROADCAST, &broadcast, sizeof(broadcast));
	if (!ret && add)
		ret = put(&r, IFA_FLAGS, &flags, sizeof(flags));
	if (!ret)
		ret = walk(ch, &r, 0, NULL, NULL);
	if (!ret || (add && ch->uncertain)) {
		l->address = add;
		l->stamped = false;
	}
	return ret;
}

static int set_route(struct channel *ch, struct wl_link *l, unsigned int which,
		     bool add)
{
	const struct wl_offer *ip = &l->lease;
	uint32_t subnet = ip->address.s_addr & ip->mask.s_addr;
	uint32_t oif = l->ifindex;
	struct request r;
	int ret;

	start(&r, add ? RTM_NEWROUTE : RTM_DELROUTE,
	      NLM_F_ACK | (add ? NLM_F_CREATE | NLM_F_EXCL : 0), sizeof(r.u.route));
	r.u.route.rtm_family = AF_INET;
	r.u.route.rtm_table = RT_TABLE_MAIN;
	r.u.route.rtm_protocol = RTPROT_DHCP;
	r.u.route.rtm_scope = which == WL_DEFAULT ? RT_SCOPE_UNIVERSE : RT_SCOPE_LINK;
	r.u.route.rtm_type = RTN_UNICAST;
	r.u.route.rtm_dst_len = which == WL_DEFAULT ? 0 : prefix(ip);
	ret = put(&r, RTA_OIF, &oif, sizeof(oif));
	if (!ret)
		ret = put(&r, RTA_PREFSRC, &ip->address, sizeof(ip->address));
	if (!ret)
		ret = put(&r, RTA_PRIORITY, &l->metric, sizeof(l->metric));
	if (!ret && which == WL_DEFAULT)
		ret = put(&r, RTA_GATEWAY, &ip->router, sizeof(ip->router));
	if (!ret && which == WL_LOCAL)
		ret = put(&r, RTA_DST, &subnet, sizeof(subnet));
	if (!ret)
		ret = walk(ch, &r, 0, NULL, NULL);
	if (!ret || (add && ch->uncertain)) {
		if (add)
			l->routes |= which;
		else
			l->routes &= ~which;
	}
	return ret;
}

/* The only sysctl change is disable_ipv6 on an unused, DOWN station.
 * Leave the defaults, USB, Ethernet and CCMNI interfaces untouched.
 */
static int v6_mode(struct wl_link *l, bool acquire)
{
	char path[128], buf[8], wanted = acquire ? '1' : '0';
	int n, fd, ret;
	ssize_t got;

	if (!acquire && !l->changed_ipv6)
		return 0;
	n = snprintf(path, sizeof(path), "/proc/sys/net/ipv6/conf/%s/disable_ipv6",
		     l->name);
	if (n < 0 || (size_t)n >= sizeof(path))
		return -ENAMETOOLONG;
	fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	ret = wl_identify(l->name, l->ifindex);
	if (ret)
		goto out;
	got = read(fd, buf, sizeof(buf));
	if (got != 2 || buf[1] != '\n' || (buf[0] != '0' && buf[0] != '1')) {
		ret = got < 0 ? -errno : -EPROTO;
		goto out;
	}
	if (buf[0] == wanted) {
		if (!acquire)
			l->changed_ipv6 = false;
		goto out;
	}
	if (lseek(fd, 0, SEEK_SET) || write(fd, &wanted, 1) != 1) {
		ret = errno ? -errno : -EIO;
		goto out;
	}
	l->changed_ipv6 = acquire;
	if (lseek(fd, 0, SEEK_SET) || read(fd, buf, sizeof(buf)) != 2 ||
	    buf[0] != wanted || buf[1] != '\n')
		ret = -EIO;
out:
	close(fd);
	return ret;
}

static int check(struct channel *ch, struct wl_link *l, bool connected)
{
	struct snapshot s;
	int ret = inspect(ch, l, &s);

	if (ret)
		return ret;
	if (s.foreign || s.overlap)
		return -EADDRINUSE;
	if (l->internet && s.existing_default)
		return -EEXIST;
	if (s.up != l->raised || s.address != l->address || s.routes != l->routes)
		return -ESTALE;
	if (connected && !s.carrier)
		return -ENOLINK;
	if (s.address && !l->stamped) {
		l->stamped = true;
		l->created = s.stamps.cstamp;
		l->updated = s.stamps.tstamp;
	}
	return resolver_verify(&l->dns);
}

int wl_up(struct wl_link *l)
{
	struct channel ch;
	struct snapshot s;
	uint32_t cookie;
	int ret, n, lockfd;

	if (l->raised || l->changed_ipv6 || l->address || l->routes ||
	    l->ifindex <= 0 || strlen(l->name) > 8)
		return -EINVAL;
	if (getrandom(&cookie, sizeof(cookie), GRND_NONBLOCK) != (ssize_t)sizeof(cookie))
		return -EAGAIN;
	cookie &= 0xffffff;
	l->metric = UINT32_C(0x02000000) | cookie;
	n = snprintf(l->label, sizeof(l->label), "%s:%06x", l->name, cookie);
	if (n < 0 || (size_t)n >= sizeof(l->label))
		return -EOVERFLOW;
	lockfd = wl_network_lock();
	if (lockfd < 0)
		return lockfd;
	ret = open_channel(&ch);
	if (!ret) {
		ret = inspect(&ch, l, &s);
		if (!ret && (s.up || s.carrier || s.foreign ||
			     (l->internet && s.existing_default)))
			ret = -EBUSY;
		if (!ret)
			ret = v6_mode(l, true);
		if (!ret)
			ret = set_link(&ch, l, true);
		if (!ret)
			ret = check(&ch, l, false);
		finish(&ch, ret);
	}
	close(lockfd);
	return ret;
}

static int drop_dns(struct wl_link *l)
{
	struct stat st;
	int ret = resolver_clear(&l->dns);

	/* Never unlink a foreign successor. A replaced inode proves the
	 * original directory entry is gone, even if its name is reused.
	 */
	if (ret == -ESTALE && l->dns.owned && !lstat("/etc/resolv.conf", &st) &&
	    (st.st_dev != l->dns.device || st.st_ino != l->dns.inode)) {
		memset(&l->dns, 0, sizeof(l->dns));
		return 0;
	}
	return ret;
}

/* Re-read the receipt before each destructive change. Refuse to lower
 * a station acquired by another administrator, even on cleanup.
 */
static int clear_locked(struct channel *ch, struct wl_link *l, bool down)
{
	struct snapshot s;
	int dns = drop_dns(l);
	int ret;
	unsigned int which;

	if (!l->routes && !l->address && !l->raised && !l->changed_ipv6)
		return dns;
	s = (struct snapshot){ .link = l };
	ret = device(ch, &s);
	if (ret == -ENODEV) {
		/* The kernel collected the old interface on reset/suspend.
		 * Do not look up a new station by its recycled name.
		 */
		l->routes = 0;
		l->address = l->stamped = l->changed_ipv6 = l->raised = false;
		memset(&l->lease, 0, sizeof(l->lease));
		return dns;
	}
	if (ret)
		return ret;
	for (which = WL_DEFAULT; which; which >>= 1) {
		if (!(l->routes & which))
			continue;
		ret = inspect(ch, l, &s);
		if (ret)
			return ret;
		if (s.routes & which) {
			ret = set_route(ch, l, which, false);
			if (ret)
				return ret;
		} else {
			l->routes &= ~which;
		}
	}
	ret = inspect(ch, l, &s);
	if (ret)
		return ret;
	if (l->address && s.address && !s.foreign) {
		ret = set_address(ch, l, false);
		if (ret)
			return ret;
	} else if (s.foreign) {
		return -ESTALE;
	} else {
		l->address = l->stamped = false;
	}
	memset(&l->lease, 0, sizeof(l->lease));
	ret = inspect(ch, l, &s);
	if (ret || s.foreign || s.routes || s.address)
		return ret ? ret : -ESTALE;
	if (down) {
		if (l->raised && s.up) {
			ret = set_link(ch, l, false);
			if (ret)
				return ret;
		}
		ret = inspect(ch, l, &s);
		if (ret || s.up || s.foreign)
			return ret ? ret : -ESTALE;
		l->raised = false;
		ret = v6_mode(l, false);
		if (ret)
			return ret;
	}
	return dns;
}

int wl_clear(struct wl_link *l, bool down)
{
	struct channel ch;
	int ret, lockfd = wl_network_lock();

	if (lockfd < 0)
		return lockfd;
	ret = open_channel(&ch);
	if (!ret)
		ret = finish(&ch, clear_locked(&ch, l, down));
	close(lockfd);
	return ret;
}

int wl_verify(struct wl_link *l)
{
	struct channel ch;
	int ret;

	if (!l->raised || !l->address || !l->stamped ||
	    l->routes != (unsigned int)(WL_LOCAL | (l->internet ? WL_DEFAULT : 0)))
		return -ENETDOWN;
	ret = open_channel(&ch);
	if (ret)
		return ret;
	return finish(&ch, check(&ch, l, true));
}

static bool same_offer(const struct wl_offer *old, const struct wl_offer *next)
{
	return old->address.s_addr == next->address.s_addr &&
	       old->mask.s_addr == next->mask.s_addr &&
	       old->router.s_addr == next->router.s_addr &&
	       old->count == next->count &&
	       !memcmp(old->dns, next->dns, sizeof(old->dns));
}

int wl_apply(struct wl_link *l, const struct wl_offer *offer)
{
	struct channel ch;
	unsigned int i;
	int ret, lockfd;

	if (!l->raised || !wl_valid_offer(offer, l->internet))
		return -EINVAL;
	lockfd = wl_network_lock();
	if (lockfd < 0)
		return lockfd;
	ret = open_channel(&ch);
	if (ret)
		goto out;
	if (l->lease.seconds && same_offer(&l->lease, offer)) {
		ret = check(&ch, l, true);
		if (!ret)
			l->lease.seconds = offer->seconds;
		goto done;
	}
	if (l->lease.seconds) {
		ret = clear_locked(&ch, l, false);
		if (ret)
			goto done;
	}
	l->lease = *offer;
	ret = check(&ch, l, true);
	if (!ret)
		ret = set_address(&ch, l, true);
	if (!ret)
		ret = check(&ch, l, true);
	if (!ret)
		ret = set_route(&ch, l, WL_LOCAL, true);
	if (!ret)
		ret = check(&ch, l, true);
	if (!ret && l->internet)
		ret = set_route(&ch, l, WL_DEFAULT, true);
	if (!ret && l->internet)
		ret = check(&ch, l, true);
	if (!ret && l->internet) {
		for (i = 0; !ret && i < offer->count; ++i)
			ret = resolver_add(&l->dns, AF_INET, &offer->dns[i]);
		if (!ret)
			ret = resolver_install(&l->dns);
		if (!ret)
			ret = check(&ch, l, true);
	}
done:
	finish(&ch, ret);
out:
	close(lockfd);
	return ret; /* The owner always executes wl_clear on any error. */
}
