// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Host unit test: the front pair's opt-in fast sensor mode — rate
 *         selection, the honoured-or-not verdict (median interval, robust to
 *         dropped frames and delivery stalls), the app stream's decimation
 *         (leia_stereo_camera_android_fast).
 */

#include "leia_stereo_camera_android_fast.h"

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

#define MS(x) ((int64_t)(x) * 1000 * 1000)

static void
test_parse(void)
{
	bool bad = true;
	CHECK(leia_scam_fast_parse(NULL, &bad) == 0 && !bad);
	CHECK(leia_scam_fast_parse("", &bad) == 0 && !bad);
	CHECK(leia_scam_fast_parse("0", &bad) == 0 && !bad);
	CHECK(leia_scam_fast_parse("off", &bad) == 0 && !bad);
	CHECK(leia_scam_fast_parse("auto", &bad) == 0 && !bad);
	CHECK(leia_scam_fast_parse("60", &bad) == 60 && !bad);
	CHECK(leia_scam_fast_parse("90", &bad) == 90 && !bad);
	// Only the two rates the switch exists for.
	CHECK(leia_scam_fast_parse("120", &bad) == 0 && bad);
	CHECK(leia_scam_fast_parse("45", &bad) == 0 && bad);
	CHECK(leia_scam_fast_parse("90fps", &bad) == 0 && bad);
	CHECK(leia_scam_fast_parse("on", &bad) == 0 && bad);
	CHECK(leia_scam_fast_parse("90", NULL) == 90);
}

static void
test_session_rate(void)
{
	// The default (off) and a no-op keep the normal rule's rate.
	CHECK(leia_scam_fast_session_rate(0, 30) == 30);
	CHECK(leia_scam_fast_session_rate(0, 60) == 60);
	CHECK(leia_scam_fast_session_rate(60, 60) == 60);
	CHECK(leia_scam_fast_session_rate(60, 90) == 90); // a forced normal rate above it wins
	// Above the normal rate: the fast one.
	CHECK(leia_scam_fast_session_rate(90, 30) == 90);
	CHECK(leia_scam_fast_session_rate(60, 30) == 60);
	CHECK(leia_scam_fast_session_rate(90, 60) == 90);
}

static void
test_decim_factor(void)
{
	CHECK(leia_scam_decim_factor(30, 30) == 1);
	CHECK(leia_scam_decim_factor(90, 30) == 3);
	CHECK(leia_scam_decim_factor(60, 30) == 2);
	CHECK(leia_scam_decim_factor(90, 60) == 2); // never above the app rate: 45, not 90
	CHECK(leia_scam_decim_factor(90, 45) == 2);
	CHECK(leia_scam_decim_factor(90, 29) == 4); // non-integer ratio rounds UP
	CHECK(leia_scam_decim_factor(30, 60) == 1);
	CHECK(leia_scam_decim_factor(0, 30) == 1);
	CHECK(leia_scam_decim_factor(90, 0) == 1);
	// Whatever the pair, sensor / N never exceeds the app rate.
	for (int s = 10; s <= 120; s++) {
		for (int a = 10; a <= 120; a++) {
			const uint32_t n = leia_scam_decim_factor(s, a);
			CHECK(n >= 1);
			CHECK((double)s / n <= (double)a + 1e-9);
			CHECK(n == 1 || (double)s / (n - 1) > (double)a); // and N is the smallest such
		}
	}
}

//! Feed @p frames stamps at @p period (with @p jitter alternating +/-) and count the pairs taken.
static uint32_t
run_decim(uint32_t n, int64_t period, int64_t jitter, uint32_t frames, int64_t period_known, uint32_t skip_every)
{
	struct leia_scam_decim d;
	leia_scam_decim_init(&d, n);
	uint32_t taken = 0;
	int64_t last = -1;
	for (uint32_t i = 0; i < frames; i++) {
		if (skip_every != 0 && i % skip_every == skip_every - 1) {
			continue; // a pair that never formed
		}
		const int64_t ts = MS(1000) + (int64_t)i * period + ((i & 1) ? jitter : -jitter);
		if (leia_scam_decim_take(&d, ts, period_known)) {
			if (last >= 0) {
				// Never two app frames closer than (n - 1/2) periods.
				CHECK(ts - last >= (int64_t)n * period - period / 2 - 2 * jitter);
			}
			last = ts;
			taken++;
		}
	}
	return taken;
}

