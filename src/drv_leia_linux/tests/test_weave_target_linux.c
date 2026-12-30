// Copyright 2026, Leia Inc / DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Unit test for the Linux weave target, the CLOCK_MONOTONIC -> SR
 *         clock conversion and the TARGET_TIME decision
 *         (leia_weave_target_linux.h).
 */

#include "leia_weave_target_linux.h"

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

//! No runtime horizon: nothing is pushed, engaged or not, until one arrives (main's behaviour).
static void
test_no_feed(void)
{
	struct leia_weave_timing t = {0};
	uint64_t target = 7, h = 7;
	CHECK(leia_weave_target_pick(&t, MS(1000), false, &target, &h) == LEIA_WEAVE_TARGET_NONE);
	CHECK(leia_weave_target_pick(&t, MS(1000), true, &target, &h) == LEIA_WEAVE_TARGET_NONE);
	CHECK(target == 7 && h == 7);

	// A period alone never starts a weaver: only the runtime's horizon does.
	leia_weave_timing_set_period(&t, MS(16));
	CHECK(leia_weave_target_pick(&t, MS(1000), false, &target, &h) == LEIA_WEAVE_TARGET_NONE);
}

//! The target is the arrival stamp + the runtime's horizon (not now + horizon), clamped.
static void
test_forward_stamped(void)
{
	struct leia_weave_timing t = {0};
	leia_weave_timing_set_forward(&t, 21123000ull, MS(1000)); // 21.123 ms, arrived at 1000 ms
	uint64_t target = 0, h = 0;
	// Picked 3 ms after arrival: still the instant the runtime meant.
	CHECK(leia_weave_target_pick(&t, MS(1003), false, &target, &h) == LEIA_WEAVE_TARGET_FORWARD);
	CHECK(h == 21123);
	CHECK(target == MS(1000) + 21123000ull);

	leia_weave_timing_set_forward(&t, MS(1), MS(1010));
	CHECK(leia_weave_target_pick(&t, MS(1010), false, &target, &h) == LEIA_WEAVE_TARGET_FORWARD);
	CHECK(h == LEIA_WEAVE_HORIZON_MIN_US);
	CHECK(target == MS(1010) + LEIA_WEAVE_HORIZON_MIN_US * 1000ull);

	leia_weave_timing_set_forward(&t, MS(90), MS(1020));
	CHECK(leia_weave_target_pick(&t, MS(1020), true, &target, &h) == LEIA_WEAVE_TARGET_FORWARD);
	CHECK(h == LEIA_WEAVE_HORIZON_MAX_US);
}

//! Stale or lost horizon: an engaged weaver aims one period ahead, else the last horizon; never NONE.
static void
test_stale_fallbacks(void)
{
	struct leia_weave_timing t = {0};
	uint64_t target = 0, h = 0;
	leia_weave_timing_set_forward(&t, MS(30), MS(1000));
	CHECK(leia_weave_target_pick(&t, MS(1000) + LEIA_WEAVE_FORWARD_FRESH_NS - 1, false, &target, &h) ==
	      LEIA_WEAVE_TARGET_FORWARD);
	// Stale, not engaged: nothing (never engage on a guess).
	CHECK(leia_weave_target_pick(&t, MS(1000) + LEIA_WEAVE_FORWARD_FRESH_NS, false, &target, &h) ==
	      LEIA_WEAVE_TARGET_NONE);
	// Stale, engaged, no period: the last horizon from now.
	CHECK(leia_weave_target_pick(&t, MS(2000), true, &target, &h) == LEIA_WEAVE_TARGET_LAST);
	CHECK(h == 30000 && target == MS(2000) + 30000000ull);
	// With a period: one panel period ahead (Windows' fallback under a target).
	leia_weave_timing_set_period(&t, 16666666ull);
	CHECK(leia_weave_target_pick(&t, MS(3000), true, &target, &h) == LEIA_WEAVE_TARGET_PERIOD);
	CHECK(h == 16666 && target == MS(3000) + 16666000ull);
	// A 0 period does not erase a known one.
	leia_weave_timing_set_period(&t, 0);
	CHECK(t.period_us == 16666);

	// A 0 horizon (no measurement) does not refresh freshness.
	struct leia_weave_timing g = {0};
	leia_weave_timing_set_forward(&g, MS(20), MS(1000));
	leia_weave_timing_set_forward(&g, 0, MS(1150));
	CHECK(leia_weave_target_pick(&g, MS(1150), false, &target, &h) == LEIA_WEAVE_TARGET_NONE);
}

//! A stamp in the future (read on another thread) is not fresh by wraparound.
static void
test_no_wraparound(void)
{
	struct leia_weave_timing t = {0};
	leia_weave_timing_set_forward(&t, MS(20), MS(2000));
	uint64_t target = 0, h = 0;
	CHECK(leia_weave_target_pick(&t, MS(1999), false, &target, &h) == LEIA_WEAVE_TARGET_NONE);
}

static void
test_clock_gate(void)
{
	CHECK(leia_lnx_clock_gate_ok(0));
	CHECK(leia_lnx_clock_gate_ok(-40));
	CHECK(leia_lnx_clock_gate_ok(LEIA_LNX_CLOCK_GATE_MAX_US));
	CHECK(leia_lnx_clock_gate_ok(-LEIA_LNX_CLOCK_GATE_MAX_US));
	CHECK(!leia_lnx_clock_gate_ok(LEIA_LNX_CLOCK_GATE_MAX_US + 1));
	// CLOCK_BOOTTIME after a 2 s suspend, CLOCK_REALTIME (epoch us): refused.
	CHECK(!leia_lnx_clock_gate_ok(2000000));
	CHECK(!leia_lnx_clock_gate_ok(1765000000000000ll));
}

