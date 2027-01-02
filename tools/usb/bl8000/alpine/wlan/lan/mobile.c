// SPDX-License-Identifier: GPL-2.0-only
/* Read-only attachment to a live native packet-data session. Never
 * bring up a modem, request an APN, create DNS or install a default.
 */
#define _GNU_SOURCE
#include "internal.h"
#include "../../mobile/session.h"
#include "../../phone.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define RADIO RUN "radio.sock"

/* The radio owner already read back ifindex, port identity, addresses,
 * route ownership and DNS. Select exactly one of its IPv4 contexts.
 */
static int context(struct lan_mobile *m, char *text)
{
	unsigned int slot, total, ignored, i;
	char *next, *line = strtok_r(text, "\n", &next);
	int end = 0;

	if (!line || sscanf(line, "data=configured slot=%u contexts=%u "
			    "dns=operator error=0 cleanup=0 uncertain=0 ignored=%u%n",
			    &slot, &total, &ignored, &end) != 3 || !end || line[end] ||
	    !slot || slot > SLOTS || !total || total > 8)
		return -ENETDOWN;
	for (i = 0; i < total; i++) {
		unsigned int idx, id, mtu, v4, v6, routes, ack;

		end = 0;
		line = strtok_r(NULL, "\n", &next);
		if (!line || sscanf(line, "context=%u owned=1 net_if=%u up=1 mtu=%u "
				    "v4=%u v6=%u routes=%u ifup_ack=%u ifdown_ack=0 "
				    "error=0%n", &idx, &id, &mtu, &v4, &v6, &routes,
				    &ack, &end) != 7 || !end || line[end] || idx != i ||
		    id > 20 || id == 8 || v4 > 1 || v6 > 1 || ack > 1 ||
		    routes != (v4 | (v6 << 1)))
			return -EPROTO;
		if (!v4)
			continue;
		if (m->name[0] || mtu < 576 || mtu > 1500)
			return -EOPNOTSUPP;
		m->net_if = id;
		m->mtu = mtu;
		snprintf(m->name, sizeof(m->name), "ccmni%u", id);
	}
	return m->name[0] && !strtok_r(NULL, "\n", &next) ? 0 : -ENETUNREACH;
}

static int radio_status(struct lan_mobile *m)
{
	const struct sockaddr_un endpoint = { .sun_family = AF_UNIX, .sun_path = RADIO };
	struct request q = { .magic = IPC_MAGIC, .op = OP_DATA_STATUS };
	struct response r = { 0 };
	struct ucred peer = { 0 };
	socklen_t len = sizeof(peer);
	struct pollfd p = { .events = POLLIN };
	ssize_t n;
	int ret;

	p.fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (p.fd < 0)
		return -errno;
	if (connect(p.fd, (const struct sockaddr *)&endpoint, sizeof(endpoint)) ||
	    getsockopt(p.fd, SOL_SOCKET, SO_PEERCRED, &peer, &len)) {
		ret = -errno;
		goto out;
	}
	if (len != sizeof(peer) || peer.uid || peer.pid < 2) {
		ret = -EPERM;
		goto out;
	}
	n = send(p.fd, &q, sizeof(q), MSG_NOSIGNAL);
	if (n != (ssize_t)sizeof(q)) {
		ret = n < 0 ? -errno : -EIO;
		goto out;
	}
	ret = poll(&p, 1, 1500);
	if (ret <= 0) {
		ret = ret ? -errno : -ETIMEDOUT;
		goto out;
	}
	n = recv(p.fd, &r, sizeof(r), MSG_TRUNC);
	if (n < 0 || r.magic != IPC_MAGIC || r.size >= sizeof(r.text) ||
	    (size_t)n != offsetof(struct response, text) + r.size ||
	    memchr(r.text, 0, r.size))
		ret = -EPROTO;
	else if (r.result)
		ret = -ENETDOWN;
	else
		ret = context(m, r.text);
out:
	close(p.fd);
	wl_wipe(&r, sizeof(r));
	return ret;
}

/* Reject a custom resolver, changed inode and non-operator syntax.
 * The private copy is only passed to resolver_verify, never _clear.
 */
static int operator_dns(struct lan_mobile *m)
{
	struct resolver *r = &m->resolver;
	struct stat st;
	char text[sizeof(r->content)], *line, *next;
	ssize_t n;
	int fd = open("/etc/resolv.conf", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);

	if (fd < 0)
		return -errno;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid ||
	    st.st_nlink != 1 || (st.st_mode & 0022)) {
		close(fd);
		return -EPERM;
	}
	n = read(fd, text, sizeof(text));
	close(fd);
	if (n <= 0 || (size_t)n >= sizeof(text))
		return -EBADMSG;
	text[n] = 0;
	for (line = strtok_r(text, "\n", &next); line; line = strtok_r(NULL, "\n", &next)) {
		struct in_addr ip;
		struct in6_addr ip6;

		if (strncmp(line, "nameserver ", 11))
			return -EPROTO;
		if (inet_pton(AF_INET, line + 11, &ip) == 1) {
			uint32_t addr = ntohl(ip.s_addr);

			if (m->count >= 3 || (addr & LAN_MASK) == LAN_NET ||
			    (addr >> 16) == 0xa9fe || resolver_add(r, AF_INET, &ip))
				return -EADDRNOTAVAIL;
			m->nameservers[m->count++] = ip;
		} else if (inet_pton(AF_INET6, line + 11, &ip6) != 1 ||
			   resolver_add(r, AF_INET6, &ip6)) {
			return -EPROTO;
		}
	}
	if (!m->count)
		return -EAFNOSUPPORT;
	r->device = st.st_dev;
	r->inode = st.st_ino;
	r->owned = true;
	return resolver_verify(r);
}

