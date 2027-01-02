/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_TOUCH_STATS_H
#define BL8000_TOUCH_STATS_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* Ilitek main has ten slots. Wayland IDs are arbitrary, not slot indexes.
 * Keep only a start point and last point while an individual contact is
 * active. The caller draws the trail in volatile memory, never a log. */
#define TOUCH_SLOTS 10
#define MOVE_PX 16
#define GRID_X 24
#define GRID_Y 144
#define GRID_W 492
#define GRID_H 890
#define PASS_MS 11000
#define EVENT_LIMIT 1000000U

struct point {
	int32_t id;
	int start_x, start_y, x, y;
	unsigned color;
	bool used, dragged;
};

struct stats {
	struct point p[TOUCH_SLOTS];
	unsigned down, motion, up, cancel, frames, drags;
	unsigned active, peak, commits, callbacks, ack_up;
	const char *error;
};

static inline void reject(struct stats *s, const char *where)
{
	if (!s->error)
		s->error = where;
}

static inline struct point *lookup(struct stats *s, int32_t id)
{
	for (unsigned i = 0; i < TOUCH_SLOTS; ++i)
		if (s->p[i].used && s->p[i].id == id)
			return &s->p[i];
	return NULL;
}

static inline struct point *finger_down(struct stats *s, int32_t id, int x, int y)
{
	if (s->error)
		return NULL;
	if (lookup(s, id) || s->active >= TOUCH_SLOTS || s->down >= EVENT_LIMIT) {
		reject(s, "invalid-down");
		return NULL;
	}
	for (unsigned i = 0; i < TOUCH_SLOTS; ++i) {
		if (s->p[i].used)
			continue;
		s->p[i] = (struct point){
			.id = id, .used = true, .x = x, .y = y,
			.start_x = x, .start_y = y, .color = s->down % 4U,
		};
		++s->down;
		if (++s->active > s->peak)
			s->peak = s->active;
		return &s->p[i];
	}
	reject(s, "capacity");
	return NULL;
}

static inline bool inside_grid(int x, int y)
{
	return x >= GRID_X && x < GRID_X + GRID_W &&
	       y >= GRID_Y && y < GRID_Y + GRID_H;
}

static inline struct point *finger_motion(struct stats *s, int32_t id, int x, int y)
{
	struct point *p = lookup(s, id);

	if (s->error)
		return NULL;
	if (!p || s->motion >= EVENT_LIMIT) {
		reject(s, "invalid-motion");
		return NULL;
	}
	++s->motion;
	/* Caller clamps to the logical surface. Do not accept stationary
	 * metadata updates as evidence of a deliberate stroke. */
	if (inside_grid(p->start_x, p->start_y) && inside_grid(x, y) &&
	    (x - p->start_x >= MOVE_PX || p->start_x - x >= MOVE_PX ||
	     y - p->start_y >= MOVE_PX || p->start_y - y >= MOVE_PX))
		p->dragged = true;
	p->x = x;
	p->y = y;
	return p;
}

static inline void finger_up(struct stats *s, int32_t id)
{
	struct point *p = lookup(s, id);

	if (!p || !s->active) {
		reject(s, "invalid-up");
		return;
	}
	if (p->dragged)
		++s->drags;
	++s->up;
	--s->active;
	memset(p, 0, sizeof(*p));
}

static inline void touch_cancelled(struct stats *s)
{
	++s->cancel;
	s->active = 0;
	memset(s->p, 0, sizeof(s->p));
	reject(s, "cancelled");
}

static inline const char *outcome(const struct stats *s)
{
	if (s->error)
		return s->error;
	if (s->cancel)
		return "cancelled";
	if (!s->down)
		return "no-input";
	if (s->active || s->up != s->down)
		return "not-lifted";
	if (!s->motion || !s->drags)
		return "no-stroke";
	if (!s->frames)
		return "no-frame";
	if (s->ack_up != s->up || s->callbacks < 2 || s->callbacks > s->commits)
		return "no-redraw";
	return NULL;
}
#endif