//! The conversion carries the distance from now across, so an offset between the clocks cancels.
static void
test_mono_to_sr(void)
{
	// Same clock (the expected Linux case): the instant maps to itself.
	CHECK(leia_lnx_mono_to_sr_us(MS(1020), MS(1000), 1000000) == 1020000);
	// A different epoch on the SR side: still 20 ms ahead of SR's now.
	CHECK(leia_lnx_mono_to_sr_us(MS(1020), MS(1000), 777000000) == 777020000);
	// Sub-microsecond remainder truncates.
	CHECK(leia_lnx_mono_to_sr_us(MS(1000) + 1999, MS(1000), 5000000) == 5000001);
	// Past and present map to now.
	CHECK(leia_lnx_mono_to_sr_us(MS(990), MS(1000), 1000000) == 1000000);
	CHECK(leia_lnx_mono_to_sr_us(MS(1000), MS(1000), 1000000) == 1000000);
	// srGetTimeUs = 0 is never trusted (0 is the SDK's clear).
	CHECK(leia_lnx_mono_to_sr_us(MS(1020), MS(1000), 0) == 0);
}

static void
test_target_clamp(void)
{
	CHECK(leia_lnx_target_clamp_us(1016000, 1000000) == 1016000);
	CHECK(leia_lnx_target_clamp_us(1000000 + LEIA_WEAVE_TARGET_MAX_HORIZON_US, 1000000) ==
	      1000000 + LEIA_WEAVE_TARGET_MAX_HORIZON_US);
	CHECK(leia_lnx_target_clamp_us(1400000, 1000000) == 1000000 + LEIA_WEAVE_TARGET_MAX_HORIZON_US);
	CHECK(leia_lnx_target_clamp_us(900000, 1000000) == 900000); // past: left to SR ("now")
}

//! TARGET_TIME on Linux follows the Windows rule; the SDK pin's gaps are their own answers.
static void
test_decide(void)
{
	// auto: the SR runtime's panel timing decides.
	CHECK(leia_lnx_target_decide(LEIA_TARGET_TIME_AUTO, true, true, true) == LEIA_LNX_TARGET_TRY);
	CHECK(leia_lnx_target_decide(LEIA_TARGET_TIME_AUTO, true, true, false) == LEIA_LNX_TARGET_AUTO_NO);
	// auto on an SDK without srWeaverGetPanelTiming: cannot ask, stays off.
	CHECK(leia_lnx_target_decide(LEIA_TARGET_TIME_AUTO, true, false, false) == LEIA_LNX_TARGET_AUTO_NOT_BUILT);
	// on: tries regardless of panel timing (the probe and the clock gate still decide).
	CHECK(leia_lnx_target_decide(LEIA_TARGET_TIME_ON, true, false, false) == LEIA_LNX_TARGET_TRY);
	CHECK(leia_lnx_target_decide(LEIA_TARGET_TIME_ON, true, true, false) == LEIA_LNX_TARGET_TRY);
	// off: the kill switch, whatever the build or the runtime.
	CHECK(leia_lnx_target_decide(LEIA_TARGET_TIME_OFF, true, true, true) == LEIA_LNX_TARGET_OFF);
	CHECK(leia_lnx_target_decide(LEIA_TARGET_TIME_OFF, false, false, false) == LEIA_LNX_TARGET_OFF);
	// An SDK without srWeaverSetTargetTime/srGetTimeUs: nothing to try.
	CHECK(leia_lnx_target_decide(LEIA_TARGET_TIME_ON, false, true, true) == LEIA_LNX_TARGET_NOT_BUILT);
	CHECK(leia_lnx_target_decide(LEIA_TARGET_TIME_AUTO, false, true, true) == LEIA_LNX_TARGET_NOT_BUILT);

	// End to end with the shared source order: the environment variable wins over the setting.
	enum leia_target_time_source src = LEIA_TARGET_TIME_SRC_DEFAULT;
	enum leia_target_time m = leia_target_time_choose("off", "on", &src, NULL, NULL);
	CHECK(m == LEIA_TARGET_TIME_OFF && src == LEIA_TARGET_TIME_SRC_LEGACY_ENV);
	CHECK(leia_lnx_target_decide(m, true, true, true) == LEIA_LNX_TARGET_OFF);
	m = leia_target_time_choose(NULL, " On ", &src, NULL, NULL);
	CHECK(m == LEIA_TARGET_TIME_ON && src == LEIA_TARGET_TIME_SRC_SETTING);
	CHECK(leia_lnx_target_decide(m, true, false, false) == LEIA_LNX_TARGET_TRY);
	m = leia_target_time_choose(NULL, NULL, &src, NULL, NULL);
	CHECK(m == LEIA_TARGET_TIME_AUTO && src == LEIA_TARGET_TIME_SRC_DEFAULT);
	CHECK(leia_lnx_target_decide(m, true, true, false) == LEIA_LNX_TARGET_AUTO_NO);
}

int
main(void)
{
	test_no_feed();
	test_forward_stamped();
	test_stale_fallbacks();
	test_no_wraparound();
	test_clock_gate();
	test_mono_to_sr();
	test_target_clamp();
	test_decide();
	if (g_failures != 0) {
		fprintf(stderr, "test_weave_target_linux: %d failure(s)\n", g_failures);
		return 1;
	}
	printf("test_weave_target_linux: OK\n");
	return 0;
}
