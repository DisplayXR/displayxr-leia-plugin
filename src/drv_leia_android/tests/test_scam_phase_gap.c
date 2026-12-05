// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Host unit test: phase 2 of the lens pairing, the parts around the
 *         gap estimator.
 *
 *  - axes: the camera / eye frames against hand-derived tables for every
 *    SENSOR_ORIENTATION, back and front, and the eye turn against the
 *    driver's own pixel mapping (leia_scam_turned_src);
 *  - frame motion: measured / estimated gaps, the pairing's k, the owner,
 *    saturation, the rotation re-expressed in the late eye's frame (its
 *    meaning checked on a known rotation), never extrapolated;
 *  - the stamp clock owner (observed, assumed, lost on a clock event);
 *  - the tracker-stamp correction's sign (leia_tsp_gap_offset);
 *  - ordinal pairing on shared stamps (regular, irregular, a lost request);
 *  - the shift bound and its saturation (leia_scam_relock);
 *  - following the estimate in copy sessions: a ramp through 0 to past
 *    -2 periods keeps the true residual under half a period; the phase-1
 *    range (+-1) and the estimate switched off are shown to fail it; a
 *    calibrated-sync pair and a real-stamp session ignore the estimate.
 *
 * Each group carries a mutation that its check must catch.
 */

#include "leia_gyro_ring.h"
#include "leia_scam_frame_motion.h"
#include "leia_scam_gap_est.h"
#include "leia_stereo_camera_android_modes.h"
#include "leia_stereo_camera_android_pack.h"
#include "leia_stereo_camera_android_relock.h"
#include "leia_track_stamp_policy.h"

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

static bool
row_is(const double m[3][3], int r, double a, double b, double c)
{
	return fabs(m[r][0] - a) < 1e-12 && fabs(m[r][1] - b) < 1e-12 && fabs(m[r][2] - c) < 1e-12;
}

/*
 * Device frame D: x right, y up, z out of the screen (Android sensor axes).
 * Camera frame C: OpenCV (x along columns, y along rows downwards, z forward).
 * Hand-derived from SENSOR_ORIENTATION's definition (the clockwise turn that
 * makes the image upright in the device's natural orientation):
 *
 *  back,  0: x_C = +x_D, y_C = -y_D, z_C = -z_D
 *  back, 90: the image's top edge is the device's right: -y_C = +x_D, and
 *            its left edge the device's top: -x_C = +y_D
 *  front, 0: mirrored: x_C = -x_D, y_C = -y_D, z_C = +z_D
 *  front, 270: x_C = +y_D, y_C = -x_D (the recorded pair: a turn about
 *            device x moves its image along capture x, positively)
 */
