// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Host unit test: the session's pairing decision from the first request
 *         to the last (leia_scam_follow_*: the lens-phase lock, then the
 *         re-lock, and what identical per-lens stamps mean), fed with whole
 *         simulated sessions shaped like the measured ones.
 *
 * A session is a stream of requests at period P. Lens L starts frame k at
 * L_k = t0 + k P (+ its own steps), lens R at L_k + g(t), the true R - L gap.
 * The HAL reports, per request, either each lens's own start (REAL) or one
 * stamp for both (COPY: the logical stamp = L_k). The truth the test judges
 * is the residual of the pairing, g(t) + shift x P: the capture-time distance
 * between the two eyes of a published pair.
 *
 * Build with -DTEST_DECIDE_ONCE to run every profile with cfg.follow = false
 * (the old behaviour, debug.dxr.leia.scam_phase_relock=0): the profiles whose
 * gap moves after the start must then FAIL. That is the evidence the tests
 * pin the following, not just the start.
 */

#include "leia_stereo_camera_android_relock.h"

#include <math.h>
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

#define MS(x) ((int64_t)llround((x)*1e6))

#ifdef TEST_DECIDE_ONCE
static const bool k_follow = false;
#else
static const bool k_follow = true;
#endif

//! 30, 60 and 90 fps request periods.
static const int64_t k_periods[] = {33333333, 16666667, 11111111};
#define N_PERIODS (sizeof(k_periods) / sizeof(k_periods[0]))

static uint32_t g_rng = 2024u;
//! Deterministic noise in [-1, 1].
static double
noise1(void)
{
	g_rng = g_rng * 1664525u + 1013904223u;
	return (double)(g_rng >> 8) / (double)(1u << 23) - 1.0;
}

struct profile
{
	const char *name;
	//! True R - L gap at time t (s), ms.
	double (*gap)(double t, const struct profile *p);
	double g0, g1, rate; //!< ramp from g0 toward g1 at rate ms/s, then flat
	//! Lens L steps its timing by step_ms at step_t (s); the gap moves by -step_ms. 0 = none.
	double step_t, step_ms;
	//! The HAL reports copies from copy_from (s) until copy_until (s); copy_from < 0 = never.
	double copy_from, copy_until;
	//! When > 0: copies start the first time the true gap crosses 0.
	bool copy_at_zero;
	double noise_ms; //!< per-lens stamp noise (each lens), ms
	double dur;      //!< seconds
	bool sync_calibrated;
};

static double
gap_ramp(double t, const struct profile *p)
{
	double g = p->g1 == p->g0 ? p->g0 : p->g0 + (p->g1 > p->g0 ? 1.0 : -1.0) * p->rate * t;
	if ((p->g1 > p->g0 && g > p->g1) || (p->g1 < p->g0 && g < p->g1)) {
		g = p->g1;
	}
	if (p->step_ms != 0.0 && t >= p->step_t) {
		g -= p->step_ms;
	}
	return g;
}

struct result
{
	int final_shift;
	double final_residual_ms;
	uint32_t shift_changes;
	enum leia_scam_stamp_kind final_kind;
	uint32_t to_copy, to_real;
	//! Requests whose |true residual| exceeded the bound (P/2 + margin), and how long that lasted at most in a row (s).
	uint32_t over;
	double worst_run_s;
	double worst_residual_ms; //!< over the whole session after the lock decided
};

