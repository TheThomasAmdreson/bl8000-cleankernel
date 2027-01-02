/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_WLAN_CLIENT_H
#define BL8000_WLAN_CLIENT_H

#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include "../mobile/resolver.h"
#include "roles/role.h"

#define WL_DIR "/run/bl8000/wlan"
#define WL_SOCK WL_DIR "/owner"
#define WL_CTRL WL_DIR "/ctrl"
#define WL_CLI WL_DIR "/client"
#define WL_HOOK "/lib/bl8000/wlan-lease"
#define WL_NET_LOCK "/run/bl8000/network.lock"
#define WL_ADMIN_LOCK "/run/bl8000/wlan.admin"
#define WL_OWNER_LOCK "/run/bl8000/wlan.owner"
#define WL_NAME 16
#define WL_MAGIC 0x424c5748U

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
enum wl_mode { WL_MODE_WPA2, WL_MODE_WPA3, WL_MODE_WPA2_GROUP_TKIP, WL_MODE_COUNT };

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

/* These are closed labels, never strings taken from a peer or the user.
 * The live link fields below keep their original cleanup semantics.
 */
enum wl_step {
	WL_STEP_INIT, WL_STEP_BOARD, WL_STEP_IW, WL_STEP_UP,
	WL_STEP_SPAWN, WL_STEP_CONTROL, WL_STEP_CLI, WL_STEP_PING,
	WL_STEP_PROFILE, WL_STEP_SELECT, WL_STEP_JOIN, WL_STEP_STATUS,
	WL_STEP_CARRIER, WL_STEP_DHCP_START, WL_STEP_LEASE, WL_STEP_APPLY,
	WL_STEP_VERIFY, WL_STEP_ONLINE, WL_STEP_CHILD, WL_STEP_COUNT
};
enum wl_wpa {
	WL_WPA_NONE, WL_WPA_OTHER, WL_WPA_DISABLED, WL_WPA_INACTIVE,
	WL_WPA_DISCONNECTED, WL_WPA_SCANNING, WL_WPA_AUTHENTICATING,
	WL_WPA_ASSOCIATING, WL_WPA_ASSOCIATED, WL_WPA_FOUR, WL_WPA_GROUP,
	WL_WPA_COMPLETED, WL_WPA_COUNT
};
enum wl_event {
	WL_EVENT_SCAN, WL_EVENT_RESULTS, WL_EVENT_SCAN_FAIL, WL_EVENT_NOT_FOUND,
	WL_EVENT_AUTH_REJECT, WL_EVENT_ASSOC_REJECT, WL_EVENT_DISABLED,
	WL_EVENT_CONNECTED, WL_EVENT_DISCONNECTED, WL_EVENT_COUNT
};

struct wl_progress {
	unsigned int attempt, elapsed_ms, setup_ms, join_ms, dhcp_ms, cleanup_ms;
	enum wl_phase phase;
	enum wl_step step;
	enum wl_wpa last, peak;
	enum wl_op lease;
	int monitor;
	uint16_t samples, event[WL_EVENT_COUNT];
	bool selected, raised, associated, dhcp, address, carrier;
	bool verified;
};

const char *wl_mode_name(enum wl_mode mode);
void wl_progress_event(struct wl_progress *p, const char *message);
int wl_progress_status(struct wl_progress *p, char *reply, enum wl_mode mode);
void wl_show_progress(const struct wl_progress *p, enum wl_mode mode);

struct wl_report {
	uint32_t magic;
	enum wl_phase phase;
	int error, cleanup;
	enum wl_mode mode;
	bool internet, user_up, associated, dhcp, address;
	unsigned int routes;
	bool dns, existing;
	struct wl_role_report role;
	struct wl_progress progress;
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
