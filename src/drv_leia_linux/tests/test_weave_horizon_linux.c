// Copyright 2026, Leia Inc / DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Unit test for the weave horizon pick (leia_weave_horizon_linux.h).
 */

#include "leia_weave_horizon_linux.h"

#include <stdio.h>

static int g_failures;

#define CHECK(cond)                                                                                                    \
	do {                                                                                                           \
		if (!(cond)) {                                                                                         \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);                       \
			g_failures++;                                                                                  \
		}                                                                                                      \
	} while (0)

#define MS(x) ((uint64_t)(x) * 1000000ull)

//! No feed at all: nothing is pushed (the SDK default stands, as before the slots existed).
static void
test_no_feed(void)
{
	struct leia_weave_horizon h = {0};
	uint64_t us = 12345;
	CHECK(leia_weave_horizon_pick(&h, MS(1000), &us) == LEIA_WEAVE_HORIZON_NONE);
	CHECK(us == 12345);
	CHECK(!leia_weave_horizon_latency_push_due(&h, LEIA_WEAVE_HORIZON_NONE, us));
}

//! Forward outranks measured, is raw (no EMA) and is clamped.
static void
test_forward_wins_raw(void)
{
	struct leia_weave_horizon h = {0};
	leia_weave_horizon_set_measured(&h, MS(30), MS(16), MS(1000));
	leia_weave_horizon_set_forward(&h, 21123000ull, MS(1000));
	uint64_t us = 0;
	CHECK(leia_weave_horizon_pick(&h, MS(1001), &us) == LEIA_WEAVE_HORIZON_FORWARD);
	CHECK(us == 21123);
	CHECK(h.period_us == 16000);

	leia_weave_horizon_set_forward(&h, 7000000ull, MS(1002));
	CHECK(leia_weave_horizon_pick(&h, MS(1003), &us) == LEIA_WEAVE_HORIZON_FORWARD);
	CHECK(us == 7000); // raw: no smoothing towards the previous 21 ms

	leia_weave_horizon_set_forward(&h, 1000000ull, MS(1004));
	CHECK(leia_weave_horizon_pick(&h, MS(1004), &us) == LEIA_WEAVE_HORIZON_FORWARD);
	CHECK(us == LEIA_WEAVE_HORIZON_MIN_US);
	leia_weave_horizon_set_forward(&h, MS(90), MS(1005));
	CHECK(leia_weave_horizon_pick(&h, MS(1005), &us) == LEIA_WEAVE_HORIZON_FORWARD);
	CHECK(us == LEIA_WEAVE_HORIZON_MAX_US);

	// Forward always pushes, whatever the last value was.
	h.last_latency_us = us;
	CHECK(leia_weave_horizon_latency_push_due(&h, LEIA_WEAVE_HORIZON_FORWARD, us));
}

//! A forward value of 0 (no trusted grid) does not refresh freshness; stale forward yields to measured.
static void
test_forward_stale_falls_back(void)
{
	struct leia_weave_horizon h = {0};
	leia_weave_horizon_set_forward(&h, MS(20), MS(1000));
	leia_weave_horizon_set_forward(&h, 0, MS(1050)); // grid lost
	leia_weave_horizon_set_measured(&h, MS(25), 0, MS(1050));
	uint64_t us = 0;
	CHECK(leia_weave_horizon_pick(&h, MS(1060), &us) == LEIA_WEAVE_HORIZON_MEASURED);
	CHECK(us == 25000);

	struct leia_weave_horizon g = {0};
	leia_weave_horizon_set_forward(&g, MS(20), MS(1000));
	leia_weave_horizon_set_measured(&g, MS(25), 0, MS(1000));
	CHECK(leia_weave_horizon_pick(&g, MS(1000) + LEIA_WEAVE_HORIZON_FORWARD_FRESH_NS - 1, &us) ==
	      LEIA_WEAVE_HORIZON_FORWARD);
	CHECK(leia_weave_horizon_pick(&g, MS(1000) + LEIA_WEAVE_HORIZON_FORWARD_FRESH_NS, &us) ==
	      LEIA_WEAVE_HORIZON_MEASURED);
	CHECK(leia_weave_horizon_pick(&g, MS(1000) + LEIA_WEAVE_HORIZON_MEASURED_FRESH_NS, &us) ==
	      LEIA_WEAVE_HORIZON_NONE);
}

