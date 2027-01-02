// SPDX-License-Identifier: GPL-2.0-only
/* Convert the local supplicant's replies into an identifier-free receipt.
 * Unsolicited events can never authorize DHCP or change the connection.
 */
#define _GNU_SOURCE
#include "wlan.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

static const char *const states[WL_WPA_COUNT] = {
	"NONE", "OTHER", "INTERFACE_DISABLED", "INACTIVE", "DISCONNECTED",
	"SCANNING", "AUTHENTICATING", "ASSOCIATING", "ASSOCIATED",
	"4WAY_HANDSHAKE", "GROUP_HANDSHAKE", "COMPLETED"
};

void wl_progress_event(struct wl_progress *p, const char *message)
{
	static const char *const events[WL_EVENT_COUNT] = {
		"SCAN-STARTED", "SCAN-RESULTS", "SCAN-FAILED", "NETWORK-NOT-FOUND",
		"AUTH-REJECT", "ASSOC-REJECT", "SSID-TEMP-DISABLED",
		"CONNECTED", "DISCONNECTED"
	};
	static const char prefix[] = ">CTRL-EVENT-";
	const char *name;
	size_t i, length;

	/* Only accept the first token on the per-interface monitor. No
	 * substring matches inside SSIDs or other free-form event fields.
	 */
	if (message[0] != '<' || message[1] < '0' || message[1] > '9' ||
	    strncmp(message + 2, prefix, sizeof(prefix) - 1))
		return;
	name = message + 2 + sizeof(prefix) - 1;
	length = strcspn(name, " \n");
	for (i = 0; i < WL_EVENT_COUNT; ++i) {
		if (strlen(events[i]) == length && !memcmp(name, events[i], length)) {
			if (p->event[i] != UINT16_MAX)
				++p->event[i];
			return;
		}
	}
}

const char *wl_mode_name(enum wl_mode mode)
{
	switch (mode) {
	case WL_MODE_WPA2: return "wpa2";
	case WL_MODE_WPA3: return "wpa3";
	case WL_MODE_WPA2_GROUP_TKIP: return "wpa2-group-tkip";
	default: return "unknown";
	}
}

/* Return 1 only for a completed, matching private profile. The caller
 * still checks kernel carrier and live WMT ownership before starting DHCP.
 * The caller wipes the original buffer, including unused fields.
 */
int wl_progress_status(struct wl_progress *p, char *reply, enum wl_mode mode)
{
	char *line, *next = NULL;
	enum wl_wpa state = WL_WPA_NONE;
	bool id = false, protocol = false, id_seen = false, key_seen = false;
	bool pair = false, group = false, pair_seen = false, group_seen = false;
	unsigned int i;

	if ((unsigned int)mode >= WL_MODE_COUNT)
		return -EINVAL;
	for (line = strtok_r(reply, "\n", &next); line; line = strtok_r(NULL, "\n", &next)) {
		if (!strncmp(line, "wpa_state=", 10)) {
			if (state != WL_WPA_NONE)
				return -EPROTO;
			state = WL_WPA_OTHER;
			for (i = WL_WPA_DISABLED; i < WL_WPA_COUNT; ++i)
				if (!strcmp(line + 10, states[i])) {
					state = (enum wl_wpa)i;
					break;
				}
		} else if (!strncmp(line, "id=", 3)) {
			if (id_seen)
				return -EPROTO;
			id_seen = true;
			id = !strcmp(line, "id=0");
		} else if (!strncmp(line, "key_mgmt=", 9)) {
			if (key_seen)
				return -EPROTO;
			key_seen = true;
			protocol = !strcmp(line + 9, mode == WL_MODE_WPA3 ? "SAE" : "WPA2-PSK");
		} else if (!strncmp(line, "pairwise_cipher=", 16)) {
			if (pair_seen)
				return -EPROTO;
			pair_seen = true;
			pair = !strcmp(line + 16, "CCMP");
		} else if (!strncmp(line, "group_cipher=", 13)) {
			if (group_seen)
				return -EPROTO;
			group_seen = true;
			group = !strcmp(line + 13, mode == WL_MODE_WPA2_GROUP_TKIP ?
					"TKIP" : "CCMP");
		}
	}
	if (state == WL_WPA_NONE)
		return -EPROTO;
	if (p->samples != UINT16_MAX)
		++p->samples;
	p->last = state;
	if (state > p->peak)
		p->peak = state;
	if (state != WL_WPA_COMPLETED)
		return 0;
	if (!id || !protocol || !pair || !group)
		return -EPROTO;
	p->verified = true;
	return 1;
}

void wl_show_progress(const struct wl_progress *p, enum wl_mode mode)
{
	static const char *const phases[] = {
		"off", "starting", "joining", "dhcp", "online", "cleanup", "fault"
	};
	static const char *const steps[WL_STEP_COUNT] = {
		"init", "board", "iw", "up", "spawn", "control", "cli", "ping",
		"profile", "select", "join", "status", "carrier", "dhcp-start",
		"lease", "apply", "verify", "online", "child"
	};
	static const char *const leases[] = {
		"none", "none", "none", "deconfig", "bound", "renew",
		"nak", "nolease", "invalid"
	};
	const uint16_t *e = p->event;

	if (!p->attempt || (unsigned int)p->phase > WL_FAULT ||
	    (unsigned int)p->step >= WL_STEP_COUNT ||
	    (unsigned int)p->last >= WL_WPA_COUNT ||
	    (unsigned int)p->peak >= WL_WPA_COUNT ||
	    (unsigned int)p->lease > WL_INVALID)
		return;
	printf("wlan_attempt=%u mode=%s phase=%s step=%s selected=%u up=%u "
	       "last=%s peak=%s samples=%u carrier=%u associated=%u "
	       "dhcp=%u lease=%s address=%u\n",
	       p->attempt, wl_mode_name(mode), phases[p->phase],
	       steps[p->step], (unsigned int)p->selected, (unsigned int)p->raised,
	       states[p->last], states[p->peak], (unsigned int)p->samples,
	       (unsigned int)p->carrier, (unsigned int)p->associated,
	       (unsigned int)p->dhcp, leases[p->lease], (unsigned int)p->address);
	printf("wlan_time_ms=%u setup=%u join=%u dhcp=%u cleanup=%u\n",
	       p->elapsed_ms, p->setup_ms, p->join_ms, p->dhcp_ms, p->cleanup_ms);
	printf("wlan_events=%d scan=%u results=%u scan_fail=%u not_found=%u "
	       "auth_reject=%u assoc_reject=%u disabled=%u connected=%u lost=%u\n",
	       p->monitor, (unsigned int)e[WL_EVENT_SCAN],
	       (unsigned int)e[WL_EVENT_RESULTS], (unsigned int)e[WL_EVENT_SCAN_FAIL],
	       (unsigned int)e[WL_EVENT_NOT_FOUND], (unsigned int)e[WL_EVENT_AUTH_REJECT],
	       (unsigned int)e[WL_EVENT_ASSOC_REJECT], (unsigned int)e[WL_EVENT_DISABLED],
	       (unsigned int)e[WL_EVENT_CONNECTED], (unsigned int)e[WL_EVENT_DISCONNECTED]);
	printf("wlan_security=%s pairwise=%s group=%s\n",
	       p->verified ? "verified" : "pending", p->verified ? "ccmp" : "none",
	       !p->verified ? "none" : mode == WL_MODE_WPA2_GROUP_TKIP ? "tkip" : "ccmp");
}
