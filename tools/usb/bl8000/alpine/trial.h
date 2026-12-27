/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_TRIAL_H
#define BL8000_TRIAL_H

#include <stdbool.h>
#include <stdint.h>
#include <errno.h>

#define ARM_MS 30000
#define TRIAL_MS 95000
#define SURVEY_MS 60000
#define GAP_MS 180
#define CABLE_MS 1200

enum operation {
	WATCH, FRAME, METER, CHARGE, OTG, SOURCE, PD, PPS, NOPS
};

enum test_step { WAIT_OFF, GAP, WAIT_ON, CONFIRM, ONCE, RUNNING, FINISHED };

struct path_state {
	bool pc, off, input, dcp, idle, claimed, blocked;
	uint32_t generation;
};

struct handoff {
	enum test_step step;
	uint32_t original, generation;
	int64_t start, since;
};

/*
 * Only a fresh cable after a witnessed disconnect is eligible for a
 * deferred measurement or a 5 V charge request. Kernel-owned CC/PD role
 * trials independently enforce their own detach, clocks and deadlines.
 */
static int handoff_step(struct handoff *h, const struct path_state *s, int64_t now)
{
	if (h->step >= ONCE)
		return -EALREADY;
	if (now < h->start || now < h->since || now - h->start >= ARM_MS)
		return -ETIMEDOUT;
	if (s->blocked || s->claimed || !s->idle)
		return -EBUSY;
	if (h->step == WAIT_OFF) {
		if (s->off && s->generation != h->original) {
			h->generation = s->generation;
			h->since = now;
			h->step = GAP;
		}
		return 0;
	}
	if (h->step == GAP) {
		if (!s->off)
			return -ENOLINK;
		if (h->generation != s->generation) {
			h->generation = s->generation;
			h->since = now;
		}
		if (now - h->since >= GAP_MS)
			h->step = WAIT_ON;
		return 0;
	}
	if (s->pc)
		return -ECANCELED;
	if (h->step == WAIT_ON) {
		if (!s->input)
			return 0;
		if (!s->dcp || s->generation == h->original ||
		    s->generation == h->generation || !s->generation)
			return -EPROTO;
		h->generation = s->generation;
		h->since = now;
		h->step = CONFIRM;
		return 0;
	}
	if (!s->input || !s->dcp || h->generation != s->generation)
		return -ESTALE;
	if (now - h->since < CABLE_MS)
		return 0;
	h->step = ONCE;
	return 1;
}
#endif