static void
test_decim_take(void)
{
	const int64_t p90 = 11111111; // 90 per second
	// n = 1: everything.
	CHECK(run_decim(1, p90, 0, 900, p90, 0) == 900);
	// n = 3 over 10 s of 90: exactly 300 (30 per second), with and without jitter.
	CHECK(run_decim(3, p90, 0, 900, p90, 0) == 300);
	CHECK(run_decim(3, p90, MS(1), 900, p90, 0) == 300);
	// No period known yet: every 3rd by count.
	CHECK(run_decim(3, p90, 0, 900, 0, 0) == 300);
	// Pairs lost now and then: never more than 30 per second, and a lost pair
	// costs at most the one app frame it was (not a stretched gap).
	{
		const uint32_t t = run_decim(3, p90, 0, 900, p90, 7);
		CHECK(t <= 300);
		CHECK(t >= 300 - 900 / 7);
	}
	// 60 over 30.
	CHECK(run_decim(2, 16666667, 0, 600, 16666667, 0) == 300);
	// A stamp that goes back (a new session) is taken and restarts the gate.
	{
		struct leia_scam_decim d;
		leia_scam_decim_init(&d, 3);
		CHECK(leia_scam_decim_take(&d, MS(5000), p90));
		CHECK(!leia_scam_decim_take(&d, MS(5000) + p90, p90));
		CHECK(leia_scam_decim_take(&d, MS(100), p90));
		CHECK(!leia_scam_decim_take(&d, MS(100) + p90, p90));
		CHECK(!leia_scam_decim_take(&d, MS(100) + 2 * p90, p90));
		CHECK(leia_scam_decim_take(&d, MS(100) + 3 * p90, p90));
	}
	// One dropped frame with a STABLE period (what the gate is fed now): the
	// next app frame comes at the next frame on the n-grid, not one later. With
	// the last interval as the period (doubled by the drop) it would come late.
	{
		struct leia_scam_decim d;
		leia_scam_decim_init(&d, 3);
		CHECK(leia_scam_decim_take(&d, MS(1000), p90));
		// frames 1, 2 offered; frame 3 dropped before us; frame 4 offered
		CHECK(!leia_scam_decim_take(&d, MS(1000) + 1 * p90, p90));
		CHECK(!leia_scam_decim_take(&d, MS(1000) + 2 * p90, p90));
		CHECK(leia_scam_decim_take(&d, MS(1000) + 4 * p90, p90)); // 4 P >= 2.5 P
		struct leia_scam_decim e;
		leia_scam_decim_init(&e, 3);
		CHECK(leia_scam_decim_take(&e, MS(1000), p90));
		CHECK(!leia_scam_decim_take(&e, MS(1000) + 4 * p90, 2 * p90)); // the old, doubled period: 4 P < 5 P
	}
	// n = 0 is treated as 1.
	{
		struct leia_scam_decim d;
		leia_scam_decim_init(&d, 0);
		CHECK(d.n == 1);
		CHECK(leia_scam_decim_take(&d, 1, p90) && leia_scam_decim_take(&d, 2, p90));
	}
}

//! Push one stamp; count a decision.
static enum leia_scam_rate_state
push1(struct leia_scam_rate_check *rc, int64_t ts, uint32_t *decided)
{
	bool d = false;
	const enum leia_scam_rate_state st = leia_scam_rate_check_push(rc, ts, &d);
	if (d) {
		(*decided)++;
	}
	return st;
}

//! After a verdict, later stamps return it and never "decide" again.
static void
check_sticky(struct leia_scam_rate_check *rc, enum leia_scam_rate_state st, int64_t period)
{
	for (uint32_t k = 0; k < 50; k++) {
		bool d = true;
		CHECK(leia_scam_rate_check_push(rc, MS(90000) + (int64_t)k * period, &d) == st);
		CHECK(!d);
	}
}

