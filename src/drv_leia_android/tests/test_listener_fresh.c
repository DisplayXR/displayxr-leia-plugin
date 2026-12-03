// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Host test of how long the frame listener's last face is served.
 */

#include "leia_listener_fresh.h"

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
#define FRAME LEIA_LISTENER_FRAME_STALE_NS
#define HIT LEIA_LISTENER_HIT_MAX_AGE_NS

static enum leia_listener_fresh
check(int64_t frame_ns, int64_t hit_ns, int64_t now_ns)
{
	return leia_listener_fresh_check(frame_ns, hit_ns, now_ns, FRAME, HIT);
}

int
main(void)
{
	const int64_t t0 = 100000 * MS;

	// The bound is short: well under the callback limit, and never the ~27 s
	// the miss counter used to take.
	CHECK(HIT > 0 && HIT <= 300 * MS);
	CHECK(HIT < FRAME);

	// Never called / never a face.
	CHECK(check(0, 0, t0) == LEIA_LISTENER_STALE_FRAME);
	CHECK(check(t0, 0, t0) == LEIA_LISTENER_STALE_HIT);

	// A face this frame is served.
	CHECK(check(t0, t0, t0) == LEIA_LISTENER_FRESH);

	// Face tracked at 30 fps, then a dropout of a few frames: still served.
	for (int64_t t = t0; t <= t0 + 200 * MS; t += 33 * MS) {
		CHECK(check(t, t0, t) == LEIA_LISTENER_FRESH);
	}
	// Exactly at the limit: served; one past it: not.
	CHECK(check(t0 + HIT, t0, t0 + HIT) == LEIA_LISTENER_FRESH);
	CHECK(check(t0 + HIT, t0, t0 + HIT + 1) == LEIA_LISTENER_STALE_HIT);

	// The logged case: the face leaves at t0, the listener keeps being called
	// about 3 times a second with nobody. Before, the latch was served until the
	// 91st miss (~27 s). Now it is let go once the last detection is HIT old,
	// and stays let go for the whole stretch.
	int first_stale_ms = -1;
	for (int64_t t = t0 + 300 * MS; t <= t0 + 28000 * MS; t += 300 * MS) {
		const enum leia_listener_fresh f = check(t, t0, t);
		if (f != LEIA_LISTENER_FRESH && first_stale_ms < 0) {
			first_stale_ms = (int)((t - t0) / MS);
		}
		if (t - t0 > HIT) {
			CHECK(f == LEIA_LISTENER_STALE_HIT);
		}
	}
	CHECK(first_stale_ms > 0 && first_stale_ms <= 600);

	// A new detection makes it fresh again at once.
	CHECK(check(t0 + 5000 * MS, t0 + 5000 * MS, t0 + 5000 * MS) == LEIA_LISTENER_FRESH);

	// The callback stopped: the callback clock wins, whatever the detection age.
	CHECK(check(t0, t0, t0 + FRAME + 1) == LEIA_LISTENER_STALE_FRAME);
	CHECK(check(t0, t0, t0 + FRAME) == LEIA_LISTENER_STALE_HIT);

	// Stamps a little ahead of now (written by the listener thread after the
	// caller read its clock) are a negative age: fresh.
	CHECK(check(t0 + 2 * MS, t0 + 2 * MS, t0) == LEIA_LISTENER_FRESH);

	// Kill switch: hit_max_age_ns <= 0 leaves only the callback clock, i.e. the
	// old behaviour (the miss counter in the listener then decides).
	CHECK(leia_listener_fresh_check(t0 + 27000 * MS, t0, t0 + 27000 * MS, FRAME, 0) == LEIA_LISTENER_FRESH);
	CHECK(leia_listener_fresh_check(t0, 0, t0, FRAME, 0) == LEIA_LISTENER_FRESH);
	CHECK(leia_listener_fresh_check(t0, t0, t0 + FRAME + 1, FRAME, 0) == LEIA_LISTENER_STALE_FRAME);

	if (fails != 0) {
		printf("test_listener_fresh: %d failure(s)\n", fails);
		return 1;
	}
	printf("test_listener_fresh: OK\n");
	return 0;
}
