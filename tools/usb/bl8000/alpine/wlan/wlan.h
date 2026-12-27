/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_WLAN_CLIENT_H
#define BL8000_WLAN_CLIENT_H

#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include "../mobile/resolver.h"

#define WL_DIR "/run/bl8000/wlan"
#define WL_SOCK WL_DIR "/owner"
#define WL_CTRL WL_DIR "/ctrl"
#define WL_CLI WL_DIR "/client"
#define WL_HOOK "/lib/bl8000/wlan-lease"
#define WL_NET_LOCK "/run/bl8000/network.lock"
#define WL_ADMIN_LOCK "/run/bl8000/wlan.admin"
#define WL_OWNER_LOCK "/run/bl8000/wlan.owner"
#define WL_NAME 16
#define WL_MAGIC 0x424c5746U

int wlan_command(int argc, char **argv);
int wlan_disconnect(void);
int wlan_stop_guard(void); /* Keep the returned fd across hardware stop or freeze. */
int wlan_lease(int argc, char **argv);

/* The WMT and lease helper only exchange fixed local messages. There is
 * no operation that accepts a command line, station profile or path. */
enum wl_op { WL_SHOW = 1, WL_STOP, WL_DECONFIG, WL_BOUND, WL_RENEW,
	     WL_NAK, WL_NOLEASE, WL_INVALID };
enum wl_phase { WL_OFF, WL_STARTING, WL_JOINING, WL_DHCP, WL_ONLINE,
		WL_DRAIN, WL_FAULT };
enum wl_route { WL_LOCAL = 1, WL_DEFAULT = 2 };

struct wl_offer {
	struct in_addr address, mask, router, dns[3];
	uint32_t seconds;
	unsigned int count;
};

struct wl_request {
	uint32_t magic;
	enum wl_op op;
	pid_t parent;
	char name[WL_NAME];
	struct wl_offer offer;
};

struct wl_report {
	uint32_t magic;
	enum wl_phase phase;
	int error, cleanup;
	bool internet, wpa3, user_up, associated, dhcp, address;
	unsigned int routes;
	bool dns, existing;
};

/* One private receipt, retained in memory until cleanup is verified. */
struct wl_link {
	char name[WL_NAME], label[WL_NAME];
	int ifindex;
	uint32_t metric;
	bool internet, raised, changed_ipv6, stamped, address;
	unsigned int routes;
	uint32_t created, updated;
	struct wl_offer lease;
	struct resolver dns;
};

int wl_network_lock(void);
int wl_identify(const char *name, int index);
int wl_up(struct wl_link *link);
int wl_apply(struct wl_link *link, const struct wl_offer *offer);
int wl_verify(struct wl_link *link);
int wl_clear(struct wl_link *link, bool down);
int wl_call(const struct wl_request *request, struct wl_report *report, int timeout);
bool wl_valid_offer(const struct wl_offer *offer, bool internet);
void wl_wipe(void *p, size_t len);
#endif