//! Push stamps at @p period from @p t0 until a verdict (or @p max); returns the verdict, writes the stamp count.
static enum leia_scam_rate_state
run_check(int asked, int64_t period, uint32_t max, uint32_t *out_pushed, double *out_rate)
{
	struct leia_scam_rate_check rc;
	leia_scam_rate_check_init(&rc, asked);
	enum leia_scam_rate_state st = rc.state;
	uint32_t decided = 0, i = 0;
	for (; i < max && decided == 0; i++) {
		st = push1(&rc, MS(2000) + (int64_t)i * period, &decided);
	}
	if (decided != 0) {
		check_sticky(&rc, st, period);
	}
	CHECK(decided <= 1);
	*out_pushed = i;
	*out_rate = rc.rate;
	return st;
}

/*!
 * A fast stream at @p period with a delivery stall: after the skipped stamps
 * and @p before frames, @p stall_ns of nothing (the frames in it dropped before
 * us), then the stream again. Stamps keep the sensor grid (a dropped frame does
 * not shift the next one).
 */
static struct leia_scam_rate_check
run_stall(int asked, int64_t period, uint32_t before, int64_t stall_ns, uint32_t max)
{
	struct leia_scam_rate_check rc;
	leia_scam_rate_check_init(&rc, asked);
	uint32_t decided = 0;
	const int64_t t0 = MS(3000);
	const int64_t skip_frames = stall_ns / period; // frames lost in the stall
	for (uint32_t i = 0; i < max && decided == 0; i++) {
		int64_t f = (int64_t)i;
		if (i >= LEIA_SCAM_RATE_SKIP + before) {
			f += skip_frames;
		}
		push1(&rc, t0 + f * period, &decided);
	}
	CHECK(decided == 1);
	return rc;
}

