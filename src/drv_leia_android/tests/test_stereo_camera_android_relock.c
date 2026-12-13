// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Host unit test: the lens phase re-lock, which keeps choosing the
 *         pairing shift after the lock decided (leia_stereo_camera_android_relock).
 */

#include "leia_stereo_camera_android_relock.h"

#include <stdio.h>
#include <stdlib.h>

static int g_fail = 0;

#define CHECK(cond)                                                                                                    \
	do {                                                                                                           \
		if (!(cond)) {                                                                                         \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                 \
			g_fail++;                                                                                      \
		}                                                                                                      \
	} while (0)

#define MS(x) ((int64_t)((x) * 1e6))
#define SEC(x) ((int64_t)((x) * 1e9))

//! The frame periods the driver runs at (30, 60 and 90 fps, as measured).
static const int64_t k_periods[] = {33977000, 16667000, 11104000};

//! Deterministic noise in [-1, 1].
static uint32_t g_rng = 12345u;
static double
noise1(void)
{
	g_rng = g_rng * 1664525u + 1013904223u;
	return (double)(g_rng >> 8) / (double)(1u << 23) - 1.0;
}

//! The decide-once lock's own choice for a session gap: round(-G / P), clamped to +-1.
static int
decided_shift(int64_t gap_ns, int64_t period_ns)
{
	const double f = -(double)gap_ns / (double)period_ns;
	int s = (int)(f < 0 ? f - 0.5 : f + 0.5);
	return s > 1 ? 1 : (s < -1 ? -1 : s);
}

typedef double (*gap_fn)(double t_s, int64_t period_ns, void *user);

struct run_out
{
	uint32_t switches;
	int64_t first_switch_gap_ns; //!< the true gap at the first switch
	int64_t first_switch_t_ns;
	int final_shift;
	int64_t final_residual_ns; //!< true gap + shift x period at the end
};

//! Feeds one request per period for @p dur_s seconds, starting at shift @p shift0.
static struct run_out
run(int64_t period, int shift0, double dur_s, gap_fn fn, void *user)
{
	struct leia_scam_relock r;
	leia_scam_relock_reset(&r, shift0);
	struct run_out o = {0, 0, 0, shift0, 0};
	const int64_t t0 = SEC(1000); // sample times are sensor stamps: never 0-based
	double g_ms = 0.0;
	for (int64_t t = 0; t < SEC(dur_s); t += period) {
		g_ms = fn((double)t / 1e9, period, user);
		int old = 99;
		if (leia_scam_relock_feed(&r, t0 + t, MS(g_ms), period, &old)) {
			CHECK(old != r.shift);
			if (o.switches == 0) {
				o.first_switch_gap_ns = MS(g_ms);
				o.first_switch_t_ns = t;
			}
			o.switches++;
		}
	}
	CHECK(o.switches == r.switches);
	o.final_shift = r.shift;
	o.final_residual_ns = MS(g_ms) + (int64_t)r.shift * period;
	return o;
}

static double
gap_const(double t_s, int64_t p, void *user)
{
	(void)t_s;
	(void)p;
	return *(double *)user;
}

//! The observed slew: from -25 ms toward 0 at 0.3 ms/s, then 0.
static double
gap_slew_in(double t_s, int64_t p, void *user)
{
	(void)p;
	(void)user;
	const double g = -25.0 + 0.3 * t_s;
	return g > 0.0 ? 0.0 : g;
}

//! The other direction seen in a long session: from 0 away, positive, at 0.4 ms/s up to +25 ms.
static double
gap_slew_out(double t_s, int64_t p, void *user)
{
	(void)p;
	(void)user;
	const double g = 0.4 * t_s;
	return g > 25.0 ? 25.0 : g;
}

//! Half a period (the two shifts equally good) plus noise of +-amp ms per request.
static double
gap_half_noise(double t_s, int64_t p, void *user)
{
	(void)t_s;
	const double amp = *(double *)user;
	return -(double)p / 2e6 + amp * noise1();
}

//! A steady gap, and 30 % of requests carrying one shared stamp (gap exactly 0).
static double
gap_shared_stamps(double t_s, int64_t p, void *user)
{
	(void)t_s;
	(void)p;
	const double g = *(double *)user;
	return noise1() < -0.4 ? 0.0 : g;
}

static void
test_margin_and_best(void)
{
	CHECK(leia_scam_relock_margin_ns(33977000) == 33977000 / 8);
	CHECK(leia_scam_relock_margin_ns(16667000) == 16667000 / 8);
	CHECK(leia_scam_relock_margin_ns(11104000) == 11104000 / 8);
	CHECK(leia_scam_relock_margin_ns(4000000) == LEIA_SCAM_RELOCK_MARGIN_MIN_NS);
	const int64_t p = 33977000;
	CHECK(leia_scam_relock_best_shift(0, p, 0) == 0);
	CHECK(leia_scam_relock_best_shift(MS(-25), p, 0) == 1);
	CHECK(leia_scam_relock_best_shift(MS(25), p, 0) == -1);
	CHECK(leia_scam_relock_best_shift(MS(-100), p, 0) == 1); // clamped
	CHECK(leia_scam_relock_best_shift(MS(-25), 11104000, 0) == 1); // 90 fps: +2 would be nearer, the range is +-1
	// Exactly half a period: a tie, the shift in force is kept.
	CHECK(leia_scam_relock_best_shift(-p / 2, p - (p % 2), 1) == 1);
	CHECK(leia_scam_relock_best_shift(-p / 2, p - (p % 2), 0) == 0);
}

