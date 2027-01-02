/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_DSI_IRQ_H
#define BL8000_DSI_IRQ_H

#include <linux/types.h>

#ifdef CONFIG_DRM_BL8000_NATIVE
/*
 * Single native KMS owner. Start/stop run in process context, after
 * pinning the boot scanout and before letting go of its power/clocks.
 * No plane_lock, DRM event_lock or vblank_lock may be held across them.
 * The callback is a hard IRQ, runs without any of the display locks,
 * and may run before start returns. Stop drains it on all return paths.
 */
int bl8000_dsi_irq_start(void (*frame)(void *arg, u64 seq), void *arg);
/* First stop also returns a late session error after a clean drain. */
int bl8000_dsi_irq_stop(void);

/*
 * The sequence includes hardware qualification pulses. A callback for
 * an active frame finishes BEFORE that frame is published to waiters.
 * A sequence from another activation is stale. Snapshot after the GCE
 * receipt, then wait in process context for two new frames before the
 * separate route/address check. Never synthesize a missed completion.
 */
int bl8000_dsi_irq_seq(u64 *seq);
int bl8000_dsi_irq_wait(u64 after, unsigned int frames, unsigned int timeout_ms);
#endif

#endif