static struct result
run(const struct profile *p, int64_t period)
{
	struct leia_scam_phase_cfg pc = {0};
	pc.samples = 12;
	pc.threshold_ns = MS(3);
	pc.max_reopens = 4;
	pc.repair = true;
	pc.reopen = false; // the front pair's default
	struct leia_scam_phase_lock l;
	leia_scam_phase_init(&l, &pc);
	struct leia_scam_follow_cfg fc = {k_follow, true, p->sync_calibrated};
	struct leia_scam_follow f;
	leia_scam_follow_init(&f, &fc);

	struct result r = {0};
	const int64_t t0 = 5000LL * 1000 * 1000 * 1000; // sensor stamps: never 0-based
	const double bound = (double)period / 2e6 + (double)leia_scam_relock_margin_ns(period) / 1e6;
	bool copying = false, copy_done = false;
	double prev_g = p->g0, run_s = 0.0;
	const int64_t n = (int64_t)(p->dur * 1e9 / (double)period);
	for (int64_t k = 0; k < n; k++) {
		const double t = (double)k * (double)period / 1e9;
		const double g = p->gap(t, p);
		const int64_t lstep = (p->step_ms != 0.0 && t >= p->step_t) ? MS(p->step_ms) : 0;
		const int64_t L = t0 + k * period + lstep;
		const int64_t R = L + MS(g);
		if (p->copy_at_zero && !copying && !copy_done && ((prev_g > 0) != (g > 0))) {
			copying = true;
		} else if (!p->copy_at_zero && p->copy_from >= 0.0) {
			copying = t >= p->copy_from && (p->copy_until <= 0.0 || t < p->copy_until);
		}
		if (p->copy_at_zero && copying && p->copy_until > 0.0 && t >= p->copy_until) {
			copying = false;
			copy_done = true;
		}
		prev_g = g;
		int64_t ls = L, rs = R;
		if (copying) {
			rs = ls = L;
		} else {
			if (p->noise_ms > 0.0) {
				ls += MS(p->noise_ms * noise1());
				rs += MS(p->noise_ms * noise1());
			}
			// Two lenses' own stamps are never bit-identical (a real gap of
			// 0 still differs in the nanoseconds), unless the pair declares
			// calibrated sync and the test asks for exactly that.
			if (ls == rs && !p->sync_calibrated) {
				rs++;
			}
		}
		const int before = l.shift;
		const uint32_t ev = leia_scam_follow_feed(&f, &l, true, L, ls, rs, period);
		if ((ev & LEIA_SCAM_FOLLOW_SHIFT_CHANGED) != 0) {
			CHECK(f.old_shift == before);
			CHECK(l.shift != before);
			r.shift_changes++;
		}
		if (l.state == LEIA_SCAM_PHASE_MEASURING) {
			continue;
		}
		const double res = g + (double)l.shift * (double)period / 1e6;
		if (fabs(res) > fabs(r.worst_residual_ms)) {
			r.worst_residual_ms = res;
		}
		if (fabs(res) > bound) {
			r.over++;
			run_s += (double)period / 1e9;
			if (run_s > r.worst_run_s) {
				r.worst_run_s = run_s;
			}
		} else {
			run_s = 0.0;
		}
		r.final_residual_ms = res;
	}
	r.final_shift = l.shift;
	r.final_kind = f.kind;
	r.to_copy = f.to_copy;
	r.to_real = f.to_real;
	return r;
}

static void
show(const struct profile *p, int64_t period, const struct result *r)
{
	printf("  %-44s P %6.3f ms: shift %+d (%u change(s)), final residual %8.3f ms, worst %8.3f ms, "
	       "over P/2+margin %5u req (longest %.2f s), stamps %s (%u->copy, %u->real)\n",
	       p->name, (double)period / 1e6, r->final_shift, r->shift_changes, r->final_residual_ms,
	       r->worst_residual_ms, r->over, r->worst_run_s, leia_scam_stamp_kind_str(r->final_kind), r->to_copy,
	       r->to_real);
}

//! Longest the residual may sit past P/2 + margin at one go: the re-lock's
//! window median (half a window to turn) + its dwell, plus a little.
static double
settle_s(int64_t period)
{
	return (double)LEIA_SCAM_RELOCK_DWELL_NS / 1e9 + (double)LEIA_SCAM_RELOCK_WINDOW * (double)period / 1e9 + 0.1;
}

/*
 * The measured start-up transient: 24 ms at the open, toward 0 at 0.4 ms/s,
 * then 0. The lock picks the nearest frame at the start (-1); the following
 * must give it back when the gap passes half a period, once, and end at 0.
 * Decide-once keeps -1: a whole frame wrong for the rest of the session.
 */
static void
test_ramp_to_zero(void)
{
	struct profile p = {"ramp 24 -> 0 ms at 0.4 ms/s, then flat", gap_ramp, 24.0, 0.0, 0.4, 0, 0, -1, 0, false,
	                    0.0, 150.0, false};
	for (size_t i = 0; i < N_PERIODS; i++) {
		const int64_t P = k_periods[i];
		const struct result r = run(&p, P);
		show(&p, P, &r);
		CHECK(r.final_shift == 0);
		CHECK(fabs(r.final_residual_ms) < 0.01);
		CHECK(r.final_kind == LEIA_SCAM_STAMPS_REAL);
		// At 30 fps the start is past half a period (shift -1, one release); at 60
		// and 90 fps the 24 ms start needs -1 and -2 / -1 then 0.
		CHECK(r.worst_run_s <= settle_s(P) + (P < MS(20) ? 20.0 : 0.0));
		if (P > MS(20)) {
			CHECK(r.shift_changes == 1);
		}
	}
}

