// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Host unit test: the capture-gap estimator (leia_scam_gap_est.h).
 *
 * Synthetic sessions (a device rotated by hand, simulated in the DEVICE
 * frame and mapped through the real axis functions): a ramp through 0, a
 * drift that reverses, still periods (HELD, then UNKNOWN), gaps beyond one
 * frame period with and without a pairing of k frames (never folded),
 * motion on the other axis correlated with the estimator's. Then the
 * recorded fixtures (tests/fixtures/scam_gap_*.csv), against the offline
 * windowed fit. Each group carries a mutation that must make its check fail
 * (a flipped gyroscope with a given gain, a gyroscope read at the wrong
 * instant, the wrong axis, the pair distance ignored).
 */

#include "leia_gyro_ring.h"
#include "leia_scam_gap_est.h"
#include "scam_gap_fixture.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int g_fail = 0;

#define CHECK(cond)                                                                                                    \
	do {                                                                                                           \
		if (!(cond)) {                                                                                         \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                 \
			g_fail++;                                                                                      \
		}                                                                                                      \
	} while (0)

#define MS(x) ((int64_t)llround((x)*1e6))
#define PERIOD MS(33.977)

static uint32_t g_rng = 7u;
static double
gauss(void)
{
	double s = 0;
	for (int i = 0; i < 6; i++) {
		g_rng = g_rng * 1664525u + 1013904223u;
		s += (double)(g_rng >> 8) / (double)(1u << 24);
	}
	return (s - 3.0) * 1.41421356; // sigma 1
}

/*
 *
 * The simulated session.
 *
 */

struct sim
{
	const char *name;
	double dur_s;
	double (*gap_ms)(double t);
	//! Rest between these times (s): the device is still.
	double still_from, still_to;
	int shift;            //!< the pairing's k (right = left's request + k)
	double cross;         //!< rate on the device axis that is NOT the estimator's, as a fraction of its own
	double kappa;         //!< true gain (band px / rad)
	double disparity_px;  //!< scene disparity along the axis (constant)
	double noise_px;
	// Mutations.
	double gyro_sign;     //!< as the estimator sees it
	double gyro_lag_ms;   //!< the estimator reads the gyroscope this late
	bool wrong_axis;      //!< the estimator uses the other axis
	bool ignore_dt;       //!< the estimator is told dt = 0
	double kappa_given;   //!< 0 = self-calibrate
	bool no_self;
};

//! Device-frame rate (rad/s) at t: hand motion on device x (the estimator's axis, see below) unless still.
static void
rate_at(const struct sim *s, double t, double w[3])
{
	double a = 0.35 * sin(2 * M_PI * 0.45 * t) + 0.22 * sin(2 * M_PI * 1.1 * t + 1.0) + 0.1 * sin(2 * M_PI * 2.3 * t + 2.0);
	if (t >= s->still_from && t < s->still_to) {
		a = 0.0;
	}
	w[0] = a;
	w[1] = s->cross * a + 0.05 * sin(2 * M_PI * 0.7 * t);
	w[2] = 0.2 * a;
}

//! Integral of the device rate over [t0, t1] (fine steps).
static void
integral(const struct sim *s, double t0, double t1, double v[3])
{
	v[0] = v[1] = v[2] = 0;
	const int n = 64;
	const double h = (t1 - t0) / n;
	for (int i = 0; i < n; i++) {
		double w[3];
		rate_at(s, t0 + (i + 0.5) * h, w);
		v[0] += w[0] * h;
		v[1] += w[1] * h;
		v[2] += w[2] * h;
	}
}

struct sim_out
{
	uint32_t n, within;      //!< samples after convergence, and within the tolerance
	double worst_ms, last_err_ms, last_est_ms;
	uint32_t valid, held, unknown;
	enum leia_scam_gap_state state_end_still; //!< the state at the end of the still period
	double resume_s;         //!< first VALID after the still period ends (s after it), -1 never
};

static struct leia_gyro_ring g_ring;
static struct leia_scam_gap_est g_e;

