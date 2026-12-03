// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Host test of the head-roll fallback's quarter-turn latch.
 */

#include "leia_roll_frame.h"

#include <math.h>
#include <stdio.h>

static int fails;
#define CHECK(x)                                                                                                       \
	do {                                                                                                           \
		if (!(x)) {                                                                                            \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                                             \
			fails++;                                                                                       \
		}                                                                                                      \
	} while (0)

#define DEG(d) ((float)(d) * 3.14159265358979f / 180.0f)
#define NEAR_DEG(a, d) (fabsf((a) - DEG(d)) < DEG(0.01))

int
main(void)
{
	struct leia_roll_frame f;
	leia_roll_frame_init(&f);

	// Nothing measured: the fallback's roll is unchanged (the old behaviour).
	CHECK(NEAR_DEG(leia_roll_frame_apply(&f, DEG(-86.7), 0), -86.7));

	// The phone in portrait, as logged: measured pairs read -9.3, -2.2, -1.2 deg
	// while the detector roll gives -86.7 deg. Three agreeing samples latch +1.
	CHECK(!leia_roll_frame_observe(&f, DEG(-9.3), DEG(-86.7), 0));
	CHECK(!leia_roll_frame_observe(&f, DEG(-2.2), DEG(-86.7), 0));
	CHECK(leia_roll_frame_observe(&f, DEG(-1.2), DEG(-91.3), 0));
	CHECK(f.latched && f.quarter == 1);
	// The fallback now lays the eyes side by side: -86.7 + 90 = 3.3 deg.
	CHECK(NEAR_DEG(leia_roll_frame_apply(&f, DEG(-86.7), 0), 3.3));
	CHECK(NEAR_DEG(leia_roll_frame_apply(&f, DEG(-100.5), 0), -10.5));

	// A sample half-way between quarter turns says nothing and keeps the latch.
	CHECK(!leia_roll_frame_observe(&f, DEG(0), DEG(-45), 0));
	CHECK(f.latched && f.quarter == 1);

	// Another orientation: the offset is per orientation, so it is not applied
	// there, and the first sample there starts over.
	CHECK(NEAR_DEG(leia_roll_frame_apply(&f, DEG(-86.7), 1), -86.7));
	CHECK(!leia_roll_frame_observe(&f, DEG(1), DEG(0), 1));
	CHECK(!f.latched);
	CHECK(!leia_roll_frame_observe(&f, DEG(-1), DEG(2), 1));
	CHECK(leia_roll_frame_observe(&f, DEG(0), DEG(1), 1));
	CHECK(f.latched && f.quarter == 0); // the tablet case: detector roll already display-relative
	CHECK(NEAR_DEG(leia_roll_frame_apply(&f, DEG(5), 1), 5));

	// A disagreeing sample breaks the run; a stray one never relatches.
	leia_roll_frame_init(&f);
	CHECK(!leia_roll_frame_observe(&f, DEG(0), DEG(-90), 0));
	CHECK(!leia_roll_frame_observe(&f, DEG(0), DEG(0), 0));
	CHECK(!leia_roll_frame_observe(&f, DEG(0), DEG(-90), 0));
	CHECK(!f.latched);

	// Negative offsets wrap to 0..3: measured -90 vs detector 0 = quarter 3.
	leia_roll_frame_init(&f);
	for (int i = 0; i < 3; i++) {
		leia_roll_frame_observe(&f, DEG(-90), DEG(0), 2);
	}
	CHECK(f.latched && f.quarter == 3);
	CHECK(NEAR_DEG(leia_roll_frame_apply(&f, DEG(0), 2), 270));

	// Non-finite input is ignored.
	CHECK(!leia_roll_frame_observe(&f, NAN, DEG(0), 2));

	printf(fails ? "test_roll_frame: %d FAILED\n" : "test_roll_frame: OK\n", fails);
	return fails ? 1 : 0;
}