/*
 * The other team's measurement and the coordinator's: the gap does not stop
 * at 0, it crosses it and keeps going. Down 24 -> -24 and up -24 -> +35, real
 * stamps throughout: the shift walks -1 -> 0 -> +1 (and back), each change
 * once, the residual never past P/2 + margin longer than one settle.
 */
static void
test_ramp_through_zero(void)
{
	struct profile down = {"ramp 24 -> -24 ms at 0.4 ms/s (real)", gap_ramp, 24.0, -24.0, 0.4, 0, 0, -1, 0, false,
	                       0.0, 150.0, false};
	struct profile up = {"ramp -24 -> +35 ms at 0.4 ms/s (real)", gap_ramp, -24.0, 35.0, 0.4, 0, 0, -1, 0, false,
	                     0.0, 180.0, false};
	const int64_t P = k_periods[0];
	struct result r = run(&down, P);
	show(&down, P, &r);
	CHECK(r.final_shift == 1);
	CHECK(fabs(r.final_residual_ms - (-24.0 + 33.333333)) < 0.01);
	CHECK(r.shift_changes == 2);
	CHECK(r.worst_run_s <= settle_s(P));
	r = run(&up, P);
	show(&up, P, &r);
	CHECK(r.final_shift == -1);
	CHECK(fabs(r.final_residual_ms - (35.0 - 33.333333)) < 0.01);
	CHECK(r.shift_changes == 2);
	CHECK(r.worst_run_s <= settle_s(P));
	// 60 fps: the same walk spans more than a period. The shift range (+-1)
	// covers |gap| up to 1.5 periods; past that the residual stays over P/2.
	r = run(&down, k_periods[1]);
	show(&down, k_periods[1], &r);
	CHECK(r.final_shift == 1);
	CHECK(fabs(r.final_residual_ms - (-24.0 + 16.666667)) < 0.01);
}

/*
 * A sawtooth: the gap slews down through -P/2, the stamps wrap (the HAL
 * re-associates the lenses' frames, the reported gap jumps by +P) and it goes
 * on down. The shift must keep taking the nearest frame across the jump, and
 * not flap.
 */
static double
gap_saw(double t, const struct profile *p)
{
	(void)p;
	const double P = 33.333333;
	double g = 10.0 - 0.4 * t; // down from 10 ms
	while (g < -P) {
		g += P; // the HAL wraps the request pairing by one frame
	}
	return g;
}

static void
test_sawtooth_wrap(void)
{
	struct profile p = {"sawtooth: -0.4 ms/s, wraps by +P at -P", gap_saw, 0, 0, 0, 0, 0, -1, 0, false, 0.0, 400.0,
	                    false};
	const int64_t P = k_periods[0];
	const struct result r = run(&p, P);
	show(&p, P, &r);
	CHECK(r.worst_run_s <= settle_s(P));
	// 400 s at 0.4 ms/s = 160 ms of slew = 4.8 periods: one change per half
	// period crossed (+1 at -P/2, back to 0 at the wrap... ), never flapping.
	CHECK(r.shift_changes >= 4 && r.shift_changes <= 12);
}

/*
 * The measured lens-L step: the left lens shifts its timing by up to 9 ms. At
 * a gap of -12 ms (shift 0, residual -12) a +9 ms step makes -21 ms: past
 * half a period plus the margin, the shift goes +1 once.
 */
static void
test_lens_step(void)
{
	struct profile p = {"gap -12 ms, lens L steps +9 ms at 20 s", gap_ramp, -12.0, -12.0, 0.0, 20.0, 9.0, -1, 0,
	                    false, 0.0, 60.0, false};
	const int64_t P = k_periods[0];
	struct result r = run(&p, P);
	show(&p, P, &r);
	CHECK(r.final_shift == 1);
	CHECK(r.shift_changes == 1);
	CHECK(r.worst_run_s <= settle_s(P));
	// A step that stays inside the dead band does nothing.
	p.name = "gap -2 ms, lens L steps +9 ms at 20 s";
	p.g0 = p.g1 = -2.0;
	r = run(&p, P);
	show(&p, P, &r);
	CHECK(r.final_shift == 0);
	CHECK(r.shift_changes == 0);
}