/*!
 * Run @p s: a front lens with SENSOR_ORIENTATION 270, eye turn 90 (the
 * recorded pair's): the estimator's axis is capture x, which device x drives.
 */
static struct sim_out
run(const struct sim *s, double tol_ms, double after_s)
{
	struct sim_out o;
	memset(&o, 0, sizeof(o));
	o.resume_s = -1;
	double cfd[3][3];
	leia_scam_axes_camera_from_device(true, 270, cfd);
	int axis = leia_scam_axes_estimator_axis(90);
	const int true_axis = axis;
	if (s->wrong_axis) {
		axis = 1 - axis;
	}
	struct leia_scam_gap_cfg gc;
	leia_scam_gap_cfg_default(&gc);
	if (s->no_self) {
		gc.self_min_obs = UINT32_MAX;
	}
	leia_scam_gap_est_init(&g_e, &gc);
	leia_scam_gap_est_set_kappa(&g_e, s->kappa_given);
	leia_gyro_ring_reset(&g_ring);
	const int64_t t0 = 1000LL * 1000 * 1000 * 1000;
	const double gyro_hz = 200.0, obs_hz = 15.0;
	double next_gyro = 0.0, next_obs = 0.0, prev_obs = -1.0;
	const double P = (double)PERIOD / 1e9;
	for (double t = 0.0; t < s->dur_s; t += 0.001) {
		// The gyroscope as the estimator sees it (sign, lag), 200 Hz.
		while (next_gyro <= t + 0.12) {
			double w[3];
			rate_at(s, next_gyro - s->gyro_lag_ms * 1e-3, w);
			const double gs = s->gyro_sign;
			leia_gyro_ring_push(&g_ring, t0 + MS(next_gyro * 1e3), (float)(gs * w[0] + 0.003 * gauss()),
			                    (float)(gs * w[1] + 0.003 * gauss()), (float)(gs * w[2]));
			next_gyro += 1.0 / gyro_hz;
		}
		if (t < next_obs) {
			continue;
		}
		next_obs += 1.0 / obs_hz;
		// A pair: left = request m (captured at t), right = request m + k,
		// captured gap(t) + k P after it. Its band shift along the true axis.
		const double G = s->gap_ms(t) * 1e-3;
		const double span = G + s->shift * P;
		double v[3], vc[3];
		integral(s, t, t + span, v);
		leia_scam_axes_apply(cfd, v, vc);
		const double theta = leia_scam_axes_image_rate(cfd, true_axis, v);
		(void)vc;
		const double shift_px = s->disparity_px + s->kappa * theta + s->noise_px * gauss();
		const int64_t tc = t0 + MS(t * 1e3);
		const int64_t dt = s->ignore_dt ? 0 : (int64_t)s->shift * PERIOD;
		// The motion observation (the left lens against its previous pair): the gain.
		if (prev_obs >= 0.0) {
			double vm[3], gm[3];
			integral(s, prev_obs, t, vm);
			const double th = leia_scam_axes_image_rate(cfd, true_axis, vm);
			if (leia_gyro_ring_integrate(&g_ring, t0 + MS(prev_obs * 1e3), tc, 0, gm)) {
				leia_scam_gap_est_add_motion(&g_e, leia_scam_axes_image_rate(cfd, axis, gm),
				                             s->kappa * th + s->noise_px * gauss(), 1.0);
			}
		}
		prev_obs = t;
		const int64_t g = leia_scam_gap_est_guess(&g_e);
		double w[3];
		if (leia_gyro_ring_mean_rate(&g_ring, tc, tc + g + dt, 0, w)) {
			struct leia_scam_gap_obs ob = {tc, shift_px, leia_scam_axes_image_rate(cfd, axis, w), dt, 1.0};
			leia_scam_gap_est_add(&g_e, &ob);
		}
		struct leia_scam_gap_report r;
		leia_scam_gap_est_update(&g_e, tc, PERIOD / 8, &r);
		o.valid += r.state == LEIA_SCAM_GAP_VALID;
		o.held += r.state == LEIA_SCAM_GAP_HELD;
		o.unknown += r.state == LEIA_SCAM_GAP_UNKNOWN;
		if (s->still_to > s->still_from && t < s->still_to && t + 1.0 / obs_hz >= s->still_to) {
			o.state_end_still = r.state;
		}
		if (s->still_to > s->still_from && t >= s->still_to && o.resume_s < 0 && r.state == LEIA_SCAM_GAP_VALID) {
			o.resume_s = t - s->still_to;
		}
		const bool moving = !(t >= s->still_from && t < s->still_to + 3.0);
		if (t >= after_s && moving) {
			o.n++;
			const double est = r.state == LEIA_SCAM_GAP_UNKNOWN ? 1e9 : (double)r.gap_ns / 1e6;
			const double err = fabs(est - s->gap_ms(t));
			o.within += err <= tol_ms;
			o.worst_ms = err > o.worst_ms ? err : o.worst_ms;
			o.last_err_ms = err;
			o.last_est_ms = est;
		}
	}
	printf("  %-44s within %.1f ms: %u/%u, worst %.2f ms, last est %.2f ms (valid %u held %u unknown %u)\n", s->name,
	       tol_ms, o.within, o.n, o.worst_ms > 1e8 ? -1.0 : o.worst_ms, o.last_est_ms, o.valid, o.held, o.unknown);
	return o;
}