static void
test_steady_zero(void)
{
	for (size_t i = 0; i < sizeof(k_periods) / sizeof(k_periods[0]); i++) {
		double g = 0.0;
		const struct run_out o = run(k_periods[i], 0, 120.0, gap_const, &g);
		CHECK(o.switches == 0);
		CHECK(o.final_shift == 0);
	}
}

static void
test_steady_large_stays_shifted(void)
{
	for (size_t i = 0; i < sizeof(k_periods) / sizeof(k_periods[0]); i++) {
		const int64_t p = k_periods[i];
		double g = -25.0;
		const int s0 = decided_shift(MS(g), p);
		CHECK(s0 == 1);
		struct run_out o = run(p, s0, 120.0, gap_const, &g);
		CHECK(o.switches == 0);
		CHECK(o.final_shift == 1);
		// The same with one request in about three stamped with one shared time.
		o = run(p, s0, 120.0, gap_shared_stamps, &g);
		CHECK(o.switches == 0);
		CHECK(o.final_shift == 1);
		g = 25.0;
		o = run(p, decided_shift(MS(g), p), 120.0, gap_const, &g);
		CHECK(o.switches == 0);
		CHECK(o.final_shift == -1);
	}
}

static void
test_slew_returns_once(void)
{
	for (size_t i = 0; i < sizeof(k_periods) / sizeof(k_periods[0]); i++) {
		const int64_t p = k_periods[i];
		const int s0 = decided_shift(MS(-25), p);
		CHECK(s0 == 1);
		const struct run_out o = run(p, s0, 150.0, gap_slew_in, NULL);
		printf("  slew -25 -> 0 ms at 0.3 ms/s, period %.3f ms: %u switch(es), first at gap %.3f ms (t %.1f s), "
		       "final shift %+d, final residual %.3f ms\n",
		       (double)p / 1e6, o.switches, (double)o.first_switch_gap_ns / 1e6, (double)o.first_switch_t_ns / 1e9,
		       o.final_shift, (double)o.final_residual_ns / 1e6);
		CHECK(o.switches == 1);
		CHECK(o.final_shift == 0);
		CHECK(o.final_residual_ns == 0);
		// Not before the margin was passed (half the margin past half a period),
		// and not much later: one dwell of slew plus the median's lag.
		const int64_t m = leia_scam_relock_margin_ns(p);
		const int64_t at = -p / 2 + m / 2;
		CHECK(o.first_switch_gap_ns > at);
		CHECK(o.first_switch_gap_ns < at + MS(0.6));
	}
}

static void
test_slew_out_switches_once(void)
{
	for (size_t i = 0; i < sizeof(k_periods) / sizeof(k_periods[0]); i++) {
		const int64_t p = k_periods[i];
		const struct run_out o = run(p, 0, 120.0, gap_slew_out, NULL);
		CHECK(o.switches == 1);
		CHECK(o.final_shift == -1);
		CHECK(o.first_switch_gap_ns > p / 2 + leia_scam_relock_margin_ns(p) / 2);
	}
}

static void
test_noise_at_half_period_no_flapping(void)
{
	for (size_t i = 0; i < sizeof(k_periods) / sizeof(k_periods[0]); i++) {
		const int64_t p = k_periods[i];
		// Noise as large as the margin itself, per request.
		double amp = (double)leia_scam_relock_margin_ns(p) / 1e6;
		for (int s0 = 0; s0 <= 1; s0++) {
			const struct run_out o = run(p, s0, 600.0, gap_half_noise, &amp);
			CHECK(o.switches == 0);
			CHECK(o.final_shift == s0);
		}
		// Pathological: noise of a third of a period per request. The median
		// and dwell keep it rare; the hold-off bounds it whatever happens.
		amp = (double)p / 3e6;
		const struct run_out o = run(p, 1, 600.0, gap_half_noise, &amp);
		printf("  noise +-%.2f ms at half a period %.3f ms, 600 s: %u switch(es)\n", amp, (double)p / 1e6,
		       o.switches);
		CHECK(o.switches <= 600 / 5 + 1);
	}
}

//! Square wave between two gaps either side of half a period, every @p user seconds.
static double
gap_square(double t_s, int64_t p, void *user)
{
	const double half = *(double *)user;
	const double mid = -(double)p / 2e6;
	return ((int)(t_s / half) % 2) == 0 ? mid - 6.0 : mid + 6.0;
}