/*
 * Noisy stamps (each lens +-2 ms per request) sitting right at half a period:
 * the median, margin and dwell keep the shift from flapping; at a steady
 * 25 ms gap nothing moves at all.
 */
static void
test_noisy(void)
{
	for (size_t i = 0; i < N_PERIODS; i++) {
		const int64_t P = k_periods[i];
		const double half = (double)P / 2e6;
		struct profile p = {"noise +-2 ms/lens at half a period", gap_ramp, -half, -half, 0.0, 0, 0, -1, 0, false,
		                    2.0, 300.0, false};
		struct result r = run(&p, P);
		show(&p, P, &r);
		CHECK(r.shift_changes <= 1);
		p.name = "noise +-2 ms/lens at a steady 25 ms";
		p.g0 = p.g1 = 25.0;
		if (P < MS(20)) {
			p.g0 = p.g1 = half * 1.5; // within the +-1 range at 60 / 90 fps
		}
		r = run(&p, P);
		show(&p, P, &r);
		CHECK(r.shift_changes == 0);
		CHECK(r.final_shift == -1);
	}
}

/*
 * A COPY session (one stamp for both lenses from the first request) on the
 * measured transient: the gap is unknown, the shift is 0 from the start and
 * stays 0. The true residual is then whatever the lenses do: that is the
 * part only an image-based estimate can fix (not this test's business).
 * On a pair that declares CALIBRATED sync, identical stamps are a real 0.
 */
static void
test_copy_session(void)
{
	struct profile p = {"COPY session on the 24 -> 0 ramp", gap_ramp, 24.0, 0.0, 0.4, 0, 0, 0.0, 0.0, false, 0.0,
	                    120.0, false};
	const int64_t P = k_periods[0];
	struct result r = run(&p, P);
	show(&p, P, &r);
	CHECK(r.final_kind == LEIA_SCAM_STAMPS_COPY);
	CHECK(r.final_shift == 0);
	CHECK(r.shift_changes == 0);
	p.name = "identical stamps, CALIBRATED sync";
	p.g0 = p.g1 = 0.0;
	p.copy_from = -1.0; // real stamps whose gap is exactly 0: what a calibrated sync reports
	p.sync_calibrated = true;
	r = run(&p, P);
	show(&p, P, &r);
	CHECK(r.final_kind == LEIA_SCAM_STAMPS_SYNCED);
	CHECK(r.final_shift == 0);
}

/*
 * Real stamps that turn into copies mid-session. (a) At the zero crossing of
 * the 24 -> -24 ramp: the shift is 0 there already, it stays 0 (not
 * extrapolated to +1 as the gap keeps going). (b) While the shift is -1 (gap
 * 22 ms): the shift is RELEASED to 0, once, and the session reads COPY.
 * (c) The copies stop again: the stamps are followed again and the shift
 * re-taken from the measured gap.
 */
static void
test_real_to_copy(void)
{
	const int64_t P = k_periods[0];
	struct profile a = {"real 24 -> -24, copies from the 0 crossing", gap_ramp, 24.0, -24.0, 0.4, 0, 0, -1, 0, true,
	                    0.0, 150.0, false};
	struct result r = run(&a, P);
	show(&a, P, &r);
	CHECK(r.final_kind == LEIA_SCAM_STAMPS_COPY);
	CHECK(r.to_copy == 1);
	CHECK(r.final_shift == 0);
	struct profile b = {"real 24 -> 0 ramp, copies from 5 s", gap_ramp, 24.0, 0.0, 0.4, 0, 0, 5.0, 0, false, 0.0,
	                    60.0, false};
	r = run(&b, P);
	show(&b, P, &r);
	CHECK(r.final_kind == LEIA_SCAM_STAMPS_COPY);
	CHECK(r.to_copy == 1);
	CHECK(r.final_shift == 0);
	CHECK(r.shift_changes == 1); // the release
	struct profile c = {"steady 25 ms, copies 5..20 s, then real", gap_ramp, 25.0, 25.0, 0.0, 0, 0, 5.0, 20.0, false,
	                    0.0, 40.0, false};
	r = run(&c, P);
	show(&c, P, &r);
	CHECK(r.final_kind == LEIA_SCAM_STAMPS_REAL);
	CHECK(r.to_copy == 1 && r.to_real == 1);
	CHECK(r.final_shift == -1);
	CHECK(r.shift_changes == 2); // released, re-taken
	// A short run of copies (under LEIA_SCAM_FOLLOW_COPY_RUN) in a real session changes nothing.
	struct profile d = {"steady 25 ms, 0.2 s of copies at 10 s", gap_ramp, 25.0, 25.0, 0.0, 0, 0, 10.0, 10.2, false,
	                    0.0, 30.0, false};
	r = run(&d, P);
	show(&d, P, &r);
	CHECK(r.final_kind == LEIA_SCAM_STAMPS_REAL);
	CHECK(r.to_copy == 0);
	CHECK(r.shift_changes == 0);
	CHECK(r.final_shift == -1);
}

