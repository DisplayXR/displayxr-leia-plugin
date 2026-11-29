// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Host test of the fed tracking frame's wait-or-estimate policy.
 */

#include "leia_track_stamp_policy.h"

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
#define FRAME (16666667LL)

int
main(void)
{
	struct leia_tsp_drift d;
	int64_t spread = -1;
	bool drift = false;

	// Nothing known: unproven, and a frame without its result is waited for.
	leia_tsp_reset(&d);
	CHECK(leia_tsp_state(&d, 5 * 1000 * MS, &spread) == LEIA_TSP_OFFSET_UNPROVEN);
	CHECK(spread == 0);

	// A constant 7.8 ms offset at 60 fps: stable once 8 results are in.
	int64_t t = 1000 * MS;
	for (int i = 0; i < LEIA_TSP_MIN_SAMPLES - 1; i++, t += FRAME) {
		leia_tsp_push(&d, t, 7800000);
	}
	CHECK(leia_tsp_state(&d, t, NULL) == LEIA_TSP_OFFSET_UNPROVEN);
	leia_tsp_push(&d, t, 7800000);
	CHECK(leia_tsp_state(&d, t, &spread) == LEIA_TSP_OFFSET_STABLE);
	CHECK(spread == 0);

	// Jitter within the threshold stays stable (exactly 0.5 ms is not "more than").
	for (int i = 0; i < 60; i++, t += FRAME) {
		leia_tsp_push(&d, t, 7800000 + (i % 2 ? 250000 : -250000));
	}
	CHECK(leia_tsp_state(&d, t, &spread) == LEIA_TSP_OFFSET_STABLE);
	CHECK(spread == 500000);

	// One step of 1 ms: moving at once, and for the second that follows.
	leia_tsp_push(&d, t, 8800000);
	CHECK(leia_tsp_state(&d, t, NULL) == LEIA_TSP_OFFSET_MOVING);
	int64_t t_step = t;
	t += FRAME;
	for (; t - t_step <= LEIA_TSP_WINDOW_NS - FRAME; t += FRAME) {
		leia_tsp_push(&d, t, 8800000);
		CHECK(leia_tsp_state(&d, t, NULL) == LEIA_TSP_OFFSET_MOVING);
	}
	// ... then stable again at the new value once the old one has left the window.
	for (int i = 0; i < 6; i++, t += FRAME) {
		leia_tsp_push(&d, t, 8800000);
	}
	CHECK(leia_tsp_state(&d, t - FRAME, &spread) == LEIA_TSP_OFFSET_STABLE);
	CHECK(spread == 0);

	// A slow drift (the 30 fps session: 23 ms over tens of seconds, here 1.2 ms/s): moving.
	leia_tsp_reset(&d);
	t = 1000 * MS;
	for (int i = 0; i < 90; i++, t += 2 * FRAME) {
		leia_tsp_push(&d, t, -18 * MS + i * 40000);
	}
	CHECK(leia_tsp_state(&d, t - 2 * FRAME, &spread) == LEIA_TSP_OFFSET_MOVING);
	CHECK(spread > LEIA_TSP_MOVE_NS);
	// A drift under the threshold per second (0.3 ms/s) is stable.
	leia_tsp_reset(&d);
	t = 1000 * MS;
	for (int i = 0; i < 90; i++, t += 2 * FRAME) {
		leia_tsp_push(&d, t, i * 10000);
	}
	CHECK(leia_tsp_state(&d, t - 2 * FRAME, NULL) == LEIA_TSP_OFFSET_STABLE);

	// Results stopped: what is older than the window proves nothing.
	CHECK(leia_tsp_state(&d, t + 2 * LEIA_TSP_WINDOW_NS, &spread) == LEIA_TSP_OFFSET_UNPROVEN);
	CHECK(spread == 0);
	// Two results a millisecond apart are proof of movement without the minimum count.
	leia_tsp_reset(&d);
	leia_tsp_push(&d, 10 * MS, 0);
	leia_tsp_push(&d, 27 * MS, MS);
	CHECK(leia_tsp_state(&d, 27 * MS, NULL) == LEIA_TSP_OFFSET_MOVING);

	// More than the ring: the oldest fall out, no overrun.
	leia_tsp_reset(&d);
	t = 0;
	for (int i = 0; i < 3 * LEIA_TSP_RING; i++, t += MS) {
		leia_tsp_push(&d, t, 42);
	}
	CHECK(d.n == LEIA_TSP_RING);
	CHECK(leia_tsp_state(&d, t, NULL) == LEIA_TSP_OFFSET_STABLE);

	// The decision. Results on time (not the late regime): always wait, never "for drift".
	CHECK(leia_tsp_should_wait(false, true, LEIA_TSP_OFFSET_STABLE, &drift) && !drift);
	CHECK(leia_tsp_should_wait(false, true, LEIA_TSP_OFFSET_MOVING, &drift) && !drift);
	CHECK(leia_tsp_should_wait(false, false, LEIA_TSP_OFFSET_UNPROVEN, &drift) && !drift);
	// Late regime without any offset: nothing to estimate from, wait.
	CHECK(leia_tsp_should_wait(true, false, LEIA_TSP_OFFSET_UNPROVEN, &drift) && !drift);
	// Late regime, offset stable: the estimator, no wait.
	CHECK(!leia_tsp_should_wait(true, true, LEIA_TSP_OFFSET_STABLE, &drift) && !drift);
	// Late regime, offset moving or unproven: wait, because of the drift.
	CHECK(leia_tsp_should_wait(true, true, LEIA_TSP_OFFSET_MOVING, &drift) && drift);
	CHECK(leia_tsp_should_wait(true, true, LEIA_TSP_OFFSET_UNPROVEN, &drift) && drift);
	CHECK(leia_tsp_should_wait(true, true, LEIA_TSP_OFFSET_MOVING, NULL));

	// The path of a frame.
	CHECK(leia_tsp_path_of(true, false, false, true, false) == LEIA_TSP_PATH_PHYSICAL);
	CHECK(leia_tsp_path_of(true, true, false, true, false) == LEIA_TSP_PATH_HELD);
	CHECK(leia_tsp_path_of(true, true, true, true, false) == LEIA_TSP_PATH_WAITED_DRIFT);
	CHECK(leia_tsp_path_of(false, false, false, true, false) == LEIA_TSP_PATH_ESTIMATED);
	CHECK(leia_tsp_path_of(false, true, false, true, false) == LEIA_TSP_PATH_TIMEOUT);
	CHECK(leia_tsp_path_of(false, true, true, true, false) == LEIA_TSP_PATH_TIMEOUT);
	CHECK(leia_tsp_path_of(false, true, false, false, false) == LEIA_TSP_PATH_IMAGE);
	CHECK(leia_tsp_path_of(false, true, false, false, true) == LEIA_TSP_PATH_DROPPED);
	// The recorder's column values are fixed.
	CHECK(LEIA_TSP_PATH_PHYSICAL == 0 && LEIA_TSP_PATH_HELD == 1 && LEIA_TSP_PATH_ESTIMATED == 2 &&
	      LEIA_TSP_PATH_WAITED_DRIFT == 3 && LEIA_TSP_PATH_TIMEOUT == 4 && LEIA_TSP_PATH_IMAGE == 5);
	for (int p = 0; p < LEIA_TSP_PATH_COUNT; p++) {
		CHECK(leia_tsp_path_str((enum leia_tsp_path)p)[0] != '?');
	}

	printf(fails ? "test_track_stamp_policy: %d FAILED\n" : "test_track_stamp_policy: OK\n", fails);
	return fails ? 1 : 0;
}