static void
test_axes(void)
{
	double m[3][3];
	leia_scam_axes_camera_from_device(false, 0, m);
	CHECK(row_is(m, 0, 1, 0, 0) && row_is(m, 1, 0, -1, 0) && row_is(m, 2, 0, 0, -1));
	leia_scam_axes_camera_from_device(false, 90, m);
	CHECK(row_is(m, 0, 0, -1, 0) && row_is(m, 1, -1, 0, 0) && row_is(m, 2, 0, 0, -1));
	leia_scam_axes_camera_from_device(true, 0, m);
	CHECK(row_is(m, 0, -1, 0, 0) && row_is(m, 1, 0, -1, 0) && row_is(m, 2, 0, 0, 1));
	leia_scam_axes_camera_from_device(true, 270, m);
	CHECK(row_is(m, 0, 0, 1, 0) && row_is(m, 1, -1, 0, 0) && row_is(m, 2, 0, 0, 1));
	// Every orientation: a proper rotation (det +1), so no mirror sneaks in.
	for (int f = 0; f < 2; f++) {
		for (int th = 0; th < 360; th += 90) {
			leia_scam_axes_camera_from_device(f == 1, th, m);
			const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) -
			                   m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
			                   m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
			CHECK(fabs(det - 1.0) < 1e-12);
		}
	}
	// The recorded sign: front 270, eye turn 90, device x rate -> a positive
	// rate on the estimator's axis (capture x).
	leia_scam_axes_camera_from_device(true, 270, m);
	const double wx[3] = {1, 0, 0};
	const int axis = leia_scam_axes_estimator_axis(90);
	CHECK(axis == 0);
	CHECK(leia_scam_axes_image_rate(m, axis, wx) > 0.5);
	CHECK(leia_scam_axes_estimator_axis(0) == 1 && leia_scam_axes_estimator_axis(270) == 0);
	// Mutation: the back lens at the same orientation moves the other way.
	double mb[3][3];
	leia_scam_axes_camera_from_device(false, 270, mb);
	CHECK(leia_scam_axes_image_rate(mb, axis, wx) < -0.5);

	// The eye turn against the driver's pixel mapping: published pixel (X, Y)
	// of a crop turned by rot comes from capture (x, y) = turned_src(X, Y);
	// a step +1 along published X / Y is a step along capture e_X / e_Y, and
	// the eye frame's rows must be exactly those directions.
	const uint32_t rots[3] = {90, 180, 270};
	for (int i = 0; i < 3; i++) {
		const uint32_t W = 40, H = 30;
		uint32_t x0, y0, x1, y1, x2, y2;
		leia_scam_turned_src(rots[i], 5, 7, W, H, &x0, &y0);
		leia_scam_turned_src(rots[i], 6, 7, W, H, &x1, &y1);
		leia_scam_turned_src(rots[i], 5, 8, W, H, &x2, &y2);
		const double eX[2] = {(double)x1 - x0, (double)y1 - y0};
		const double eY[2] = {(double)x2 - x0, (double)y2 - y0};
		leia_scam_axes_eye_from_camera(rots[i], m);
		CHECK(row_is(m, 0, eX[0], eX[1], 0) && row_is(m, 1, eY[0], eY[1], 0) && row_is(m, 2, 0, 0, 1));
	}
	leia_scam_axes_eye_from_camera(0, m);
	CHECK(row_is(m, 0, 1, 0, 0) && row_is(m, 1, 0, 1, 0));
}

static struct leia_gyro_ring g_ring;

//! The ring with a constant rate @p w (device frame) from 1000 s for 2 s at 200 Hz.
static void
ring_const(const double w[3])
{
	leia_gyro_ring_reset(&g_ring);
	for (int k = 0; k <= 400; k++) {
		leia_gyro_ring_push(&g_ring, MS(1e6) + MS(5.0 * k), (float)w[0], (float)w[1], (float)w[2]);
	}
}

static void
eye_from_dev(bool front, int theta, uint32_t rot, double out[3][3])
{
	double cfd[3][3], efc[3][3];
	leia_scam_axes_camera_from_device(front, theta, cfd);
	leia_scam_axes_eye_from_camera(rot, efc);
	leia_scam_axes_mul(efc, cfd, out);
}

