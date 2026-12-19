/* SPDX-License-Identifier: GPL-2.0 */
#ifndef BL8000_PRESS_H
#define BL8000_PRESS_H

#include <stdbool.h>
#include <stdint.h>

#define HOLD_US 3000000LL

/* Only an observed down transition can arm a shutdown. In particular a
 * button still down at boot, after hotplug or after queue overflow cannot.
 */
struct power_press {
	bool down;
	bool armed;
	int64_t since_us;
};

static inline void press_sync(struct power_press *p, bool down)
{
	p->down = down;
	p->armed = false;
}

static inline bool press_expired(const struct power_press *p, int64_t now)
{
	return p->armed && now >= p->since_us && now - p->since_us >= HOLD_US;
}

/* Evaluate before press_event clears the hold on release. */
static inline bool press_short(const struct power_press *p, int value, int64_t at)
{
	return !value && p->armed && p->down && at >= p->since_us &&
		!press_expired(p, at);
}

/* Return true once on a long release if the reader ran late. Auto-repeat
 * never extends the deadline.
 */
static inline bool press_event(struct power_press *p, int value, int64_t at)
{
	if (value == 1 && !p->down) {
		p->down = true;
		p->armed = true;
		p->since_us = at;
	} else if (!value) {
		bool long_hold = press_expired(p, at);

		press_sync(p, false);
		return long_hold;
	}
	return false;
}

/* Called after draining pending events and reading EVIOCGKEY. */
static inline bool press_check(struct power_press *p, bool down, int64_t now)
{
	if (!down || !p->down) {
		press_sync(p, down);
		return false;
	}
	if (!press_expired(p, now))
		return false;
	p->armed = false;
	return true;
}
#endif
