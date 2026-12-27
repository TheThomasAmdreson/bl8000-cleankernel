/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_IDLE_POLICY_H
#define BL8000_IDLE_POLICY_H

#include <stdbool.h>
#include <stdint.h>

/* Exit latencies from the BL8000 DT are 1, 150, 350, 1500 us. The 4.19
 * mtk_menu governor rejects a state only when its latency exceeds the cap.
 * Do not change any cpuidle state or the driver's own boot constraint.
 */
#define DISPLAY_LATENCY_US 350
#define COMPARE_AFTER_S 70
#define COMPARE_ARM_S 180
#define COMPARE_A_S 15
#define COMPARE_B_S 20
#define ATTACH_LIMIT_MS 8000
#define ATTACH_STABLE_MS 2000
#define ATTACH_POLL_MS 250

enum idle_mode { AUTO, OBSERVE, COMPARE };
enum trace_phase { UNAVAILABLE, CABLED, BASELINE, GUARD, ARMED, FIRST, OPEN, LAST, SETTLE };
enum attach_event { QUIET, WAIT_LINK, STABILIZING, READY, EXPIRED, CANCELLED };

struct attach_window {
	int64_t deadline, release, rearm;
	unsigned int changes;
	enum attach_event event;
};

struct idle_trial {
	enum idle_mode mode;
	int64_t issued, start;
	bool finished;
};

struct source_state {
	bool valid;
	bool none;
	bool device;
	int phys, clocks, error, attach, online, detected, source, type;
};

static inline bool no_source(const struct source_state *s)
{
	return s->valid && s->none && !s->phys && !s->clocks && !s->error &&
		!s->attach && !s->online && !s->detected && !s->source;
}

/* The DMA reader runs even with the backlight blanked. Neither CHRDET,
 * a PD contract, a configured UDC nor a stream of input IRQs guarantees
 * that the next frame can survive MCUSYSoff. Keep one latency request
 * for a verified video path, independent of the cable classification.
 * Unknown CC/USB state cannot withdraw an otherwise valid display vote.
 */
static inline bool wants_guard(enum idle_mode mode, enum trace_phase phase,
			       bool video)
{
	return video && mode != OBSERVE && phase != OPEN;
}

/* Track the handoff for history and temporarily sample UDC state faster.
 * The end of this window no longer releases the latency request.
 * MT6360 types 1 and 2 are SDP/CDP. 3 and 4 do not confirm a data link.
 * A brief cable bounce must not start another eight-second interval.
 * All timestamps here are CLOCK_BOOTTIME in ms, unlike idle_decide().
 */
static inline enum trace_phase attach_decide(struct attach_window *w,
		enum trace_phase previous, enum trace_phase base,
		const struct source_state *s, unsigned int changes,
		bool held, bool udc_known, bool configured, int64_t ms)
{
	w->event = QUIET;
	if (w->rearm && ms >= w->rearm && previous == GUARD)
		*w = (struct attach_window){0};
	if (base == GUARD) {
		w->release = 0;
		if (!w->rearm && w->deadline)
			w->rearm = ms + ATTACH_STABLE_MS;
		return base;
	}
	w->rearm = 0;
	if (base != CABLED || !held || (previous != GUARD && previous != SETTLE) ||
	    !s->valid || s->error || (!s->none && !s->device) || !udc_known ||
	    s->type < 0 || s->type > 2 || (s->none && (s->phys || s->clocks)) ||
	    !(s->detected || s->source || s->online || s->attach || s->device)) {
		if (previous == SETTLE)
			w->event = CANCELLED;
		w->release = 0;
		return base;
	}
	if (!w->deadline)
		w->deadline = ms + ATTACH_LIMIT_MS;
	if (ms >= w->deadline) {
		w->event = EXPIRED;
		w->release = 0;
		return base;
	}
	if (changes != w->changes)
		w->release = 0;
	w->changes = changes;
	if (!(s->device && s->phys && s->clocks && s->type &&
	      s->attach && s->online && s->detected && s->source && configured)) {
		w->release = 0;
		w->event = WAIT_LINK;
	} else {
		if (!w->release)
			w->release = ms + ATTACH_STABLE_MS;
		if (ms >= w->release) {
			w->event = READY;
			w->release = 0;
			return base;
		}
		w->event = STABILIZING;
	}
	return SETTLE;
}

/* The optional comparison runs once. Reconnection or missing evidence
 * cancels an active comparison. A restart cannot replay the experiment.
 */
static inline enum trace_phase idle_decide(struct idle_trial *trial,
					  const struct source_state *input,
					  bool verified, int64_t now)
{
	bool disconnected = no_source(input);

	if (trial->mode == COMPARE && !trial->finished) {
		if (trial->start && (!disconnected || !verified || now < trial->start))
			trial->finished = true;
		else if (!trial->start && (now > trial->issued + COMPARE_ARM_S ||
					 now < trial->issued))
			trial->finished = true;
		else if (!disconnected)
			return input->valid ? ARMED : UNAVAILABLE;
		else if (verified && now >= COMPARE_AFTER_S) {
			if (!trial->start)
				trial->start = now;
			if (now < trial->start + COMPARE_A_S)
				return FIRST;
			if (now < trial->start + COMPARE_A_S + COMPARE_B_S)
				return OPEN;
			if (now < trial->start + 2 * COMPARE_A_S + COMPARE_B_S)
				return LAST;
			trial->finished = true;
		}
	}
	if (!input->valid || !verified)
		return UNAVAILABLE;
	if (!disconnected)
		return CABLED;
	return trial->mode == OBSERVE ? BASELINE : GUARD;
}
#endif
