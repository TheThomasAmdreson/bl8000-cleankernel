// SPDX-License-Identifier: GPL-2.0
#include <stdio.h>
#include "press.h"

#define CHECK(expr) do { if (!(expr)) { \
	fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); return 1; \
} } while (0)

int main(void)
{
	struct power_press p = {0};
	int64_t t = 5000000000LL;
	int i;

	/* Release just before the threshold, including a delayed reader. */
	CHECK(!press_event(&p, 1, t));
	CHECK(!press_short(&p, 1, t));
	CHECK(!press_short(&p, 2, t + 200000));
	CHECK(!press_short(&p, 0, t - 1));
	CHECK(press_short(&p, 0, t + HOLD_US - 1));
	CHECK(!press_short(&p, 0, t + HOLD_US));
	CHECK(!press_event(&p, 0, t + HOLD_US - 1));
	CHECK(!press_short(&p, 0, t + HOLD_US - 1));
	CHECK(!press_check(&p, false, t + 2 * HOLD_US));
	/* Neither repeat nor a duplicate make event may rearm the deadline. */
	t += 3 * HOLD_US;
	CHECK(!press_event(&p, 1, t));
	for (i = 1; i < 30; i++)
		CHECK(!press_event(&p, 2, t + 100000 * i));
	CHECK(!press_event(&p, 1, t + 2800000));
	CHECK(!press_check(&p, true, t + HOLD_US - 1));
	CHECK(press_check(&p, true, t + HOLD_US));
	CHECK(!press_short(&p, 0, t + HOLD_US + 1));
	CHECK(!press_check(&p, true, t + 2 * HOLD_US));
	CHECK(!press_event(&p, 0, t + 3 * HOLD_US));
	/* A delayed release at exactly the threshold is also long. */
	t += 4 * HOLD_US;
	CHECK(!press_event(&p, 1, t));
	CHECK(press_event(&p, 0, t + HOLD_US));
	CHECK(!press_event(&p, 0, t + HOLD_US));
	/* Initial press inherited from LK, queue overflow or hotplug. */
	t += 2 * HOLD_US;
	press_sync(&p, true);
	CHECK(!press_short(&p, 0, t + 1));
	CHECK(!press_event(&p, 2, t));
	CHECK(!press_check(&p, true, t + HOLD_US));
	CHECK(!press_event(&p, 0, t + 2 * HOLD_US));
	t += 3 * HOLD_US;
	CHECK(!press_event(&p, 1, t));
	press_sync(&p, true);
	CHECK(!press_check(&p, true, t + HOLD_US));
	/* Input disappeared or actually went up while poll woke up. */
	press_sync(&p, false);
	CHECK(!press_event(&p, 1, t));
	CHECK(!press_check(&p, false, t + HOLD_US));
	CHECK(!press_expired(&p, t + HOLD_US));
	puts("Power edge, 3 s boundary, repeat, hotplug and resync checks passed.");
	return 0;
}