/* This kernel exports the main-table priority in column seven.
 * mobile/bl_link.c allocates a fresh 0x01xxxxxx metric per bearer.
 */
static int route(const struct lan_mobile *m, unsigned int *result)
{
	char line[256], dev[WL_NAME];
	unsigned int found = 0;
	FILE *f = fopen("/proc/net/route", "re");
	int ret = -ENETUNREACH;

	if (!f)
		return -errno;
	if (!fgets(line, sizeof(line), f))
		goto out;
	while (fgets(line, sizeof(line), f)) {
		unsigned int dst, gw, flags, metric, mask;

		if (!strchr(line, '\n') ||
		    sscanf(line, "%15s %x %x %x %*u %*u %u %x", dev, &dst, &gw,
			   &flags, &metric, &mask) != 6) {
			ret = -EPROTO;
			goto out;
		}
		if (mask)
			continue;
		if (found || dst || gw || flags != 1 || strcmp(dev, m->name) ||
		    (metric >> 24) != 1)
			goto out;
		found = metric;
	}
	if (found && !ferror(f)) {
		*result = found;
		ret = 0;
	}
out:
	fclose(f);
	return ret;
}

static bool field(const struct lan_mobile *m, const char *key, const char *expected)
{
	char path[96], buf[64];
	int fd, len = snprintf(path, sizeof(path), "/sys/class/net/%s/%s", m->name, key);
	ssize_t n;

	if (len <= 0 || (size_t)len >= sizeof(path))
		return false;
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return false;
	n = read(fd, buf, sizeof(buf));
	close(fd);
	return n == (ssize_t)strlen(expected) && !memcmp(buf, expected, (size_t)n);
}

/* SIOCGIFADDR in 4.19 matches the full IFA_LABEL. The low 24 bits
 * of the native bearer's route metric also identify its address.
 */
static int address(const struct lan_mobile *m, uint32_t *result)
{
	struct ifreq req = { 0 };
	struct sockaddr_in ip;
	int fd, ret;

	ret = snprintf(req.ifr_name, sizeof(req.ifr_name), "ccmni%u:%06x",
		       m->net_if, m->metric & 0xffffffU);
	if (ret <= 0 || (size_t)ret >= sizeof(req.ifr_name))
		return -EOVERFLOW;
	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -errno;
	ret = ioctl(fd, SIOCGIFADDR, &req) ? -errno : 0;
	close(fd);
	if (ret)
		return ret;
	memcpy(&ip, &req.ifr_addr, sizeof(ip));
	*result = ntohl(ip.sin_addr.s_addr);
	if (ip.sin_family != AF_INET || !*result || (*result & LAN_MASK) == LAN_NET ||
	    (*result & 0xfffffffcU) == LAN_USB)
		return -EADDRNOTAVAIL;
	return 0;
}

int lan_mobile_check(const struct lan_mobile *m)
{
	struct stat st;
	unsigned int metric = 0;
	uint32_t ip = 0;
	char port[40], mtu[24];

	snprintf(port, sizeof(port), "bl8000-md1-%u\n", m->net_if);
	snprintf(mtu, sizeof(mtu), "%u\n", m->mtu);
	if (!m->ifindex || if_nametoindex(m->name) != m->ifindex ||
	    !field(m, "phys_port_name", port) || !field(m, "carrier", "1\n") ||
	    !field(m, "mtu", mtu) || lstat(RADIO, &st) || !S_ISSOCK(st.st_mode) ||
	    st.st_uid || st.st_dev != m->device || st.st_ino != m->inode ||
	    route(m, &metric) || metric != m->metric || address(m, &ip) ||
	    ip != m->address || resolver_verify(&m->resolver) ||
	    if_nametoindex(m->name) != m->ifindex)
		return -ESTALE;
	return 0;
}

int lan_mobile_open(struct lan_mobile *m)
{
	struct stat st;
	int ret;

	if (lstat(RADIO, &st) || !S_ISSOCK(st.st_mode) || st.st_uid ||
	    (st.st_mode & 0077))
		return -ENOTCONN;
	m->device = st.st_dev;
	m->inode = st.st_ino;
	ret = operator_dns(m);
	if (!ret)
		ret = radio_status(m);
	if (ret)
		return ret;
	m->ifindex = if_nametoindex(m->name);
	ret = route(m, &m->metric);
	if (!ret)
		ret = address(m, &m->address);
	return ret ? ret : lan_mobile_check(m);
}
