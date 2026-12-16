// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Host unit test: the front pair on two separate capture sessions
 *         (leia_scam_separate.h): the gate, the route, what a failure on it means, the
 *         pairing of two free-running streams, the exposure follower's update rule.
 *
 * The pairing is judged on whole simulated sessions. Lens L runs at period P,
 * lens R at a slightly different period (so the R - L gap drifts without
 * bound, either sign), each from its own random start phase, each image
 * stamped with its own start of exposure (plus noise) and delivered after its
 * own latency (plus jitter), so the two queues fill out of step. The pairer
 * below is the driver's (on_eye_sep_locked): the partner nearest the
 * follower's target within its tolerance, a pair only when both eyes are
 * newer than the last pair's, then each side cut at its own image. The truth
 * is the pair's own two stamps: their gap, and that neither eye repeats or
 * goes back.
 *
 * Build with -DTEST_NEAREST_ONLY to pair every image with the nearest partner
 * and no follower (no hysteresis): the profiles that cross half a period with
 * stamp noise must then FAIL (the pairing flaps and drops pairs at every
 * flap). That is the evidence the tests pin the follower.
 */

#include "leia_scam_separate.h"

#include "leia_stereo_camera_android_modes.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail = 0;

#define CHECK(cond)                                                                                                    \
	do {                                                                                                           \
		if (!(cond)) {                                                                                         \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                 \
			g_fail++;                                                                                      \
		}                                                                                                      \
	} while (0)

#define MS(x) ((int64_t)llround((x)*1e6))

static uint32_t g_rng = 4242u;
//! Deterministic noise in [-1, 1].
static double
noise1(void)
{
	g_rng = g_rng * 1664525u + 1013904223u;
	return (double)(g_rng >> 8) / (double)(1u << 23) - 1.0;
}

/*
 *
 * The gate: on by default on one model only, a property decides either way.
 *
 */

static void
test_gate(void)
{
	CHECK(leia_scam_front_gate("NP02J", ""));
	CHECK(leia_scam_front_gate("NP02J", NULL));

	// Every other model, near misses included, and a model that is not known.
	const char *others[] = {"NP02", "NP02J ", " NP02J", "NP02JA", "NP02K", "np02j", "other", "unknown"};
	for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
		CHECK(!leia_scam_front_gate(others[i], ""));
		CHECK(!leia_scam_front_gate(others[i], NULL));
		CHECK(!leia_scam_front_gate(others[i], "0"));
		CHECK(leia_scam_front_gate(others[i], "1"));
	}
	CHECK(!leia_scam_front_gate("", ""));
	CHECK(!leia_scam_front_gate("", NULL));
	CHECK(!leia_scam_front_gate(NULL, NULL));

	// The property wins on every model, both ways.
	CHECK(!leia_scam_front_gate("NP02J", "0"));
	CHECK(!leia_scam_front_gate("NP02J", "false"));
	CHECK(!leia_scam_front_gate("NP02J", "off"));
	CHECK(leia_scam_front_gate("NP02J", "1"));
	CHECK(leia_scam_front_gate("", "1"));
	CHECK(!leia_scam_front_gate("", "0"));
	CHECK(leia_scam_front_gate(NULL, "1"));

	// Forced on, the rear pair and a calibrated pair still take the logical camera.
	struct leia_scam_route_in in = {true, false, leia_scam_front_gate("other", "1"), true, false};
	CHECK(leia_scam_route_pick(&in, NULL) == LEIA_SCAM_ROUTE_SEPARATE);
	in.sync_calibrated = true;
	CHECK(leia_scam_route_pick(&in, NULL) == LEIA_SCAM_ROUTE_LOGICAL);
	in.sync_calibrated = false;
	in.front = false;
	CHECK(leia_scam_route_pick(&in, NULL) == LEIA_SCAM_ROUTE_LOGICAL);
	in.front = true;
	in.switch_on = leia_scam_front_gate("other", "");
	CHECK(leia_scam_route_pick(&in, NULL) == LEIA_SCAM_ROUTE_LOGICAL);
}