//! The image-stamp cadence check.
static void
test_cadence(void)
{
	const int64_t P = k_periods[0];
	struct leia_scam_cadence c;
	leia_scam_cadence_reset(&c);
	int64_t t = MS(1000);
	int64_t off = 0;
	uint32_t ev_count = 0;
	for (int k = 0; k < 100; k++, t += P) {
		ev_count += leia_scam_cadence_feed(&c, t, P, &off) != LEIA_SCAM_CADENCE_NONE;
	}
	CHECK(ev_count == 0);
	// Dropped frames (2 and 3 periods) are not a clock jump.
	t += P;
	CHECK(leia_scam_cadence_feed(&c, t, P, &off) == LEIA_SCAM_CADENCE_NONE);
	t += 2 * P;
	CHECK(leia_scam_cadence_feed(&c, t, P, &off) == LEIA_SCAM_CADENCE_NONE);
	t += P;
	CHECK(leia_scam_cadence_feed(&c, t, P, &off) == LEIA_SCAM_CADENCE_NONE);
	// 5 / 61 ms at a 33 ms period: one stamp from the other clock.
	const int64_t base = t;
	t = base + MS(5);
	CHECK(leia_scam_cadence_feed(&c, t, P, &off) == LEIA_SCAM_CADENCE_NONE);
	t = base + 2 * P;
	CHECK(leia_scam_cadence_feed(&c, t, P, &off) == LEIA_SCAM_CADENCE_PAIRED);
	CHECK(llabs(off - (MS(5) - P)) < 10);
	CHECK(c.paired == 1 && c.steps == 0);
	// A step of +20 ms that stays.
	t += P + MS(20);
	CHECK(leia_scam_cadence_feed(&c, t, P, &off) == LEIA_SCAM_CADENCE_NONE);
	t += P;
	CHECK(leia_scam_cadence_feed(&c, t, P, &off) == LEIA_SCAM_CADENCE_STEP);
	CHECK(off == MS(20));
	CHECK(c.steps == 1);
	// Jitter within the tolerance is regular; an unknown period is only remembered; a repeat is ignored.
	t += P + MS(2);
	CHECK(leia_scam_cadence_feed(&c, t, P, &off) == LEIA_SCAM_CADENCE_NONE);
	CHECK(leia_scam_cadence_feed(&c, t, P, &off) == LEIA_SCAM_CADENCE_NONE);
	t += P;
	CHECK(leia_scam_cadence_feed(&c, t, 0, &off) == LEIA_SCAM_CADENCE_NONE);
	CHECK(leia_scam_cadence_tolerance_ns(MS(4)) == MS(1));
}

int
main(void)
{
#ifdef TEST_DECIDE_ONCE
	printf("test_stereo_camera_android_follow: DECIDE-ONCE build (cfg.follow = false): failures expected\n");
#endif
	test_ramp_to_zero();
	test_ramp_through_zero();
	test_sawtooth_wrap();
	test_lens_step();
	test_noisy();
	test_copy_session();
	test_real_to_copy();
	test_cadence();
	if (g_fail != 0) {
		fprintf(stderr, "%d check(s) failed\n", g_fail);
		return 1;
	}
	printf("test_stereo_camera_android_follow: all passed\n");
	return 0;
}