static double
g_ramp(double t)
{
	return 20.0 - 0.3 * t; // through 0 at 67 s, -10 at 100 s
}

static double
g_reverse(double t)
{
	return t < 30.0 ? 15.0 - 1.0 * t : (t < 70.0 ? -15.0 + 0.5 * (t - 30.0) : 5.0 - 0.25 * (t - 70.0));
}

static double
g_far(double t)
{
	return -45.0 - 0.3 * t; // past -1 period from the start, -63 at 60 s
}

static double
g_flat(double t)
{
	(void)t;
	return 18.0;
}

static struct sim
base(const char *name, double dur, double (*g)(double))
{
	struct sim s;
	memset(&s, 0, sizeof(s));
	s.name = name;
	s.dur_s = dur;
	s.gap_ms = g;
	s.kappa = 360.0;
	s.disparity_px = 11.0;
	s.noise_px = 0.3;
	s.gyro_sign = 1.0;
	return s;
}

static bool
good(const struct sim_out *o, double frac)
{
	return o->n > 0 && (double)o->within >= frac * (double)o->n;
}

static void
test_ramp_and_mutations(void)
{
	struct sim s = base("ramp 20 -> -10 ms at 0.3 ms/s (self kappa)", 100.0, g_ramp);
	struct sim_out o = run(&s, 1.5, 8.0);
	CHECK(good(&o, 0.95));
	CHECK(o.last_err_ms < 1.5);
	// With the intrinsics' gain and no self-calibration: the same.
	s.name = "ramp, given kappa, no self-calibration";
	s.kappa_given = 360.0;
	s.no_self = true;
	o = run(&s, 1.5, 8.0);
	CHECK(good(&o, 0.95));
	// Mutation: the gyroscope flipped with a given gain must fail.
	s.name = "MUTATION gyro sign flipped (must miss)";
	s.gyro_sign = -1.0;
	o = run(&s, 1.5, 8.0);
	CHECK(!good(&o, 0.95));
	// ... but self-calibration absorbs a flipped gyroscope (reported).
	s.name = "gyro sign flipped, self-calibrated";
	s.no_self = false;
	o = run(&s, 1.5, 8.0);
	CHECK(good(&o, 0.95));
	bool self = false, flipped = false;
	leia_scam_gap_est_kappa(&g_e, &self, &flipped);
	CHECK(self && flipped);
	// Mutation: a gain 25 % off (given, no self-calibration) scales the gap: must miss.
	s = base("MUTATION given kappa 25 % low (must miss)", 100.0, g_ramp);
	s.kappa_given = 0.75 * 360.0;
	s.no_self = true;
	o = run(&s, 1.5, 8.0);
	CHECK(!good(&o, 0.95));
	// (A gyroscope read a few ms late is NOT such a check: the gap is a
	// difference of two instants and hand motion is slow; 15 ms costs little.)
	s = base("gyro read 15 ms late (tolerated)", 100.0, g_ramp);
	s.gyro_lag_ms = 15.0;
	o = run(&s, 2.0, 8.0);
	CHECK(good(&o, 0.95));
}

