/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_WLAN_ROLE_H
#define BL8000_WLAN_ROLE_H

#include <stdbool.h>

/* Zero-initialized messages retain the station ABI's default role. No
 * private identifier or credential can be sent through the owner socket.
 */
enum wl_role {
	WL_STATION, WL_AP, WL_DIRECT_FIND, WL_DIRECT_GO, WL_DIRECT_CLIENT,
	WL_DIRECT_JOIN, WL_ROLE_COUNT
};

struct wl_role_report {
	enum wl_role kind;
	unsigned int peers, leases;
	bool negotiated, group, authorized, server;
};

static inline bool role_direct(enum wl_role role)
{
	return role >= WL_DIRECT_FIND && role < WL_ROLE_COUNT;
}

static inline bool role_server(enum wl_role role)
{
	return role == WL_AP || role == WL_DIRECT_GO;
}

#endif