/*
 *
 * Route and failure decisions.
 *
 */

static void
test_route(void)
{
	struct leia_scam_route_in in = {true, false, true, true, false};
	enum leia_scam_route_why why;
	CHECK(leia_scam_route_pick(&in, &why) == LEIA_SCAM_ROUTE_SEPARATE);
	CHECK(why == LEIA_SCAM_ROUTE_WHY_FREE_RUNNING);

	struct leia_scam_route_in rear = in;
	rear.front = false;
	CHECK(leia_scam_route_pick(&rear, &why) == LEIA_SCAM_ROUTE_LOGICAL && why == LEIA_SCAM_ROUTE_WHY_REAR);

	struct leia_scam_route_in cal = in;
	cal.sync_calibrated = true;
	CHECK(leia_scam_route_pick(&cal, &why) == LEIA_SCAM_ROUTE_LOGICAL && why == LEIA_SCAM_ROUTE_WHY_CALIBRATED);

	struct leia_scam_route_in off = in;
	off.switch_on = false;
	CHECK(leia_scam_route_pick(&off, &why) == LEIA_SCAM_ROUTE_LOGICAL && why == LEIA_SCAM_ROUTE_WHY_SWITCH_OFF);

	struct leia_scam_route_in ids = in;
	ids.have_lens_ids = false;
	CHECK(leia_scam_route_pick(&ids, &why) == LEIA_SCAM_ROUTE_LOGICAL && why == LEIA_SCAM_ROUTE_WHY_NO_LENS_IDS);

	struct leia_scam_route_in fb = in;
	fb.fell_back = true;
	CHECK(leia_scam_route_pick(&fb, &why) == LEIA_SCAM_ROUTE_LOGICAL && why == LEIA_SCAM_ROUTE_WHY_FELL_BACK);

	// The rear pair stays logical whatever the switch says, a calibrated pair too.
	struct leia_scam_route_in rear_cal = {false, true, true, true, false};
	CHECK(leia_scam_route_pick(&rear_cal, NULL) == LEIA_SCAM_ROUTE_LOGICAL);
	CHECK(leia_scam_route_why_str(LEIA_SCAM_ROUTE_WHY_SWITCH_OFF) != NULL);

	// Failures that say nothing about the route keep it; the rest fall back.
	CHECK(leia_scam_sep_on_failure(LEIA_SCAM_SEP_FAIL_REFUSED) == LEIA_SCAM_SEP_RETRY);
	CHECK(leia_scam_sep_on_failure(LEIA_SCAM_SEP_FAIL_TAKEN) == LEIA_SCAM_SEP_RETRY);
	CHECK(leia_scam_sep_on_failure(LEIA_SCAM_SEP_FAIL_OURS_BUSY) == LEIA_SCAM_SEP_RETRY);
	CHECK(leia_scam_sep_on_failure(LEIA_SCAM_SEP_FAIL_TOO_MANY) == LEIA_SCAM_SEP_FALL_BACK);
	CHECK(leia_scam_sep_on_failure(LEIA_SCAM_SEP_FAIL_CONFIG) == LEIA_SCAM_SEP_FALL_BACK);
	CHECK(leia_scam_sep_on_failure(LEIA_SCAM_SEP_FAIL_OTHER) == LEIA_SCAM_SEP_FALL_BACK);

	// Started, but no pair ever came: a stall falls back at once, a device error the second time,
	// a lens taken away never.
	CHECK(leia_scam_sep_on_no_pair(true, false, 1) == LEIA_SCAM_SEP_FALL_BACK);
	CHECK(leia_scam_sep_on_no_pair(false, false, 1) == LEIA_SCAM_SEP_RETRY);
	CHECK(leia_scam_sep_on_no_pair(false, false, 2) == LEIA_SCAM_SEP_FALL_BACK);
	CHECK(leia_scam_sep_on_no_pair(true, true, 5) == LEIA_SCAM_SEP_RETRY);
	CHECK(leia_scam_sep_on_no_pair(false, true, 5) == LEIA_SCAM_SEP_RETRY);
}