static void
test_reverse(void)
{
	struct sim s = base("drift -1, then +0.5, then -0.25 ms/s", 110.0, g_reverse);
	struct sim_out o = run(&s, 2.0, 8.0);
	CHECK(good(&o, 0.93));
	CHECK(o.last_err_ms < 1.5);
}

static void
test_still(void)
{
	// 25 s still: HELD while sigma grows at the drift bound, then UNKNOWN
	// (sigma > P / 8); VALID again within a few seconds of motion.
	struct sim s = base("flat 18 ms, still 30..55 s", 80.0, g_flat);
	s.still_from = 30.0;
	s.still_to = 55.0;
	struct sim_out o = run(&s, 1.5, 8.0);
	CHECK(o.held > 0);
	CHECK(o.state_end_still == LEIA_SCAM_GAP_UNKNOWN);
	CHECK(o.resume_s >= 0.0 && o.resume_s < 5.0);
	CHECK(good(&o, 0.95));
}

static void
test_beyond_period(void)
{
	// -45 .. -63 ms, the same request in both eyes (k = 0): the estimate is
	// the gap itself, never folded into one period.
	struct sim s = base("gap -45 -> -63 ms, k = 0 (unfolded)", 60.0, g_far);
	struct sim_out o = run(&s, 2.0, 8.0);
	CHECK(good(&o, 0.95));
	CHECK(o.last_est_ms < -55.0);
	// The same gap with a pairing of k = +2 (right two requests later): the
	// pair's residual is gap + 2 P; the estimate is still one request's gap.
	s.name = "gap -45 -> -63 ms, paired k = +2";
	s.shift = 2;
	o = run(&s, 2.0, 8.0);
	CHECK(good(&o, 0.95));
	CHECK(o.last_est_ms < -55.0);
	// Mutation: the pair distance ignored (dt = 0) reads the residual, not the gap.
	s.name = "MUTATION k = +2 but dt ignored (must miss)";
	s.ignore_dt = true;
	o = run(&s, 2.0, 8.0);
	CHECK(!good(&o, 0.95));
}

static void
test_cross_axis(void)
{
	// The other device axis moves with the estimator's (a wrist turning both
	// ways): only the estimator's axis drives the band's shift.
	struct sim s = base("ramp with correlated pitch (0.8)", 100.0, g_ramp);
	s.cross = 0.8;
	struct sim_out o = run(&s, 1.5, 8.0);
	CHECK(good(&o, 0.95));
	// Mutation: the other axis must miss.
	s.name = "MUTATION wrong axis (must miss)";
	s.wrong_axis = true;
	s.kappa_given = 360.0;
	s.no_self = true;
	o = run(&s, 1.5, 8.0);
	CHECK(!good(&o, 0.95));
}

/*
 *
 * The recorded fixtures.
 *
 */

static struct fx_take g_take;

static struct fx_replay_out
replay(const char *file, const struct fx_replay_cfg *rc, double tol_ms)
{
	struct fx_replay_out o;
	memset(&o, 0, sizeof(o));
	if (!fx_load(file, &g_take)) {
		CHECK(!"fixture missing");
		return o;
	}
	fx_replay(&g_take, rc, tol_ms, &o, false);
	printf("  %-22s within %.1f ms: %u/%u, max %.2f ms, last %.2f ms, kappa %.1f%s\n", file, tol_ms, o.within,
	       o.checked, o.max_err_ms, o.last_ms, o.kappa, o.kappa_self ? " (self)" : "");
	return o;
}

