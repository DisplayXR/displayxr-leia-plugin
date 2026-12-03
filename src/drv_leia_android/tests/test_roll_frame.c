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

	// Noisy samples near 45 deg (outside +-20 deg of a quarter turn) are ignored,
	// however many there are.
	for (int i = 0; i < 50; i++) {
		CHECK(!leia_roll_frame_observe(&f, DEG(i % 2 ? 5 : -5), DEG(i % 2 ? -35 : -55), 0));
	}
	CHECK(f.latched && f.quarter == 1 && f.run == 0);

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

	// A tilted head never latches: the measured pair is not near level.
	leia_roll_frame_init(&f);
	for (int i = 0; i < 20; i++) {
		CHECK(!leia_roll_frame_observe(&f, DEG(30), DEG(-60), 0));
		CHECK(!leia_roll_frame_observe(&f, DEG(-16), DEG(-106), 0));
	}
	CHECK(!f.latched);

	// The device log of a session restarted while the phone was handled (portrait
	// phone, 2026-12-02 19:50:27-45). Latched +1 from clear samples, then the
	// latch went 1 -> 0 -> 1 from samples such as measured -32.0 / detector
	// -60.5 deg and measured -21.9 / detector -83.3 deg. None of those is clear
	// now, and short runs of clear contrary samples, broken by samples that agree
	// with the latch, do not flip it.
	leia_roll_frame_init(&f);
	CHECK(!leia_roll_frame_observe(&f, DEG(15.9), DEG(-76.6), 0)); // tilted: ignored
	CHECK(!leia_roll_frame_observe(&f, DEG(-1.6), DEG(-92.7), 0));
	CHECK(!leia_roll_frame_observe(&f, DEG(2.0), DEG(-88.0), 0));
	CHECK(leia_roll_frame_observe(&f, DEG(-1.3), DEG(-90.5), 0));
	CHECK(f.latched && f.quarter == 1);
	for (int rep = 0; rep < 5; rep++) {
		CHECK(!leia_roll_frame_observe(&f, DEG(-32.0), DEG(-60.5), 0));  // tilted, 28.5 deg apart
		CHECK(!leia_roll_frame_observe(&f, DEG(-21.9), DEG(-83.3), 0));  // tilted
		CHECK(!leia_roll_frame_observe(&f, DEG(-25.0), DEG(-53.5), 0));  // tilted
		CHECK(!leia_roll_frame_observe(&f, DEG(-10.0), DEG(-40.0), 0));  // level, 30 deg: ambiguous
		CHECK(!leia_roll_frame_observe(&f, DEG(14.0), DEG(-11.6), 0));   // level, 25.6 deg: ambiguous
		// 9 clear contrary samples in a row (a literal, not the macro: a re-latch
		// must need clearly more than the initial 3).
		for (int i = 0; i < 9; i++) {
			CHECK(!leia_roll_frame_observe(&f, DEG(-5.0), DEG(-12.0), 0)); // clear contrary (0)
		}
		CHECK(!leia_roll_frame_observe(&f, DEG(3.0), DEG(-84.0), 0)); // clear, agrees: restarts the count
		CHECK(f.latched && f.quarter == 1);
	}
	CHECK(NEAR_DEG(leia_roll_frame_apply(&f, DEG(-90), 0), 0));

	// A genuine change within one orientation does re-latch, on clear evidence:
	// RELATCH_SAMPLES consecutive clear contrary samples.
	for (int i = 0; i < LEIA_ROLL_FRAME_RELATCH_SAMPLES - 1; i++) {
		CHECK(!leia_roll_frame_observe(&f, DEG(1.0), DEG(-2.0), 0));
		CHECK(!leia_roll_frame_observe(&f, DEG(-40.0), DEG(-40.0), 0)); // unclear: neither counts nor resets
	}
	CHECK(leia_roll_frame_observe(&f, DEG(0.0), DEG(3.0), 0));
	CHECK(f.latched && f.quarter == 0);

	// A genuine orientation change still latches after the initial 3 samples.
	CHECK(!leia_roll_frame_observe(&f, DEG(0.5), DEG(-89.0), 1));
	CHECK(!f.latched);
	CHECK(!leia_roll_frame_observe(&f, DEG(-0.5), DEG(-91.0), 1));
	CHECK(leia_roll_frame_observe(&f, DEG(1.0), DEG(-90.0), 1));
	CHECK(f.latched && f.quarter == 1 && f.steps == 1);

	// Negative offsets wrap to 0..3: measured 0 vs detector +90 = quarter 3.
	leia_roll_frame_init(&f);
	for (int i = 0; i < 3; i++) {
		leia_roll_frame_observe(&f, DEG(0), DEG(90), 2);
	}
	CHECK(f.latched && f.quarter == 3);
	CHECK(NEAR_DEG(leia_roll_frame_apply(&f, DEG(90), 2), 360));

	// Non-finite input is ignored.
	CHECK(!leia_roll_frame_observe(&f, NAN, DEG(0), 2));

	printf(fails ? "test_roll_frame: %d FAILED\n" : "test_roll_frame: OK\n", fails);
	return fails ? 1 : 0;
}