/*
 *
 * Exposure follower's update rule.
 *
 */

static void
test_ae(void)
{
	struct leia_scam_sep_ae none = {0};
	struct leia_scam_sep_ae a = {0};
	CHECK(!leia_scam_sep_ae_changed(&none, &none)); // nothing reported: nothing to do

	a.have_exposure = a.have_iso = a.have_gains = a.have_xform = true;
	a.exposure_ns = 20000000;
	a.iso = 400;
	a.gains[0] = 2.0f;
	a.gains[1] = a.gains[2] = 1.0f;
	a.gains[3] = 1.6f;
	for (int i = 0; i < 9; i++) {
		a.xform[2 * i] = (i % 4 == 0) ? 1024 : 0;
		a.xform[2 * i + 1] = 1024;
	}
	CHECK(leia_scam_sep_ae_changed(&none, &a)); // first result: apply
	CHECK(!leia_scam_sep_ae_changed(&a, &a));
	{ // low light: only the gain after the sensor moves
		struct leia_scam_sep_ae g = a, h;
		g.have_boost = true;
		g.boost = 100;
		CHECK(leia_scam_sep_ae_changed(&a, &g));
		h = g;
		h.boost = 1000;
		CHECK(leia_scam_sep_ae_changed(&g, &h));
		CHECK(!leia_scam_sep_ae_changed(&h, &h));
	}

	struct leia_scam_sep_ae b = a;
	b.exposure_ns = 20100000; // +0.5 %
	CHECK(!leia_scam_sep_ae_changed(&a, &b));
	b.exposure_ns = 20400000; // +2 %
	CHECK(leia_scam_sep_ae_changed(&a, &b));

	b = a;
	b.iso = 403;
	CHECK(!leia_scam_sep_ae_changed(&a, &b));
	b.iso = 420;
	CHECK(leia_scam_sep_ae_changed(&a, &b));

	b = a;
	b.gains[3] = 1.605f;
	CHECK(!leia_scam_sep_ae_changed(&a, &b));
	b.gains[3] = 1.7f;
	CHECK(leia_scam_sep_ae_changed(&a, &b));

	b = a;
	b.xform[0] = 1030; // 1.006
	CHECK(!leia_scam_sep_ae_changed(&a, &b));
	b.xform[0] = 1100; // 1.074
	CHECK(leia_scam_sep_ae_changed(&a, &b));

	// A tag that goes missing is no reason to update; one that appears is.
	b = a;
	b.have_gains = false;
	CHECK(!leia_scam_sep_ae_changed(&a, &b));
	struct leia_scam_sep_ae c = a;
	c.have_xform = false;
	CHECK(leia_scam_sep_ae_changed(&c, &a));
}

/*
 *
 * Pairing of two free-running streams.
 *
 */

struct img
{
	int eye;
	int64_t ts;     //!< its own start of exposure, as stamped
	int64_t truth;  //!< the true start of exposure
	int64_t arrive; //!< when the reader gets it
};

static int
by_arrival(const void *a, const void *b)
{
	const struct img *x = a, *y = b;
	return x->arrive < y->arrive ? -1 : x->arrive > y->arrive ? 1 : (x->eye - y->eye);
}

struct profile
{
	const char *name;
	int64_t period;     //!< lens L's period
	double drift_ms_s;  //!< d(R - L)/dt: lens R's period is P (1 - drift)
	double dur_s;
	double noise_ms;    //!< stamp noise per image (uniform +-)
	double lat_ms[2];   //!< each lens's delivery latency
	double jitter_ms;   //!< delivery jitter (uniform 0..)
	int drop_every;     //!< lens L loses one image every this many (0 = never)
	bool flaps;         //!< the profile crosses half a period with noise (the mutation must fail it)
};

