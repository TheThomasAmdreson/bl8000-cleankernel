/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_MOBILE_LINK_H
#define BL8000_MOBILE_LINK_H

#include <stdbool.h>
#include <stdint.h>
#include "bl_pdn.h"

/* Private receipt, kept inline so callers can use a zero-initialized
 * object without owning sockets, heap state or background threads.
 */
struct bl_link_address {
	uint8_t bytes[16];
	uint8_t prefix;
	bool present, stamped;
	uint32_t created, updated;
};

struct bl_link {
	int net_if, ifindex; /* Stable until the owner discards the object. */
	int aid, trans_id;
	enum bl_pdn_family family;
	int original_mtu, mtu, original_mode, mode;
	bool up, configured, closing, cleared, uncertain;
	unsigned int routes; /* BL_PDN_V4 and/or BL_PDN_V6, only after ACK. */
	uint32_t metric;
	char label[16];
	struct bl_link_address local[3]; /* IPv4, IPv6, IPv6 link-local */
};

/*
 * One zeroed object per single-owner (slot, anchor AID, complete trans_id)
 * session. Serialize all calls, including across slots sharing a device.
 * Return 0 or negative errno. Call clear after any partial error and keep
 * the object on a failed cleanup. Never copy a receipt to a new session.
 *
 * apply accepts EPDN new before bearer/CGACT, and later refinements.
 * No address yet gives -EAGAIN. It never adds a default route.
 * routes requires bl_pdn_ready() and a matching final apply.
 * verify reads current link, address and route state, never writes.
 * clear removes only receipted changes. On an unused object it returns
 * 0 without setting verified. On a cleared object it only re-verifies.
 * On successful down the owner must also finish its own DNS teardown
 * before forwarding the observation to bl_eif_ifst().
 */
int bl_link_apply(struct bl_link *link, const struct bl_pdn_context *ctx,
		  struct bl_eif_link *observed);
int bl_link_routes(struct bl_link *link, const struct bl_pdn_context *ctx);
int bl_link_verify(struct bl_link *link, struct bl_eif_link *observed);
int bl_link_clear(struct bl_link *link, struct bl_eif_link *observed);

#endif