static void
test_frame_motion(void)
{
	double efd[3][3];
	eye_from_dev(true, 270, 90, efd);
	const int64_t T = MS(1e6) + MS(500.0);
	struct leia_scam_fm_in in;
	struct leia_scam_fm_out o;

	// Measured: the eyes' own stamps; the right 12 ms late.
	const double w[3] = {0.5, 0.0, 0.0}; // device x
	ring_const(w);
	memset(&in, 0, sizeof(in));
	in.source = LEIA_SCAM_FM_MEASURED;
	in.eye_ns[0] = T;
	in.eye_ns[1] = T + MS(12.0);
	in.mid_ns = MS(10.0);
	leia_scam_fm_compute(&in, &g_ring, efd, &o);
	CHECK(o.flags == (LEIA_SCAM_FM_GAP_MEASURED | LEIA_SCAM_FM_ROTATION_VALID));
	CHECK(o.gap_ns == MS(12.0) && o.late_eye == 1);
	CHECK(o.t_early_ns == T + MS(10.0) && o.t_late_ns == T + MS(22.0));
	// The rotation: 0.5 rad/s x 12 ms about device x. Device x is, in the eye
	// frame of front 270 + turn 90: x_C = +y_D, y_C = -x_D; x_E = -y_C = +x_D.
	// So the angle sits on eye +x, 6 mrad.
	const double ang = 2.0 * atan2(sqrt(o.q[0] * o.q[0] + o.q[1] * o.q[1] + o.q[2] * o.q[2]), o.q[3]);
	CHECK(fabs(ang - 0.006) < 1e-6);
	CHECK(o.q[0] > 0 && fabs(o.q[1]) < 1e-9 && fabs(o.q[2]) < 1e-9);
	// Its meaning in the late eye's frame: d_early = R d_late. A static point
	// straight ahead at t_late was, at t_early, where the body had not yet
	// turned: rotate (0, 0, 1) by q and compare with the body rotation applied
	// by hand (about eye x by +6 mrad: (0, -sin, cos)).
	const double ahead[3] = {0, 0, 1};
	double de[3];
	leia_quat_rotate(o.q, ahead, de);
	CHECK(fabs(de[1] + sin(0.006)) < 1e-9 && fabs(de[2] - cos(0.006)) < 1e-9);
	// Mutation: the right eye early instead (gap -12 ms): the late eye and the
	// direction of the rotation both flip.
	in.eye_ns[1] = T - MS(12.0);
	leia_scam_fm_compute(&in, &g_ring, efd, &o);
	CHECK(o.late_eye == 0 && o.gap_ns == -MS(12.0) && o.q[0] > 0); // still early -> late, now L after R
	CHECK(o.t_early_ns == T - MS(12.0) + MS(10.0));

	// Estimated: shared stamps, one request's gap -45 ms, paired k = +1 (the
	// right eye one request later): the pair's gap is the residual -45 + P.
	memset(&in, 0, sizeof(in));
	in.source = LEIA_SCAM_FM_ESTIMATED;
	in.shared_ns = T;
	in.shift = 1;
	in.period_ns = MS(33.977);
	in.est_gap_ns = -MS(45.0);
	in.est_sigma_ns = MS(0.6);
	in.owner = 0;
	in.mid_ns = MS(10.0);
	leia_scam_fm_compute(&in, &g_ring, efd, &o);
	CHECK(o.flags == (LEIA_SCAM_FM_GAP_ESTIMATED | LEIA_SCAM_FM_ROTATION_VALID));
	CHECK(o.gap_ns == -MS(45.0) + MS(33.977));
	CHECK(o.sigma_ns == MS(0.6));
	CHECK(o.late_eye == 0); // -11 ms: the left eye is the later one
	// Owner left: the left starts at the shared stamp; the right 11.023 ms before it.
	CHECK(o.t_late_ns == T + MS(10.0) && o.t_early_ns == T + o.gap_ns + MS(10.0));
	// Owner right: the shared stamp is the RIGHT lens's start of request m,
	// so the left started 45 ms after it.
	in.owner = 1;
	leia_scam_fm_compute(&in, &g_ring, efd, &o);
	CHECK(o.gap_ns == -MS(45.0) + MS(33.977));
	CHECK(o.t_late_ns == T + MS(45.0) + MS(10.0));
	// Owner unknown: the gap only, no rotation (where it sits is not known).
	in.owner = -1;
	leia_scam_fm_compute(&in, &g_ring, efd, &o);
	CHECK(o.flags == LEIA_SCAM_FM_GAP_ESTIMATED);
	// Saturated: nothing.
	in.owner = 0;
	in.saturated = true;
	leia_scam_fm_compute(&in, &g_ring, efd, &o);
	CHECK(o.flags == 0 && o.gap_ns == 0);
	// Gyro samples that do not span the gap: no rotation, never extrapolated.
	in.saturated = false;
	in.shared_ns = MS(1e6) + MS(1995.0);
	in.shift = 0;
	in.est_gap_ns = MS(12.0);
	leia_scam_fm_compute(&in, &g_ring, efd, &o);
	CHECK(o.flags == LEIA_SCAM_FM_GAP_ESTIMATED);
	// No source: nothing.
	in.source = LEIA_SCAM_FM_NONE;
	leia_scam_fm_compute(&in, &g_ring, efd, &o);
	CHECK(o.flags == 0);
}

