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

enum idle_mode { AUTO, OBSERVE, COMPARE };
enum trace_phase { UNAVAILABLE, CABLED, BASELINE, GUARD, ARMED, FIRST, OPEN, LAST };
struct idle_trial {
	enum idle_mode mode;
	int64_t issued, start;
	bool finished;
};

struct source_state {
	bool valid;
	bool none;
	int phys, clocks, error, attach, online, detected, source;
};

static inline bool no_source(const struct source_state *s)
{
	return s->valid && s->none && !s->phys && !s->clocks && !s->error &&
		!s->attach && !s->online && !s->detected && !s->source;
}

static inline bool wants_guard(enum trace_phase phase)
{
	return phase == GUARD || phase == FIRST || phase == LAST;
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
