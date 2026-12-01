// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Host test of the viewer query's "nobody is there" hold.
 */

#include "leia_noface_hold.h"

#include <stdio.h>

static int fails;
#define CHECK(x)                                                                                                       \
	do {                                                                                                           \
		if (!(x)) {                                                                                            \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                                             \
			fails++;                                                                                       \
		}                                                                                                      \
	} while (0)

#define MS 1000000LL
#define HOLD LEIA_NOFACE_HOLD_NS

int
main(void)
{
	const int64_t t0 = 5000 * MS;

	// No hold to begin with.
	CHECK(!leia_noface_hold_active(0, t0, HOLD));

	// A query that asked the core and found nobody starts the hold.
	int64_t until = leia_noface_hold_next(0, t0, true, true, false, HOLD);
	CHECK(until == t0 + HOLD);
	CHECK(leia_noface_hold_active(until, t0, HOLD));
	CHECK(leia_noface_hold_active(until, t0 + HOLD - 1, HOLD));
	// It ends exactly at its end.
	CHECK(!leia_noface_hold_active(until, t0 + HOLD, HOLD));
	CHECK(!leia_noface_hold_active(until, t0 + 3 * HOLD, HOLD));

	// Queries answered in the hold never extend it, however many there are.
	for (int64_t t = t0 + MS; t < t0 + HOLD; t += MS) {
		CHECK(leia_noface_hold_active(until, t, HOLD));
		CHECK(leia_noface_hold_next(until, t, false, true, false, HOLD) == t0 + HOLD);
	}
	// Even one that got a viewer from a source other than the core.
	CHECK(leia_noface_hold_next(until, t0 + MS, false, true, true, HOLD) == t0 + HOLD);

	// After the end the core is asked again; still nobody = a new hold from then.
	const int64_t t1 = t0 + HOLD + 2 * MS;
	until = leia_noface_hold_next(until, t1, true, true, false, HOLD);
	CHECK(until == t1 + HOLD);

	// A viewer is never held: any positive answer ends the hold.
	CHECK(leia_noface_hold_next(until, t1 + HOLD, true, false, true, HOLD) == 0);
	// The core returned something that was not served (a refused eye pair): no hold.
	CHECK(leia_noface_hold_next(0, t1, true, false, false, HOLD) == 0);
	// The core was empty but another source answered (a held or listener pair): no hold.
	CHECK(leia_noface_hold_next(0, t1, true, true, true, HOLD) == 0);

	// A zero length = the hold is off.
	CHECK(leia_noface_hold_next(0, t1, true, true, false, 0) == 0);
	CHECK(!leia_noface_hold_active(t1 + HOLD, t1, 0));

	// An end further away than one hold is not believed.
	CHECK(!leia_noface_hold_active(t0 + 1000 * MS, t0, HOLD));

	if (fails == 0) {
		printf("test_noface_hold: OK\n");
	}
	return fails == 0 ? 0 : 1;
}
