/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _BL8000_DISPLAY_GCE_H
#define _BL8000_DISPLAY_GCE_H

#include <linux/types.h>

/*
 * Single built-in main-display owner. All calls except idle() may sleep.
 * init() receives the reserved layout already checked by the LK owner.
 * Keep the link active and hold the display transaction lock over switch,
 * the OVL format/address readback and DSI frame acknowledgement. On any error
 * after submission the target may already be visible. Never reuse either
 * slot until the queue is idle AND the front buffer has been established.
 */
int bl8000_gce_init(phys_addr_t base, u32 frame_bytes);
int bl8000_gce_test(void);
int bl8000_gce_switch(unsigned int from, unsigned int to, unsigned int home);
/* Console-only VFP operations hold the same display locks across
 * prepare, one fixed packet and exit. Never mix the two clients. */
int bl8000_gce_vfp_begin(phys_addr_t base);
int bl8000_gce_vfp_write(unsigned int hz, bool *submitted);
bool bl8000_gce_idle(void);
int bl8000_gce_exit(void);
ssize_t bl8000_gce_format(char *buf, size_t size);

#endif