static void
test_owner(void)
{
	struct leia_scam_owner o;
	leia_scam_owner_init(&o, 0);
	CHECK(leia_scam_owner_get(&o) == 0 && o.basis == LEIA_SCAM_OWNER_ASSUMED);
	leia_scam_owner_feed(&o, 100, 100, 100); // copies: nothing learnt
	CHECK(o.basis == LEIA_SCAM_OWNER_ASSUMED);
	leia_scam_owner_feed(&o, 200, 190, 200); // the image stamp is the right lens's
	CHECK(leia_scam_owner_get(&o) == 1 && o.basis == LEIA_SCAM_OWNER_OBSERVED);
	leia_scam_owner_feed(&o, 300, 300, 310);
	CHECK(leia_scam_owner_get(&o) == 0);
	leia_scam_owner_feed(&o, 400, 390, 410); // neither: nothing changes
	CHECK(leia_scam_owner_get(&o) == 0);
	// A clock event: unknown, and no assumption comes back.
	leia_scam_owner_clock_event(&o);
	CHECK(leia_scam_owner_get(&o) == -1 && o.basis == LEIA_SCAM_OWNER_UNKNOWN);
	leia_scam_owner_feed(&o, 500, 500, 500);
	CHECK(leia_scam_owner_get(&o) == -1);
	leia_scam_owner_feed(&o, 600, 600, 590); // seen again
	CHECK(leia_scam_owner_get(&o) == 0);
	leia_scam_owner_init(&o, -1);
	CHECK(leia_scam_owner_get(&o) == -1);
}

static void
test_track_stamp(void)
{
	int64_t off = 0;
	// Not copies: nothing to do.
	CHECK(leia_tsp_gap_offset(false, 1, 0, true, MS(20.0), &off) == LEIA_TSP_GAP_REAL && off == 0);
	// Tracking the right lens, the shared stamp the left's, the right 20 ms
	// later: the right lens's start is the stamp + 20 ms.
	CHECK(leia_tsp_gap_offset(true, 1, 0, true, MS(20.0), &off) == LEIA_TSP_GAP_CORRECT && off == MS(20.0));
	// A gap past one period is NOT capped (the long take reached -45 ms).
	CHECK(leia_tsp_gap_offset(true, 1, 0, true, -MS(45.0), &off) == LEIA_TSP_GAP_CORRECT && off == -MS(45.0));
	// Tracking the left lens, the stamp the right's: the left started gap earlier... no:
	// R - L = gap, the stamp is R, so L = stamp - gap.
	CHECK(leia_tsp_gap_offset(true, 0, 1, true, MS(20.0), &off) == LEIA_TSP_GAP_CORRECT && off == -MS(20.0));
	// The tracking lens owns the stamp: right as it is.
	CHECK(leia_tsp_gap_offset(true, 0, 0, true, MS(20.0), &off) == LEIA_TSP_GAP_OWN && off == 0);
	// Owner unknown, or no estimate: not corrected.
	CHECK(leia_tsp_gap_offset(true, 1, -1, true, MS(20.0), &off) == LEIA_TSP_GAP_UNKNOWN && off == 0);
	CHECK(leia_tsp_gap_offset(true, 1, 0, false, MS(20.0), &off) == LEIA_TSP_GAP_UNKNOWN && off == 0);
	// Mutation: the sign checks above pin the direction: a corrected stamp for
	// the right lens must move the way the gap says (later for a positive gap).
	const int64_t stamp = MS(1000.0);
	leia_tsp_gap_offset(true, 1, 0, true, MS(20.0), &off);
	CHECK(stamp + off > stamp);
	CHECK(strcmp(leia_tsp_path_str(LEIA_TSP_PATH_GAP_CORRECTED), "gap-corrected") == 0);
	CHECK(LEIA_TSP_PATH_GAP_CORRECTED == 7 && LEIA_TSP_PATH_DROPPED == 6); // the recorder's columns stay
}

