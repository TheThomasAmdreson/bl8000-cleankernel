/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_MOBILE_PDN_H
#define BL8000_MOBILE_PDN_H

#include <stdbool.h>
#include <stddef.h>
#include <netinet/in.h>

/* Pure single-line helpers for one ordinary cellular packet data session.
 * AID is local to a data channel and slot. Android's data-call CID is the
 * whole trans_id; the CCMNI number is derived from trans_id, never aid.
 */
#define BL_PDN_APN_MAX 99
#define BL_PDN_COMMAND_MAX 160
#define BL_PDN_DNS_MAX 2
#define BL_PDN_NO_AID (-1)

enum bl_pdn_op {
	BL_PDN_LIMITS, BL_PDN_LIST, BL_PDN_ACTIVATE, BL_PDN_IFST,
	BL_PDN_BEARER, BL_PDN_ADDR, BL_PDN_MTU, BL_PDN_DEACTIVATE,
	BL_PDN_ALLOW, BL_PDN_DISALLOW, BL_PDN_EIAREG, BL_PDN_ECCAUSE,
	BL_PDN_URC,
};

enum bl_pdn_kind {
	BL_PDN_NONE,
	BL_PDN_CGDCONT, BL_PDN_CGACT, BL_PDN_CGCONTRDP,
	BL_PDN_ME_ACT, BL_PDN_ME_DEACT, BL_PDN_NW_ACT, BL_PDN_NW_DEACT,
	BL_PDN_NEW, BL_PDN_UPDATE, BL_PDN_ADDRESS, BL_PDN_LINK_MTU,
	BL_PDN_ERROR, BL_PDN_RECHECK,
};

enum bl_pdn_family {
	BL_PDN_ANY = 0, BL_PDN_V4 = 1, BL_PDN_V6 = 2, BL_PDN_V4V6 = 3,
};

struct bl_pdn_ip {
	bool have_v4, have_v6, have_ll6, have_gw4, have_gw6;
	struct in_addr v4, gw4, dns4[BL_PDN_DNS_MAX];
	struct in6_addr v6, ll6, gw6, dns6[BL_PDN_DNS_MAX];
	int prefix4, prefix6, prefix_ll6; /* -1 absent. Do not invent a subnet. */
	unsigned int dns4_count, dns6_count;
};

struct bl_pdn_reply {
	enum bl_pdn_op op;
	enum bl_pdn_kind kind;
	enum bl_pdn_family family;
	int first_aid, last_aid; /* CGDCONT range */
	int aid, active, bearer, reason, emergency, detail;
	int rat, trans_id, net_if;
	int mtu, mtu4, mtu6;
	struct bl_pdn_ip ip;
};

struct bl_pdn_context {
	bool candidate, have_ifst, have_bearer, active, released;
	int aid, trans_id, net_if, bearer, rat;
	int mtu, mtu4, mtu6;
	enum bl_pdn_family family;
	struct bl_pdn_ip ip;
};

/* c_id, not DLCI. Use bl_radio_slot_dlci(slot, major, role). */
int bl_pdn_role(enum bl_pdn_op op);

/* Returns 0 or -errno. No trailing CR. Pass aid=-1 for LIMITS, LIST and
 * ACTIVATE, ALLOW, DISALLOW, EIAREG and ECCAUSE. Only ACTIVATE takes an
 * APN. ALLOW and DISALLOW are independent choices, not an implicit pair.
 * Only deactivate an AID proven to belong to this very session.
 */
int bl_pdn_command(char *out, size_t cap, enum bl_pdn_op op,
		   int aid, const char *apn);

/* One payload line, no CR/LF. Filter the expected DLCI first. Final
 * results belong to the command engine. -ENOMSG means unrelated line.
 * Unknown signed fields are -1. The parser retains no input pointers.
 */
int bl_pdn_parse(enum bl_pdn_op op, const char *line, size_t len,
		 struct bl_pdn_reply *out);

/* One zeroed context per (slot, current route, AID). Feed only complete
 * successful command results, never commit intermediate data before OK.
 * Before activation keep an independent CGACT list and reject old AIDs.
 * A matched ME_ACT starts a candidate. URCs cannot claim ownership.
 * A negative result leaves ctx unchanged. A matched teardown clears
 * addresses and marks the context released. It returns 0.
 */
int bl_pdn_merge(struct bl_pdn_context *ctx, const struct bl_pdn_reply *r);
/* Two default contexts with distinct AIDs may describe the same
 * interface. Join only complementary families with one full trans_id.
 * The result identifies a link for netlink, never an AID for release. */
int bl_pdn_shared_link(struct bl_pdn_context *out, const struct bl_pdn_context *first,
		       const struct bl_pdn_context *second);
int bl_pdn_ready(const struct bl_pdn_context *ctx, enum bl_pdn_family wanted);

/* Shared netagent channels. Unlike c_id, these are fixed CMUX DLCIs. */
#define BL_EIF_CMD_DLCI 45
#define BL_EIF_URC_DLCI 44

enum bl_eif_kind {
	BL_EIF_NONE, BL_EIF_IFUP, BL_EIF_IFDOWN, BL_EIF_IFCHG, BL_EIF_MTU,
};

struct bl_eif_event {
	enum bl_eif_kind kind;
	enum bl_pdn_family family;
	int trans_id, net_if, mtu, reason;
	struct bl_pdn_ip ip;
};

/* Caller fills a fresh netlink snapshot for the exact managed interface.
 * verified includes ownership, ifindex and a complete readback. cleared
 * includes removal of this session's addresses, routes and DNS settings.
 * expected_mtu is a previously confirmed target, or 0 if no separate
 * MTU event was received. Never set verified from a successful send.
 */
struct bl_eif_link {
	bool verified, up, cleared;
	int net_if, mtu, expected_mtu;
	struct bl_pdn_ip ip;
};

int bl_eif_parse(const char *line, size_t len, struct bl_eif_event *out);
/* No I/O. Only confirms a matching ifup/ifdown, never ifchg or mtu.
 * Keep the most recent session binding until a pending down is resolved.
 */
int bl_eif_ifst(char *out, size_t cap, const struct bl_eif_event *event,
		const struct bl_pdn_context *ctx, const struct bl_eif_link *observed);

#endif
