// SPDX-License-Identifier: GPL-2.0-only
/* AP/GO network lifetime. Only the AP owner can acquire this state.
 * Reuse the station's exclusive, labelled address and route operations.
 */
#define _GNU_SOURCE
#include "internal.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int64_t seconds(void)
{
	struct timespec t;

	return clock_gettime(CLOCK_BOOTTIME, &t) ? -1 : t.tv_sec;
}

static int knob(const char *name, unsigned int index, bool ipv6,
		const char *field, bool writeable)
{
	char path[128];
	int fd, n;

	if (!index && (writeable || strcmp(name, "all")))
		return -EINVAL;
	n = snprintf(path, sizeof(path), "/proc/sys/net/ipv%u/conf/%s/%s",
		     ipv6 ? 6U : 4U, name, field);
	if (n < 0 || (size_t)n >= sizeof(path))
		return -ENAMETOOLONG;
	fd = open(path, (writeable ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	if (index && if_nametoindex(name) != index) {
		close(fd);
		return -ESTALE;
	}
	return fd;
}

static int value(int fd)
{
	char buf[8];
	ssize_t n;

	if (lseek(fd, 0, SEEK_SET))
		return -errno;
	n = read(fd, buf, sizeof(buf));
	if (n < 0)
		return -errno;
	if (n != 2 || buf[0] < '0' || buf[0] > '9' || buf[1] != '\n')
		return -EPROTO;
	return buf[0] - '0';
}

static int read_value(const char *name, unsigned int index, bool ipv6,
		      const char *field)
{
	int fd = knob(name, index, ipv6, field, false);
	int ret;

	if (fd < 0)
		return fd;
	ret = value(fd);
	close(fd);
	return ret;
}

static int change(int fd, char c)
{
	ssize_t n;
	int ret;

	if (lseek(fd, 0, SEEK_SET))
		return -errno;
	n = write(fd, &c, 1);
	if (n != 1)
		return n < 0 ? -errno : -EIO;
	ret = value(fd);
	return ret == c - '0' ? 0 : ret < 0 ? ret : -EIO;
}

/* Keep the open procfs descriptor for undo. Never reopen an old name to
 * modify a replacement interface. Only a 0 -> 1 change is ever owned.
 */
static int acquire(const char *name, unsigned int index, bool arp, int *receipt)
{
	int fd = knob(name, index, false, arp ? "arp_ignore" : "forwarding", true);
	int ret;

	if (fd < 0)
		return fd;
	ret = value(fd);
	if (ret) {
		close(fd);
		if (arp && (ret == 1 || ret == 2))
			return 0;
		return ret < 0 ? ret : -EBUSY;
	}
	*receipt = fd;
	return change(fd, '1');
}

static int restore(int *receipt, unsigned int index)
{
	char name[IF_NAMESIZE];
	int ret;

	if (*receipt < 0)
		return 0;
	ret = value(*receipt);
	if (ret == 1)
		ret = change(*receipt, '0');
	/* A rename can also detach a proc inode. Do not assume that the
	 * device disappeared if the old index is still registered. Never
	 * reopen a reused name or replace an administrator's new value.
	 */
	if (ret < 0) {
		if (ret != -ENOENT && ret != -ENODEV)
			return ret;
		if (if_indextoname(index, name) || (errno != ENXIO && errno != ENODEV))
			return -ESTALE;
	}
	close(*receipt);
	*receipt = -1;
	return 0;
}

static int verify_link(struct lan_state *s, bool sharing)
{
	const struct wl_link *link = s->link;
	const struct lan_mobile *m = &s->mobile;
	int ret = wl_identify(link->name, link->ifindex);

	if (ret)
		return ret;
	ret = read_value(link->name, link->ifindex, true, "disable_ipv6");
	if (ret != 1)
		return ret < 0 ? ret : -EPERM;
	ret = read_value(link->name, link->ifindex, false, "arp_ignore");
	if (ret != 1 && ret != 2)
		return ret < 0 ? ret : -EPERM;
	ret = read_value("all", 0, false, "arp_ignore");
	if (ret < 0 || ret > 2)
		return ret < 0 ? ret : -EPERM;
	ret = read_value(link->name, link->ifindex, false, "forwarding");
	if (ret != (sharing ? 1 : 0))
		return ret < 0 ? ret : -EBUSY;
	if (m->ifindex) {
		/* Per-device forwarding must not enable an inherited proxy
		 * for another network, including the management cable.
		 */
		if (read_value("all", 0, false, "proxy_arp") ||
		    read_value(link->name, link->ifindex, false, "proxy_arp") ||
		    read_value(link->name, link->ifindex, false, "proxy_arp_pvlan"))
			return -EPERM;
		ret = lan_mobile_check(m);
		if (ret)
			return ret;
		ret = read_value(m->name, m->ifindex, false, "forwarding");
		if (ret != (sharing ? 1 : 0))
			return ret < 0 ? ret : -EBUSY;
	}
	return 0;
}

int wlan_lan_prepare(struct wlan_lan *lan, struct wl_link *link, bool internet)
{
	struct lan_state *s;
	int lock, ret;

	if (!lan || lan->state || !link || !link->raised || link->internet ||
	    link->address || link->routes || link->lease.seconds || link->dns.owned ||
	    wl_identify(link->name, link->ifindex))
		return -EINVAL;
	s = calloc(1, sizeof(*s));
	if (!s)
		return -ENOMEM;
	*lan = (struct wlan_lan){ .state = s, .internet = internet };
	s->link = link;
	s->sock = s->arp = s->forward = s->reverse = -1;
	/* The radio owner may be busy. Never wait for it under the lock. */
	if (internet) {
		ret = lan_mobile_open(&s->mobile);
		if (ret)
			return ret;
	}
	lock = wl_network_lock();
	if (lock < 0)
		return lock;
	ret = acquire(link->name, link->ifindex, true, &s->arp);
	if (!ret)
		ret = verify_link(s, false);
	if (!ret)
		ret = lan_filter_add(s);
	close(lock);
	s->prepared = !ret;
	return ret;
}

int wlan_lan_start(struct wlan_lan *lan)
{
	struct wl_offer offer = {
		.address.s_addr = htonl(LAN_HOST), .mask.s_addr = htonl(LAN_MASK),
		.seconds = LAN_LEASE,
	};
	struct lan_state *s;
	int lock, ret;

	if (!lan || !(s = lan->state) || !s->prepared || s->applied)
		return -EINVAL;
	ret = lan_filter_check(s);
	if (!ret)
		ret = verify_link(s, false);
	if (ret)
		return ret;
	s->applied = true; /* wl_apply can fail after installing the address. */
	s->tracked = true;
	ret = wl_apply(s->link, &offer);
	if (!ret)
		ret = lan_dhcp_open(s);
	if (ret)
		return ret;
	lock = wl_network_lock();
	if (lock < 0)
		return lock;
	ret = wl_verify(s->link);
	if (!ret)
		ret = verify_link(s, false);
	if (!ret)
		ret = lan_filter_check(s);
	if (!ret && lan->internet)
		ret = acquire(s->mobile.name, s->mobile.ifindex, false, &s->reverse);
	if (!ret && lan->internet)
		ret = acquire(s->link->name, s->link->ifindex, false, &s->forward);
	if (!ret)
		ret = verify_link(s, lan->internet);
	if (!ret)
		ret = lan_filter_check(s);
	close(lock);
	if (!ret && (s->verified = seconds()) < 0)
		ret = -EIO;
	lan->ready = !ret;
	return ret;
}

int wlan_lan_fd(const struct wlan_lan *lan)
{
	return lan && lan->state && lan->ready ? lan->state->sock : -1;
}

int wlan_lan_service(struct wlan_lan *lan)
{
	struct lan_state *s;
	int64_t now = seconds();
	int ret = 0;

	if (wlan_lan_fd(lan) < 0)
		return -ENETDOWN;
	s = lan->state;
	if (now < s->verified)
		ret = -EIO;
	else if (now != s->verified) {
		ret = lan_filter_check(s);
		if (!ret)
			ret = verify_link(s, lan->internet);
		if (!ret)
			ret = wl_verify(s->link);
		s->verified = now;
	}
	if (!ret)
		ret = lan_dhcp_read(s, now);
	if (ret)
		lan->ready = false;
	return ret;
}

unsigned int wlan_lan_leases(const struct wlan_lan *lan)
{
	int64_t now = seconds();
	unsigned int i, count = 0;

	if (now < 0 || wlan_lan_fd(lan) < 0)
		return 0;
	for (i = 0; i < LAN_COUNT; i++) {
		const struct lan_lease *l = &lan->state->leases[i];

		if (l->bound && l->expires > now)
			count++;
	}
	return count;
}

int wlan_lan_quiesce(struct wlan_lan *lan)
{
	struct lan_state *s;
	int ret, other;

	if (!lan || !(s = lan->state))
		return 0;
	lan->ready = s->prepared = false;
	if (s->sock >= 0) {
		close(s->sock);
		s->sock = -1;
	}
	/* Do not wait on a route transaction to stop forwarding. Each
	 * descriptor is already bound to its original netdev. Keep the
	 * filter until the group has stopped and the address is gone.
	 */
	ret = restore(&s->forward, s->link->ifindex);
	other = restore(&s->reverse, s->mobile.ifindex);
	return ret ? ret : other;
}

int wlan_lan_stop(struct wlan_lan *lan)
{
	struct lan_state *s;
	int lock, ret;

	if (!lan || !(s = lan->state))
		return 0;
	ret = wlan_lan_quiesce(lan);
	if (ret)
		return ret;
	if (s->applied && (s->link->address || s->link->routes ||
			   s->link->lease.seconds)) {
		ret = wl_clear(s->link, false);
		if (ret)
			return ret;
		s->applied = false;
	}
	ret = lan_flows_clear(s);
	if (ret)
		return ret;
	lock = wl_network_lock();
	if (lock < 0)
		return lock;
	ret = restore(&s->arp, s->link->ifindex);
	if (!ret)
		ret = lan_filter_remove(s);
	close(lock);
	if (ret)
		return ret;
	wl_wipe(s, sizeof(*s));
	free(s);
	*lan = (struct wlan_lan){ 0 };
	return 0;
}