static void
test_ordinal_pairing(void)
{
	const int64_t P = MS(33.977);
	int64_t l[8], r[8];
	size_t il = 0, ir = 0;
	// Regular shared stamps: L has requests 0..3, R has 0..3; k = +1 pairs
	// the newest R (3) with L (2).
	for (int i = 0; i < 4; i++) {
		l[i] = r[i] = MS(1000.0) + i * P;
	}
	CHECK(leia_scam_pair_pick_ordinal(l, 4, r, 4, 1, &il, &ir) && il == 2 && ir == 3);
	CHECK(leia_scam_pair_pick_ordinal(l, 4, r, 4, 0, &il, &ir) && il == 3 && ir == 3);
	CHECK(leia_scam_pair_pick_ordinal(l, 4, r, 4, 3, &il, &ir) && il == 0 && ir == 3);
	// k = -1: the right of request m pairs with the left of m + 1: newest R
	// with a partner is 2 (L 3).
	CHECK(leia_scam_pair_pick_ordinal(l, 4, r, 4, -1, &il, &ir) && il == 3 && ir == 2);
	// R ahead of L (L of request 3 not here yet): with k = +1 R 3 pairs with
	// L 2, known from R's own stamps.
	CHECK(leia_scam_pair_pick_ordinal(l, 3, r, 4, 1, &il, &ir) && il == 2 && ir == 3);
	// Not enough history: k = 4 with 4 requests.
	CHECK(!leia_scam_pair_pick_ordinal(l, 4, r, 4, 4, &il, &ir));
	// Irregular stamps (the shared stamp alternating between two clocks:
	// intervals 12 / 56 ms): requests are still counted one by one.
	const double t[6] = {0, 12, 68, 80, 136, 148};
	for (int i = 0; i < 6; i++) {
		l[i] = r[i] = MS(1000.0 + t[i]);
	}
	CHECK(leia_scam_pair_pick_ordinal(l, 6, r, 6, 1, &il, &ir) && il == 4 && ir == 5);
	CHECK(leia_scam_pair_pick_ordinal(l, 6, r, 6, 2, &il, &ir) && il == 3 && ir == 5);
	// Mutation: stamp arithmetic at the same k cannot pair there (no stamp
	// within 0.3 P of t + P for the newest pairs).
	const int64_t tol = leia_scam_pair_tolerance_ns(MS(8.0), P);
	CHECK(leia_scam_pair_pick(l, 6, r[5] - P, tol) < 0);
	CHECK(leia_scam_pair_stamp_gaps(l, 6, r, 6, P) == 0);
	// A request both eyes lost: seen as a gap (diagnostic).
	l[0] = r[0] = MS(1000.0);
	l[1] = r[1] = MS(1000.0) + 2 * P;
	CHECK(leia_scam_pair_stamp_gaps(l, 2, r, 2, P) == 1);
}

static void
test_relock_bound(void)
{
	const int64_t P = MS(33.977);
	bool sat = false;
	CHECK(leia_scam_relock_best_shift_within(-MS(45.0), P, 0, 3, &sat) == 1 && !sat);
	CHECK(leia_scam_relock_best_shift_within(-MS(94.0), P, 0, 3, &sat) == 3 && !sat);
	CHECK(leia_scam_relock_best_shift_within(-MS(130.0), P, 0, 3, &sat) == 3 && sat);
	CHECK(leia_scam_relock_best_shift_within(MS(80.0), P, 0, 1, &sat) == -1 && sat);
	CHECK(leia_scam_relock_best_shift(-MS(80.0), P, 0) == 1); // phase 1's range
	struct leia_scam_relock r;
	memset(&r, 0, sizeof(r));
	leia_scam_relock_reset_within(&r, 5, 3);
	CHECK(r.shift == 3 && leia_scam_relock_max(&r) == 3);
	// A plain reset reads nothing of the struct (callers pass it uninitialised): phase 1's bound.
	memset(&r, 0x5a, sizeof(r));
	leia_scam_relock_reset(&r, 5);
	CHECK(r.shift == 1 && leia_scam_relock_max(&r) == 1);
	leia_scam_relock_set_max(&r, 99);
	CHECK(leia_scam_relock_max(&r) == LEIA_SCAM_RELOCK_MAX_SHIFT_LIMIT);
	leia_scam_relock_set_max(&r, 0);
	CHECK(leia_scam_relock_max(&r) == 1);
}