static void
test_holdoff_bounds_switch_rate(void)
{
	const int64_t p = k_periods[0];
	double half = 1.6; // longer than the dwell: each half would switch without the hold-off
	const struct run_out o = run(p, 1, 300.0, gap_square, &half);
	printf("  square wave +-6 ms around half a period every 1.6 s, 300 s: %u switch(es)\n", o.switches);
	CHECK(o.switches >= 2);
	CHECK(o.switches <= 300 / 5 + 1);
}

static void
test_rebuild_resets(void)
{
	const int64_t p = k_periods[0];
	struct leia_scam_relock r;
	leia_scam_relock_reset(&r, 1);
	int64_t t = SEC(500);
	int old = 0;
	uint32_t sw = 0;
	// A session at -25 ms (shift +1); then the gap jumps to -2 ms for half a
	// second: a candidate builds up but its dwell is not over.
	for (int k = 0; k < 300; k++, t += p) {
		sw += leia_scam_relock_feed(&r, t, MS(-25), p, &old);
	}
	for (int k = 0; k < 15; k++, t += p) {
		sw += leia_scam_relock_feed(&r, t, MS(-2), p, &old);
	}
	CHECK(sw == 0);
	CHECK(r.shift == 1);
	CHECK(r.candidate == 0);
	// The session is rebuilt; its lock decides 0 on a gap of -3 ms. Nothing
	// of the old session survives: no window, no candidate, no hold-off.
	leia_scam_relock_reset(&r, 0);
	CHECK(r.n == 0 && r.shift == 0 && r.candidate == 0 && !r.switched && r.switches == 0);
	for (int k = 0; k < 900; k++, t += p) {
		sw += leia_scam_relock_feed(&r, t, MS(-3), p, &old);
	}
	CHECK(sw == 0);
	CHECK(r.shift == 0);

	// A switch, then a rebuild at once: the new session's own switch is not
	// held off by the old session's.
	leia_scam_relock_reset(&r, 0);
	int64_t t_sw = 0;
	for (int k = 0; k < 300 && t_sw == 0; k++, t += p) {
		if (leia_scam_relock_feed(&r, t, MS(-30), p, &old)) {
			t_sw = t;
		}
	}
	CHECK(t_sw != 0 && r.shift == 1);
	leia_scam_relock_reset(&r, 0);
	int64_t t_sw2 = 0;
	for (int k = 0; k < 300 && t_sw2 == 0; k++, t += p) {
		if (leia_scam_relock_feed(&r, t, MS(-30), p, &old)) {
			t_sw2 = t;
		}
	}
	CHECK(t_sw2 != 0 && r.shift == 1);
	CHECK(t_sw2 - t_sw < LEIA_SCAM_RELOCK_HOLDOFF_NS);
	// The reset clamps a shift outside the range.
	leia_scam_relock_reset(&r, 3);
	CHECK(r.shift == 1);
}

static void
test_unknown_period_ignored(void)
{
	struct leia_scam_relock r;
	leia_scam_relock_reset(&r, 1);
	for (int k = 0; k < 1000; k++) {
		CHECK(!leia_scam_relock_feed(&r, SEC(1) + (int64_t)k * 33977000, 0, 0, NULL));
	}
	CHECK(r.n == 0 && r.shift == 1);
}

static void
test_log_rate_limit(void)
{
	struct leia_scam_relock_log g = {0};
	uint32_t logged = 0, unlogged_reported = 0, un = 0;
	const int changes = 1000;
	int64_t now = SEC(10);
	for (int k = 0; k < changes; k++, now += SEC(5)) { // one change per hold-off: the most there can be
		un = 0;
		if (leia_scam_relock_log_due(&g, now, &un)) {
			logged++;
			unlogged_reported += un;
		}
	}
	// The first ones each, then one a minute, and every change accounted for.
	const uint32_t minutes = (uint32_t)((int64_t)changes * SEC(5) / LEIA_SCAM_RELOCK_LOG_INTERVAL_NS);
	CHECK(logged <= LEIA_SCAM_RELOCK_LOG_FREE + minutes + 1);
	CHECK(logged + unlogged_reported + g.unlogged == (uint32_t)changes);
	CHECK(g.changes == (uint32_t)changes);
	printf("  log limit: %d changes over %.0f s -> %u WARN(s)\n", changes, (double)changes * 5.0, logged);
}

int
main(void)
{
	test_margin_and_best();
	test_steady_zero();
	test_steady_large_stays_shifted();
	test_slew_returns_once();
	test_slew_out_switches_once();
	test_noise_at_half_period_no_flapping();
	test_holdoff_bounds_switch_rate();
	test_rebuild_resets();
	test_unknown_period_ignored();
	test_log_rate_limit();
	if (g_fail != 0) {
		fprintf(stderr, "%d check(s) failed\n", g_fail);
		return 1;
	}
	printf("test_stereo_camera_android_relock: all passed\n");
	return 0;
}