struct outcome
{
	uint64_t pairs, frames_min;
	uint64_t order_drops;   //!< pairs refused for an eye that repeats or goes back
	uint32_t steps;         //!< the follower's own count
	uint32_t flips;         //!< consecutive published pairs whose gap moved by over half a period
	double worst_gap_ms;    //!< max |R - L| of a published pair (true starts)
	double bound_ms;
	bool monotonic;
	double expected_steps;
};

#define DEPTH 4

static struct outcome
run(const struct profile *p, double start_gap_ms)
{
	const int64_t P = p->period;
	// R's period such that R - L moves by drift_ms_s per second.
	const double pr = (double)P * (1.0 - p->drift_ms_s * 1e-3);
	const int64_t t0 = 7000LL * 1000 * 1000 * 1000;
	const size_t n_l = (size_t)(p->dur_s * 1e9 / (double)P);
	const size_t n_r = (size_t)(p->dur_s * 1e9 / pr);
	struct img *ev = calloc(n_l + n_r, sizeof(*ev));
	size_t n = 0;
	for (size_t k = 0; k < n_l; k++) {
		if (p->drop_every > 0 && k % (size_t)p->drop_every == (size_t)p->drop_every - 1) {
			continue;
		}
		const int64_t truth = t0 + (int64_t)k * P;
		ev[n++] = (struct img){0, truth + MS(p->noise_ms * noise1()), truth,
		                       truth + MS(p->lat_ms[0] + p->jitter_ms * (noise1() + 1.0) / 2.0)};
	}
	for (size_t k = 0; k < n_r; k++) {
		const int64_t truth = t0 + MS(start_gap_ms) + (int64_t)llround((double)k * pr);
		ev[n++] = (struct img){1, truth + MS(p->noise_ms * noise1()), truth,
		                       truth + MS(p->lat_ms[1] + p->jitter_ms * (noise1() + 1.0) / 2.0)};
	}
	qsort(ev, n, sizeof(*ev), by_arrival);

	struct leia_scam_sep_follow f;
	leia_scam_sep_follow_reset(&f);
	struct img q[2][DEPTH + 1];
	size_t qn[2] = {0, 0};
	int64_t last_ts[2] = {0, 0}, last_pub[2] = {0, 0};
	int64_t period[2] = {0, 0}, period_seen = 0;
	bool have_gap = false;
	int64_t prev_gap = 0;
	struct outcome o = {0};
	o.monotonic = true;
	o.frames_min = n_l < n_r ? n_l : n_r;
	o.expected_steps = fabs(p->drift_ms_s * p->dur_s) / ((double)P / 1e6);
	// The bound: half a period, plus how far past it the follower lets the
	// gap go (the margin's switch point P/16 past it, the dwell and the window
	// at the drift), plus the noise of both stamps.
	o.bound_ms = (double)P / 2e6 + (double)P / 16e6 + fabs(p->drift_ms_s) * 1.7 + 2.0 * p->noise_ms + 0.05;
	for (size_t i = 0; i < n; i++) {
		const struct img im = ev[i];
		const int e = im.eye;
		if (last_ts[e] != 0 && im.ts > last_ts[e]) {
			period[e] = leia_scam_sep_period_update(period[e], im.ts - last_ts[e]);
			period_seen = period[e];
		}
		last_ts[e] = im.ts;
		int64_t target, tol;
#ifdef TEST_NEAREST_ONLY
		target = im.ts;
		tol = period_seen > 0 ? period_seen / 2 : MS(8);
#else
		leia_scam_sep_follow_target(&f, im.ts, e == 0, period_seen, MS(8), &target, &tol);
#endif
		int64_t cand[DEPTH + 1];
		for (size_t k = 0; k < qn[1 - e]; k++) {
			cand[k] = q[1 - e][k].ts;
		}
		const int pick = leia_scam_pair_pick(cand, qn[1 - e], target, tol);
		if (pick >= 0) {
			const struct img other = q[1 - e][pick];
			const struct img l = e == 0 ? im : other, r = e == 0 ? other : im;
			if (l.ts > last_pub[0] && r.ts > last_pub[1]) {
				o.pairs++;
				const double g = fabs((double)(r.truth - l.truth)) / 1e6;
				if (g > o.worst_gap_ms) {
					o.worst_gap_ms = g;
				}
				if (last_pub[0] != 0 && (l.ts <= last_pub[0] || r.ts <= last_pub[1])) {
					o.monotonic = false;
				}
				last_pub[0] = l.ts;
				last_pub[1] = r.ts;
				const int64_t gap = r.ts - l.ts;
				if (have_gap && llabs(gap - prev_gap) > p->period / 2) {
					o.flips++;
				}
				have_gap = true;
				prev_gap = gap;
				leia_scam_sep_follow_feed(&f, l.ts, r.ts, period_seen);
			} else {
				o.order_drops++;
			}
			// Each side cut at its own image of the pair.
			const int64_t cut[2] = {l.ts, r.ts};
			for (int s = 0; s < 2; s++) {
				size_t w = 0;
				for (size_t k = 0; k < qn[s]; k++) {
					if (q[s][k].ts > cut[s]) {
						q[s][w++] = q[s][k];
					}
				}
				qn[s] = w;
			}
			continue;
		}
		q[e][qn[e]++] = im;
		while (qn[e] > DEPTH) {
			memmove(&q[e][0], &q[e][1], (qn[e] - 1) * sizeof(q[e][0]));
			qn[e]--;
		}
	}
	o.steps = f.steps;
	free(ev);
	return o;
}