/*
 *
 * Following the estimate: long copy sessions.
 *
 */

struct follow_res
{
	double worst_res_ms;  //!< over the measured part (after the lock, outside the settle runs)
	double longest_over_s; //!< longest run with |true residual| > P/2 + margin
	uint32_t saturated_events, est_follows, est_losses, disagrees;
	int final_shift;
	double final_res_ms;
	bool saturated_end;
};

static uint32_t g_rng = 3u;
static double
noise1(void)
{
	g_rng = g_rng * 1664525u + 1013904223u;
	return (double)(g_rng >> 8) / (double)(1u << 24) - 0.5;
}

/*!
 * A front pair whose R - L gap starts at +23 ms and falls 0.294 ms/s
 * without bound (the long take), its per-lens stamps real until the gap
 * reaches 0, copies after. The estimator is modelled as the truth + 0.8 ms
 * of noise + a 1 ms bias, VALID except in [lost_from, lost_to).
 */
static struct follow_res
run_follow(double dur_s, int max_shift, bool use_estimate, bool sync_calibrated, double lost_from, double lost_to,
           bool est_wild)
{
	const int64_t P = MS(33.977);
	struct leia_scam_phase_cfg pc;
	memset(&pc, 0, sizeof(pc));
	pc.samples = 12;
	pc.threshold_ns = MS(3);
	pc.max_reopens = 4;
	pc.repair = true;
	pc.max_shift = max_shift;
	struct leia_scam_phase_lock l;
	leia_scam_phase_init(&l, &pc);
	struct leia_scam_follow_cfg fc;
	memset(&fc, 0, sizeof(fc));
	fc.follow = true;
	fc.copy_pin = true;
	fc.sync_calibrated = sync_calibrated;
	fc.use_estimate = use_estimate;
	fc.max_shift = max_shift;
	struct leia_scam_follow f;
	leia_scam_follow_init(&f, &fc);
	struct follow_res res;
	memset(&res, 0, sizeof(res));
	const double bound = (double)P / 2e6 + (double)leia_scam_relock_margin_ns(P) / 1e6;
	double run = 0.0;
	const int64_t t0 = 5000LL * 1000 * 1000 * 1000;
	const int64_t n = (int64_t)(dur_s * 1e9 / (double)P);
	for (int64_t k = 0; k < n; k++) {
		const double t = (double)k * (double)P / 1e9;
		const double g = sync_calibrated ? 0.0 : 23.0 - 0.294 * t;
		const int64_t L = t0 + k * P;
		int64_t ls = L, rs = L + MS(g);
		const bool copies = sync_calibrated || g <= 0.0;
		if (copies) {
			rs = ls = L;
		} else if (ls == rs) {
			rs++;
		}
		const bool lost = t >= lost_from && t < lost_to;
		const double est = est_wild ? 300.0 : g + 1.0 + 0.8 * 2.0 * noise1();
		leia_scam_follow_set_estimate(&f, !lost, MS(est), MS(0.7));
		const uint32_t ev = leia_scam_follow_feed(&f, &l, true, L, ls, rs, P);
		res.saturated_events += (ev & LEIA_SCAM_FOLLOW_SATURATED) != 0;
		res.disagrees += (ev & LEIA_SCAM_FOLLOW_EST_DISAGREE) != 0;
		if (l.state == LEIA_SCAM_PHASE_MEASURING) {
			continue;
		}
		const double r = g + (double)l.shift * (double)P / 1e6;
		res.final_res_ms = r;
		if (fabs(r) > bound) {
			run += (double)P / 1e9;
			if (run > res.longest_over_s) {
				res.longest_over_s = run;
			}
		} else {
			run = 0.0;
		}
		if (run == 0.0 && fabs(r) > res.worst_res_ms) {
			res.worst_res_ms = fabs(r);
		}
	}
	res.final_shift = l.shift;
	res.est_follows = f.est_follows;
	res.est_losses = f.est_losses;
	res.saturated_end = f.relock.saturated;
	return res;
}