static void
test_rate_check(void)
{
	uint32_t pushed = 0;
	double rate = 0.0;
	const int64_t p90 = 11111111;
	// Off: nothing to measure, and no period for the gate.
	{
		struct leia_scam_rate_check rc;
		leia_scam_rate_check_init(&rc, 0);
		bool d = true;
		CHECK(leia_scam_rate_check_push(&rc, MS(1), &d) == LEIA_SCAM_RATE_OFF && !d);
		CHECK(leia_scam_rate_check_period_ns(&rc) == 0);
	}
	// Clean fast stream: 90 asked, 90.05 delivered, honoured after the skipped
	// stamps + ~1 s; nothing long.
	{
		struct leia_scam_rate_check rc;
		leia_scam_rate_check_init(&rc, 90);
		CHECK(leia_scam_rate_check_period_ns(&rc) == p90); // before the verdict: the asked period
		uint32_t decided = 0, i = 0;
		enum leia_scam_rate_state st = rc.state;
		for (; i < 1000 && decided == 0; i++) {
			st = push1(&rc, MS(2000) + (int64_t)i * 11105000, &decided);
		}
		CHECK(st == LEIA_SCAM_RATE_HONOURED);
		CHECK(rc.rate > 89.9 && rc.rate < 90.2);
		CHECK(rc.delivered > 89.9 && rc.delivered < 90.2);
		CHECK(i >= LEIA_SCAM_RATE_SKIP + 90 && i <= LEIA_SCAM_RATE_SKIP + 92);
		CHECK(rc.long_gaps == 0);
		CHECK(rc.max_gap_ns == 11105000);
		CHECK(leia_scam_rate_check_period_ns(&rc) == 11105000); // verified: the median
		check_sticky(&rc, st, 11105000);
	}
	// The device run that fell back wrongly: a fast stream that stalls once at
	// the start (~262 ms, the frames in it dropped), 62 stamps over ~1 s.
	// count / span says ~61 of 90; the median says 90: honoured.
	{
		struct leia_scam_rate_check rc = run_stall(90, p90, 2, MS(262), 1000);
		CHECK(rc.state == LEIA_SCAM_RATE_HONOURED);
		CHECK(rc.rate > 89.9 && rc.rate < 90.1);
		CHECK(rc.delivered < 0.9 * 90); // what the old check decided on
		CHECK(rc.long_gaps == 1);
		CHECK(rc.max_gap_ns >= MS(262) && rc.max_gap_ns <= MS(262) + p90);
		CHECK(leia_scam_rate_check_period_ns(&rc) == p90);
	}
	// A 250 ms stall mid-window, plus frames dropped here and there.
	{
		struct leia_scam_rate_check rc;
		leia_scam_rate_check_init(&rc, 90);
		uint32_t decided = 0;
		int64_t f = 0;
		for (uint32_t i = 0; i < 1000 && decided == 0; i++, f++) {
			if (i == LEIA_SCAM_RATE_SKIP + 30) {
				f += MS(250) / p90; // the stall
			}
			if (i > LEIA_SCAM_RATE_SKIP && i % 9 == 0) {
				f++; // a frame dropped at the reader
			}
			push1(&rc, MS(4000) + f * p90, &decided);
		}
		CHECK(decided == 1 && rc.state == LEIA_SCAM_RATE_HONOURED);
		CHECK(rc.rate > 89.9 && rc.rate < 90.1);
		CHECK(rc.long_gaps >= 5); // the stall + the dropped frames, all visible
		CHECK(rc.max_gap_ns >= MS(250));
	}
	// The HAL ignored the request and kept its listed rate (~29.4): not
	// honoured, about 1 s in, and the median is the normal period.
	CHECK(run_check(90, 34000000, 1000, &pushed, &rate) == LEIA_SCAM_RATE_NOT_HONOURED);
	CHECK(rate > 29.0 && rate < 30.0);
	CHECK(pushed <= LEIA_SCAM_RATE_SKIP + 31);
	// ... and a stall in a normal-rate stream does not turn it into a pass.
	{
		struct leia_scam_rate_check rc = run_stall(90, 33333333, 5, MS(300), 1000);
		CHECK(rc.state == LEIA_SCAM_RATE_NOT_HONOURED);
		CHECK(rc.rate > 29.9 && rc.rate < 30.1);
		CHECK(rc.long_gaps == 1);
		CHECK(leia_scam_rate_check_period_ns(&rc) == p90); // not honoured: the asked period (n = 1 after the rebuild)
	}
	// 90 asked, 60 delivered: not honoured (the decimation factor would be wrong).
	CHECK(run_check(90, 16666667, 1000, &pushed, &rate) == LEIA_SCAM_RATE_NOT_HONOURED);
	// 60 asked, 60.04 delivered: honoured; 55 still is (>= 0.9 x 60 = 54).
	CHECK(run_check(60, 16655560, 1000, &pushed, &rate) == LEIA_SCAM_RATE_HONOURED);
	CHECK(run_check(60, 18181818, 1000, &pushed, &rate) == LEIA_SCAM_RATE_HONOURED);
	// 60 asked, 50 delivered: not.
	CHECK(run_check(60, 20000000, 1000, &pushed, &rate) == LEIA_SCAM_RATE_NOT_HONOURED);
	// Jittery stamps (+/- 2 ms around 90, and a pseudo-random +/- 3 ms): the
	// median holds; the same jitter around 30 is still not honoured.
	{
		for (int pass = 0; pass < 2; pass++) {
			const int64_t period = pass == 0 ? p90 : 33333333;
			struct leia_scam_rate_check rc;
			leia_scam_rate_check_init(&rc, 90);
			uint32_t decided = 0;
			srand(1234);
			for (uint32_t i = 0; i < 1000 && decided == 0; i++) {
				const int64_t j = (i & 1) ? MS(2) : -MS(2);
				const int64_t r = (int64_t)(rand() % 6001 - 3000) * 1000; // +/- 3 ms
				push1(&rc, MS(6000) + (int64_t)i * period + j + r, &decided);
			}
			CHECK(decided == 1);
			if (pass == 0) {
				CHECK(rc.state == LEIA_SCAM_RATE_HONOURED);
				CHECK(rc.rate > 85.0 && rc.rate < 95.0);
			} else {
				CHECK(rc.state == LEIA_SCAM_RATE_NOT_HONOURED);
				CHECK(rc.rate > 28.0 && rc.rate < 32.0);
			}
		}
	}
	// Too few stamps: still measuring (short of the span).
	CHECK(run_check(90, p90, 40, &pushed, &rate) == LEIA_SCAM_RATE_MEASURING);
	// Too few intervals although the span is there (a long stall ate it): still
	// measuring until LEIA_SCAM_RATE_MIN_INTERVALS, then decided from them.
	{
		struct leia_scam_rate_check rc;
		leia_scam_rate_check_init(&rc, 90);
		uint32_t decided = 0;
		for (int i = 0; i < LEIA_SCAM_RATE_SKIP; i++) {
			push1(&rc, MS(1) + i, &decided);
		}
		int64_t t = MS(7000);
		for (int i = 0; i < 5; i++, t += p90) {
			push1(&rc, t, &decided);
		}
		t += MS(1500); // a 1.5 s stall: the span is long, 5 intervals are not enough
		CHECK(push1(&rc, t, &decided) == LEIA_SCAM_RATE_MEASURING && decided == 0);
		enum leia_scam_rate_state st = LEIA_SCAM_RATE_MEASURING;
		uint32_t more = 0;
		while (decided == 0 && more < 100) {
			t += p90;
			st = push1(&rc, t, &decided);
			more++;
		}
		CHECK(decided == 1 && st == LEIA_SCAM_RATE_HONOURED);
		CHECK(rc.n_iv == LEIA_SCAM_RATE_MIN_INTERVALS);
		CHECK(rc.long_gaps == 1);
	}
	// The interval buffer fills before the span (a stamp rate far above any
	// asked one): decided when full, never written past.
	{
		struct leia_scam_rate_check rc;
		leia_scam_rate_check_init(&rc, 90);
		uint32_t decided = 0, i = 0;
		for (; i < 1000 && decided == 0; i++) {
			push1(&rc, MS(8000) + (int64_t)i * MS(1), &decided);
		}
		CHECK(decided == 1 && rc.state == LEIA_SCAM_RATE_HONOURED);
		CHECK(rc.n_iv == LEIA_SCAM_RATE_MAX_INTERVALS);
	}
	// The first stamps of a session are skipped: a burst there does not count.
	{
		struct leia_scam_rate_check rc;
		leia_scam_rate_check_init(&rc, 90);
		bool d = false;
		for (int i = 0; i < LEIA_SCAM_RATE_SKIP; i++) {
			leia_scam_rate_check_push(&rc, MS(10) + i, &d); // 1 ns apart
		}
		enum leia_scam_rate_state st = LEIA_SCAM_RATE_MEASURING;
		for (int i = 0; i < 200 && !d; i++) {
			st = leia_scam_rate_check_push(&rc, MS(100) + (int64_t)i * 33333333, &d);
		}
		CHECK(d && st == LEIA_SCAM_RATE_NOT_HONOURED);
		CHECK(rc.rate > 29.9 && rc.rate < 30.1);
	}
	// A stamp that goes back restarts the window (no negative or huge interval).
	{
		struct leia_scam_rate_check rc;
		leia_scam_rate_check_init(&rc, 90);
		bool d = false;
		for (int i = 0; i < 50; i++) {
			leia_scam_rate_check_push(&rc, MS(5000) + (int64_t)i * p90, &d);
		}
		CHECK(!d);
		enum leia_scam_rate_state st = LEIA_SCAM_RATE_MEASURING;
		int i = 0;
		for (; i < 500 && !d; i++) {
			st = leia_scam_rate_check_push(&rc, MS(100) + (int64_t)i * p90, &d);
		}
		CHECK(d && st == LEIA_SCAM_RATE_HONOURED);
		CHECK(i >= 90); // measured over the new window, not across the jump
		CHECK(rc.max_gap_ns == p90);
	}
}

int
main(void)
{
	test_parse();
	test_session_rate();
	test_decim_factor();
	test_decim_take();
	test_rate_check();
	if (g_fail != 0) {
		fprintf(stderr, "%d check(s) failed\n", g_fail);
		return 1;
	}
	printf("test_stereo_camera_android_fast: all checks passed\n");
	return 0;
}