static const struct profile k_profiles[] = {
    // The soak: -0.3 ms/s at 30 fps, ten minutes, the lenses delivered 6 ms apart.
    {"soak 30 fps -0.30 ms/s", 33333333, -0.30, 600.0, 0.02, {82.0, 76.0}, 4.0, 0, true},
    {"30 fps -0.60 ms/s", 33333333, -0.60, 300.0, 0.02, {80.0, 80.0}, 4.0, 0, true},
    {"30 fps +0.40 ms/s", 33333333, +0.40, 300.0, 0.02, {76.0, 96.0}, 6.0, 0, true},
    {"60 fps -0.30 ms/s", 16666667, -0.30, 300.0, 0.02, {45.0, 40.0}, 3.0, 0, true},
    {"90 fps +0.30 ms/s", 11111111, +0.30, 240.0, 0.02, {35.0, 30.0}, 2.0, 0, true},
    // Noisy stamps near half a period: the follower must not flap.
    {"30 fps -0.30 ms/s noisy", 33333333, -0.30, 300.0, 0.40, {80.0, 76.0}, 4.0, 0, true},
    // A lens that loses an image now and then.
    {"30 fps -0.30 ms/s drops", 33333333, -0.30, 300.0, 0.02, {80.0, 76.0}, 4.0, 97, true},
    // A lens delivered a whole period (and more) later than the other.
    {"30 fps late right lens", 33333333, -0.50, 300.0, 0.02, {60.0, 105.0}, 4.0, 0, true},
    // Locked periods: nothing to follow.
    {"30 fps no drift", 33333333, 0.0, 120.0, 0.02, {80.0, 76.0}, 4.0, 0, false},
};