static const struct fx_replay_cfg k_rc = {true, 270, 90, 0.0, 1.0, 0.0, false, 10.0};

static void
test_fixtures(void)
{
	// Real stamps (takes 1, 2): every ref point from 10 s within 2 ms.
	for (int i = 1; i <= 2; i++) {
		char f[64];
		snprintf(f, sizeof(f), "scam_gap_take%d.csv", i);
		const struct fx_replay_out o = replay(f, &k_rc, 2.0);
		CHECK(o.checked >= 10);
		CHECK(o.within == o.checked);
	}
	// The copy session (take 3; the stamps say nothing): 80 % within 2.5 ms, the end within 2 ms.
	{
		const struct fx_replay_out o = replay("scam_gap_take3.csv", &k_rc, 2.5);
		CHECK(o.checked >= 10);
		CHECK((double)o.within >= 0.8 * o.checked);
		CHECK(fabs(o.last_ms - g_take.ref_gap[g_take.nref - 1]) < 2.0);
	}
	// The long take: the gap falls through 0 to past -1 period; real stamps
	// to 77 s, copies after. 90 % within 2 ms, never folded, and the drift
	// rate (80 .. 230 s) as the offline fit's.
	{
		const struct fx_replay_out o = replay("scam_gap_long.csv", &k_rc, 2.0);
		CHECK(o.checked >= 40);
		CHECK((double)o.within >= 0.9 * o.checked);
		CHECK(o.last_ms < -(double)PERIOD / 1e6); // past one period: not folded
		double sx = 0, sy = 0, sxx = 0, sxy = 0, rx = 0, ry = 0, rxx = 0, rxy = 0;
		int n = 0;
		for (uint32_t i = 0; i < g_take.nref; i++) {
			if (g_take.ref_t[i] < 80.0 || isnan(o.est_ms[i])) {
				continue;
			}
			const double t = g_take.ref_t[i];
			sx += t;
			sy += o.est_ms[i];
			sxx += t * t;
			sxy += t * o.est_ms[i];
			rx += t;
			ry += g_take.ref_gap[i];
			rxx += t * t;
			rxy += t * g_take.ref_gap[i];
			n++;
		}
		const double se = (n * sxy - sx * sy) / (n * sxx - sx * sx);
		const double sr = (n * rxy - rx * ry) / (n * rxx - rx * rx);
		printf("    drift 80..230 s: estimate %.3f ms/s, offline %.3f ms/s (%d points)\n", se, sr, n);
		CHECK(n >= 20);
		CHECK(fabs(se - sr) < 0.1 * fabs(sr));
	}
	// Mutations on a real take: a flipped gyroscope with a given gain (no
	// self-calibration), and the gyroscope read 20 ms off, must miss.
	{
		struct fx_replay_cfg m = k_rc;
		m.kappa_given = 362.0;
		m.no_self = true;
		// The gain from the offline focal length reads ~8 % low against this
		// shift measure (the reason the self-calibrated gain wins once it counts).
		struct fx_replay_out o = replay("scam_gap_take2.csv", &m, 3.5);
		CHECK(o.within == o.checked);
		m.gyro_sign = -1.0;
		printf("  MUTATION (must miss):\n");
		o = replay("scam_gap_take2.csv", &m, 3.5);
		CHECK(o.within < o.checked / 2);
		m.gyro_sign = 1.0;
		m.kappa_given = 0.6 * 362.0;
		o = replay("scam_gap_take2.csv", &m, 3.5);
		CHECK(o.within < o.checked / 2);
	}
}

int
main(void)
{
	printf("synthetic sessions (front lens, orientation 270, turn 90):\n");
	test_ramp_and_mutations();
	test_reverse();
	test_still();
	test_beyond_period();
	test_cross_axis();
	printf("recorded fixtures:\n");
	test_fixtures();
	if (g_fail != 0) {
		fprintf(stderr, "%d check(s) failed\n", g_fail);
		return 1;
	}
	printf("test_scam_gap_est: all passed\n");
	return 0;
}
