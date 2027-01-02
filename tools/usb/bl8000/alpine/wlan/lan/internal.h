/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_WLAN_LAN_INTERNAL_H
#define BL8000_WLAN_LAN_INTERNAL_H
#include "lan.h"
#include "../wlan.h"

#define LAN_NET UINT32_C(0xc0a83100) /* 192.168.49.0/24, host byte order */
#define LAN_HOST (LAN_NET + 1U)
#define LAN_FIRST (LAN_NET + 10U)
#define LAN_MASK UINT32_C(0xffffff00)
#define LAN_COUNT 32U
#define LAN_LAST (LAN_FIRST + LAN_COUNT - 1U)
#define LAN_USB UINT32_C(0xc0a84d00) /* USB management /30 */
#define LAN_LEASE 600U

struct lan_lease {
	int64_t expires;
	unsigned char mac[6];
	bool bound;
};

struct lan_mobile {
	char name[WL_NAME];
	unsigned int ifindex, net_if, metric, mtu;
	uint32_t address;
	struct resolver resolver; /* read-only copy of operator DNS receipt */
	struct in_addr nameservers[3];
	unsigned int count;
	dev_t device;
	ino_t inode;
};

struct lan_filter {
	char name[40];
	uint64_t handle;
	uint32_t generation, mark;
	unsigned int rules;
	size_t length;
	unsigned char receipt[32768];
	bool pending;
};

struct lan_state {
	struct wl_link *link;
	struct lan_lease leases[LAN_COUNT];
	struct lan_mobile mobile;
	struct lan_filter filter;
	int sock, arp, forward, reverse;
	int64_t verified;
	bool prepared, applied, tracked;
};

int lan_mobile_open(struct lan_mobile *m);
int lan_mobile_check(const struct lan_mobile *m);
int lan_filter_add(struct lan_state *s);
int lan_filter_check(struct lan_state *s);
int lan_filter_remove(struct lan_state *s);
int lan_flows_clear(struct lan_state *s);
int lan_dhcp_open(struct lan_state *s);
int lan_dhcp_read(struct lan_state *s, int64_t now);
#endif