static void
test_pairing(void)
{
	const double starts[] = {-16.0, -9.5, 0.3, 7.0, 15.9};
	for (size_t i = 0; i < sizeof(k_profiles) / sizeof(k_profiles[0]); i++) {
		const struct profile *p = &k_profiles[i];
		for (size_t s = 0; s < sizeof(starts) / sizeof(starts[0]); s++) {
			const double start = starts[s] * ((double)p->period / 33333333.0);
			const struct outcome o = run(p, start);
			const uint64_t drops = p->drop_every > 0 ? o.frames_min / (uint64_t)p->drop_every : 0;
			// Every lens image of the slower lens pairs, less one per step, the
			// lost images, and the start.
			const uint64_t want = o.frames_min - drops - (uint64_t)o.flips - 4;
			const bool ok_gap = o.worst_gap_ms <= o.bound_ms;
			const bool ok_pairs = o.pairs >= want;
			const bool ok_steps = fabs((double)o.flips - o.expected_steps) <= 1.0;
			const bool ok_drops = o.order_drops <= (uint64_t)o.flips + 1;
			if (!ok_gap || !ok_pairs || !ok_steps || !ok_drops || !o.monotonic) {
				fprintf(stderr,
				        "  %-28s start %+6.1f ms: pairs %llu of %llu (want >= %llu), flips %u / follower steps %u (expected "
				        "%.1f), order drops %llu, worst |gap| %.3f ms (bound %.3f), monotonic %d\n",
				        p->name, start, (unsigned long long)o.pairs, (unsigned long long)o.frames_min,
				        (unsigned long long)want, o.flips, o.steps, o.expected_steps, (unsigned long long)o.order_drops,
				        o.worst_gap_ms, o.bound_ms, o.monotonic);
			}
			CHECK(ok_gap);
			CHECK(ok_pairs);
			CHECK(ok_steps);
			CHECK(ok_drops);
			CHECK(o.monotonic);
		}
	}
}

/*
 *
 * The follower alone.
 *
 */

static void
test_follow_unit(void)
{
	const int64_t P = 33333333;
	struct leia_scam_sep_follow f;
	leia_scam_sep_follow_reset(&f);
	int64_t target, tol;
	// Nothing known: the image's own stamp, half a period (or the fallback with no period).
	leia_scam_sep_follow_target(&f, MS(1000), true, P, MS(8), &target, &tol);
	CHECK(target == MS(1000) && tol == P / 2);
	leia_scam_sep_follow_target(&f, MS(1000), true, 0, MS(8), &target, &tol);
	CHECK(target == MS(1000) && tol == MS(8));
	// One pair with R 10 ms after L: aim at it from both sides.
	CHECK(leia_scam_sep_follow_feed(&f, MS(1000), MS(1010), P) == 0);
	leia_scam_sep_follow_target(&f, MS(2000), true, P, MS(8), &target, &tol);
	CHECK(target == MS(2010));
	leia_scam_sep_follow_target(&f, MS(2010), false, P, MS(8), &target, &tol);
	CHECK(target == MS(2000));
	// A gap held just past half a period (inside the margin) for long: no step.
	leia_scam_sep_follow_reset(&f);
	int64_t t = MS(5000);
	for (int k = 0; k < 300; k++, t += P) {
		CHECK(leia_scam_sep_follow_feed(&f, t, t + P / 2 + MS(1.5), P) == 0);
	}
	CHECK(f.steps == 0);
	// Past the margin: one step after the dwell, toward 0 (the right eye's
	// partner one frame earlier), and the target moves by a period.
	int step = 0, at = -1;
	for (int k = 0; k < 120 && at < 0; k++, t += P) {
		const int s = leia_scam_sep_follow_feed(&f, t, t + P / 2 + MS(3.0), P);
		if (s != 0) {
			step = s;
			at = k;
		}
	}
	CHECK(step == -1);
	CHECK(at >= 29 && at <= 45); // about a second (the dwell) after the first sample past it
	CHECK(f.steps == 1);
	CHECK(llabs(f.gap_ns - (P / 2 + MS(3.0) - P)) < MS(0.01));
	// Hold-off kept across the rebase: an immediate swing back does not step within 5 s.
	int back = 0;
	for (int k = 0; k < 140; k++, t += P) { // 4.7 s
		back += leia_scam_sep_follow_feed(&f, t, t - P / 2 - MS(3.0), P) != 0;
	}
	CHECK(back == 0);
}

int
main(void)
{
	test_gate();
	test_route();
	test_ae();
	test_follow_unit();
	test_pairing();
	if (g_fail != 0) {
		fprintf(stderr, "%d check(s) failed\n", g_fail);
		return 1;
	}
	printf("test_scam_separate: all checks passed\n");
	return 0;
}
