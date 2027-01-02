/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_WLAN_LAN_H
#define BL8000_WLAN_LAN_H
#include <stdbool.h>

struct wl_link;
struct lan_state;

/* One zeroed object in the AP/GO owner. Keep link alive until stop
 * succeeds. No separate DHCP daemon, shell, lease file or persistent NAT.
 */
struct wlan_lan {
	struct lan_state *state;
	bool ready, internet;
};

/* prepare after wl_up and before enabling the group. link->internet
 * must be false even for sharing. Only the modem owns the default.
 * start after the secured group and carrier have been confirmed.
 * Call service on POLLIN and at least once per second, even when idle.
 * Quiesce before stopping the group. Keep the filter until the group
 * is gone or the interface is down. Then retry stop until it succeeds
 * and call wl_clear(link, true) if needed. All shutdowns are idempotent.
 */
int wlan_lan_prepare(struct wlan_lan *lan, struct wl_link *link, bool internet);
int wlan_lan_start(struct wlan_lan *lan);
int wlan_lan_fd(const struct wlan_lan *lan);
int wlan_lan_service(struct wlan_lan *lan);
unsigned int wlan_lan_leases(const struct wlan_lan *lan);
int wlan_lan_quiesce(struct wlan_lan *lan);
int wlan_lan_stop(struct wlan_lan *lan);
#endif