//! Measured is smoothed and deadbanded.
static void
test_measured_ema_deadband(void)
{
	struct leia_weave_horizon h = {0};
	uint64_t us = 0;
	leia_weave_horizon_set_measured(&h, MS(20), MS(16), MS(1000));
	CHECK(leia_weave_horizon_pick(&h, MS(1000), &us) == LEIA_WEAVE_HORIZON_MEASURED);
	CHECK(us == 20000); // first sample seeds the EMA
	CHECK(leia_weave_horizon_latency_push_due(&h, LEIA_WEAVE_HORIZON_MEASURED, us));
	h.last_latency_us = us;

	leia_weave_horizon_set_measured(&h, MS(21), 0, MS(1016));
	CHECK(leia_weave_horizon_pick(&h, MS(1016), &us) == LEIA_WEAVE_HORIZON_MEASURED);
	CHECK(us == 20150); // 0.15 * 21000 + 0.85 * 20000
	CHECK(!leia_weave_horizon_latency_push_due(&h, LEIA_WEAVE_HORIZON_MEASURED, us)); // 150 us < deadband

	leia_weave_horizon_set_measured(&h, MS(30), 0, MS(1032));
	CHECK(leia_weave_horizon_pick(&h, MS(1032), &us) == LEIA_WEAVE_HORIZON_MEASURED);
	CHECK(us > 20000 + LEIA_WEAVE_HORIZON_DEADBAND_US);
	CHECK(leia_weave_horizon_latency_push_due(&h, LEIA_WEAVE_HORIZON_MEASURED, us));
}

//! A feed timestamp in the future (clock read on another thread) is not fresh-by-wraparound.
static void
test_no_wraparound(void)
{
	struct leia_weave_horizon h = {0};
	leia_weave_horizon_set_forward(&h, MS(20), MS(2000));
	uint64_t us = 0;
	CHECK(leia_weave_horizon_pick(&h, MS(1999), &us) == LEIA_WEAVE_HORIZON_NONE);
}

static void
test_clock_gate(void)
{
	CHECK(leia_weave_clock_gate_classify(0) == LEIA_WEAVE_CLOCK_OK);
	CHECK(leia_weave_clock_gate_classify(-40) == LEIA_WEAVE_CLOCK_OK);
	CHECK(leia_weave_clock_gate_classify(1000) == LEIA_WEAVE_CLOCK_OK);
	CHECK(leia_weave_clock_gate_classify(1001) == LEIA_WEAVE_CLOCK_WEAK);
	CHECK(leia_weave_clock_gate_classify(-250000) == LEIA_WEAVE_CLOCK_WEAK);
	CHECK(leia_weave_clock_gate_classify(250001) == LEIA_WEAVE_CLOCK_REFUSE);
	// A wall clock (epoch us) against a monotonic one is refused.
	CHECK(leia_weave_clock_gate_classify(1765000000000000ll) == LEIA_WEAVE_CLOCK_REFUSE);
}

static void
test_target(void)
{
	CHECK(leia_weave_target_us(1000000, 16000) == 1016000);
	CHECK(leia_weave_target_us(1000000, 400000) == 1000000 + LEIA_WEAVE_TARGET_MAX_HORIZON_US);
	CHECK(leia_weave_target_us(0, 0) == 0); // caller must not push this (it is the SDK's clear)
}

int
main(void)
{
	test_no_feed();
	test_forward_wins_raw();
	test_forward_stale_falls_back();
	test_measured_ema_deadband();
	test_no_wraparound();
	test_clock_gate();
	test_target();
	if (g_failures != 0) {
		fprintf(stderr, "test_weave_horizon_linux: %d failure(s)\n", g_failures);
		return 1;
	}
	printf("test_weave_horizon_linux: OK\n");
	return 0;
}
