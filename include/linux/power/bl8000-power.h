/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_POWER_BL8000_POWER_H
#define _LINUX_POWER_BL8000_POWER_H

#include <linux/types.h>

/*
 * Internal BL8000 lab protocol. Single MT6360 TCPC owner, process context
 * only. Session IDs are nonzero and must not be reused across disconnects.
 * The TCPC must keep advertising no new role until release succeeds.
 */
int bl8000_power_idle(void);

/*
 * Reserve with VBUS absent, then enable only after an unambiguous stable
 * Rd and vSafe0V. Check the live cable every 200 ms. On any uncertainty
 * stop first, verify actual VBUS removal at the TCPC, then release.
 * active() remains true after an ambiguous attempt to switch off.
 */
int bl8000_vbus_prepare(u32 session);
int bl8000_vbus_enable(u32 session);
int bl8000_vbus_check(u32 session);
int bl8000_vbus_disable(void);
/* 1 = confirmed residual CHRDET after OPA shutdown. 0 = released.
 * Negative errors are never evidence of a safely draining output.
 */
int bl8000_vbus_release(u32 session);
bool bl8000_vbus_active(void);
/* Lockless publication for the host controller. Not an ownership grant. */
bool bl8000_vbus_ready(void);

/*
 * Sink policy. Units are mV and mA. The TCPC owns CC, all PD messages
 * and the return to 5 V. The charger never originates port requests.
 * Start with a fixed 5 V contract. A PPS transition additionally requires
 * a compatible APDO and a fresh, authorized battery and divider profile.
 * Give status() the measured PPS output and raw flags before contract().
 * Stop the load on error and confirm 5 V or detached before release.
 */
int bl8000_sink_prepare(u32 session);
int bl8000_sink_offer(u32 session, u32 min_mv, u32 max_mv, u32 max_ma,
		      u32 *mv, u32 *ma);
int bl8000_sink_status(u32 session, u32 mv, u32 ma, u8 flags);
int bl8000_sink_contract(u32 session, u32 mv, u32 ma, bool pps);
int bl8000_sink_tick(u32 session, u32 *mv, u32 *ma);
/* Exclusive permission for one 5 V APDO check, never for higher VBUS. */
bool bl8000_sink_pps_probe_ready(u32 session);
bool bl8000_sink_pps_ready(u32 session, u32 mv, u32 ma);
int bl8000_sink_stop(void);
int bl8000_sink_release(u32 session);

#endif