static void
test_follow_estimate(void)
{
	const int64_t P = MS(33.977);
	const double settle = (double)LEIA_SCAM_RELOCK_DWELL_NS / 1e9 + LEIA_SCAM_RELOCK_WINDOW * (double)P / 1e9 + 0.5;
	// 400 s: 23 ms down to -94.6 ms (past -2.5 periods): k = 0, +1, +2, +3.
	struct follow_res r = run_follow(400.0, 3, true, false, -1, -1, false);
	printf("  long copy ramp, bound 3:  final shift %+d residual %.2f ms, longest over P/2+margin %.2f s, "
	       "saturated %u, estimate followed %u\n",
	       r.final_shift, r.final_res_ms, r.longest_over_s, r.saturated_events, r.est_follows);
	CHECK(r.final_shift == 3);
	CHECK(fabs(r.final_res_ms) < (double)P / 2e6);
	CHECK(r.longest_over_s <= settle);
	CHECK(r.saturated_events == 0);
	CHECK(r.est_follows == 1);
	// The phase-1 range (+-1): saturates (reported) and the residual runs away.
	r = run_follow(400.0, 1, true, false, -1, -1, false);
	printf("  long copy ramp, bound 1:  final shift %+d residual %.2f ms, saturated %u (at the end %d)\n",
	       r.final_shift, r.final_res_ms, r.saturated_events, r.saturated_end);
	CHECK(r.final_shift == 1 && r.saturated_events >= 1 && r.saturated_end);
	CHECK(r.longest_over_s > 60.0);
	// The estimate off (phase 1): copies release to 0, the residual is the gap.
	r = run_follow(400.0, 3, false, false, -1, -1, false);
	printf("  long copy ramp, no estimate: final shift %+d residual %.2f ms\n", r.final_shift, r.final_res_ms);
	CHECK(r.final_shift == 0 && r.final_res_ms < -90.0);
	// The estimate lost for 20 s mid-session (still device): released to 0,
	// followed again when it comes back, then within bounds to the end.
	r = run_follow(400.0, 3, true, false, 200.0, 220.0, false);
	printf("  long copy ramp, estimate lost 200..220 s: final shift %+d residual %.2f ms, followed %u, lost %u\n",
	       r.final_shift, r.final_res_ms, r.est_follows, r.est_losses);
	CHECK(r.est_losses == 1 && r.est_follows == 2);
	CHECK(r.final_shift == 3 && fabs(r.final_res_ms) < (double)P / 2e6);
	// Calibrated sync: identical stamps are real; a wild estimate changes nothing.
	r = run_follow(60.0, 3, true, true, -1, -1, true);
	CHECK(r.final_shift == 0 && r.est_follows == 0 && r.disagrees == 0);
	// Real stamps with a wild estimate: the stamps win; the disagreement is flagged.
	r = run_follow(40.0, 3, true, false, -1, -1, true);
	CHECK(r.final_shift == 0 && r.est_follows == 0 && r.disagrees > 0);
}

int
main(void)
{
	test_axes();
	test_frame_motion();
	test_owner();
	test_track_stamp();
	test_ordinal_pairing();
	test_relock_bound();
	test_follow_estimate();
	if (g_fail != 0) {
		fprintf(stderr, "%d check(s) failed\n", g_fail);
		return 1;
	}
	printf("test_scam_phase_gap: all passed\n");
	return 0;
}
