// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Host unit test: the gyroscope rate ring (leia_gyro_ring.h): coverage,
 *         integration against closed forms, the body-frame quaternion, the
 *         mean rate. Each group also checks that a mutated computation is
 *         caught by the same check (it must FAIL).
 */

#include "leia_gyro_ring.h"

#include <math.h>
#include <stdio.h>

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

#define NS(s) ((int64_t)llround((s)*1e9))

static struct leia_gyro_ring g_r;

//! Fill the ring at @p hz from t = 1000 s with rate(t) for @p dur seconds.
static void
fill(double hz, double dur, void (*rate)(double t, double w[3]))
{
	leia_gyro_ring_reset(&g_r);
	const int n = (int)(dur * hz);
	for (int k = 0; k <= n; k++) {
		const double t = (double)k / hz;
		double w[3];
		rate(t, w);
		leia_gyro_ring_push(&g_r, NS(1000.0 + t), (float)w[0], (float)w[1], (float)w[2]);
	}
}

static void
const_rate(double t, double w[3])
{
	(void)t;
	w[0] = 0.5;
	w[1] = -0.25;
	w[2] = 0.1;
}

static void
ramp_rate(double t, double w[3])
{
	w[0] = 0.2 + 0.8 * t; // linear: integrated exactly by the linear model
	w[1] = 0.0;
	w[2] = -0.3 * t;
}

static void
sine_rate(double t, double w[3])
{
	w[0] = 1.2 * sin(2.0 * M_PI * 1.3 * t);
	w[1] = 0.4 * cos(2.0 * M_PI * 0.7 * t);
	w[2] = 0.0;
}

static void
test_coverage(void)
{
	fill(200.0, 2.0, const_rate);
	int64_t lo = 0, hi = 0;
	CHECK(leia_gyro_ring_span(&g_r, &lo, &hi));
	CHECK(lo == NS(1000.0) && hi == NS(1002.0));
	CHECK(leia_gyro_ring_covers(&g_r, NS(1000.5), NS(1001.5), 0));
	CHECK(leia_gyro_ring_covers(&g_r, NS(1001.5), NS(1000.5), 0)); // either order
	CHECK(!leia_gyro_ring_covers(&g_r, NS(999.99), NS(1000.5), 0)); // older than the oldest
	CHECK(!leia_gyro_ring_covers(&g_r, NS(1001.0), NS(1002.004), 0)); // newer than the newest
	CHECK(leia_gyro_ring_covers(&g_r, NS(1001.0), NS(1002.004), NS(0.005))); // within the slack
	double v[3];
	CHECK(!leia_gyro_ring_integrate(&g_r, NS(1001.0), NS(1002.1), NS(0.005), v));
	// Out of order is refused and counted.
	CHECK(!leia_gyro_ring_push(&g_r, NS(1001.0), 0, 0, 0));
	CHECK(g_r.rejected == 1);
	// The ring keeps the newest LEIA_GYRO_RING_CAP samples.
	fill(200.0, 10.0, const_rate);
	CHECK(g_r.n == LEIA_GYRO_RING_CAP);
	CHECK(leia_gyro_ring_span(&g_r, &lo, &hi));
	CHECK(hi == NS(1010.0));
	CHECK(lo == NS(1010.0) - (int64_t)(LEIA_GYRO_RING_CAP - 1) * NS(0.005));
}

static void
test_integrate(void)
{
	double v[3];
	fill(200.0, 2.0, const_rate);
	CHECK(leia_gyro_ring_integrate(&g_r, NS(1000.3), NS(1000.323), 0, v));
	CHECK(fabs(v[0] - 0.5 * 0.023) < 1e-9 && fabs(v[1] + 0.25 * 0.023) < 1e-9 && fabs(v[2] - 0.1 * 0.023) < 1e-9);
	// Backwards = the negative.
	double b[3];
	CHECK(leia_gyro_ring_integrate(&g_r, NS(1000.323), NS(1000.3), 0, b));
	CHECK(fabs(b[0] + v[0]) < 1e-12);

	// A linear rate between samples is integrated exactly, off the sample grid.
	fill(97.0, 2.0, ramp_rate);
	const double a = 0.4137, z = 1.2921;
	CHECK(leia_gyro_ring_integrate(&g_r, NS(1000.0 + a), NS(1000.0 + z), 0, v));
	const double ex = 0.2 * (z - a) + 0.4 * (z * z - a * a);
	const double ez = -0.15 * (z * z - a * a);
	CHECK(fabs(v[0] - ex) < 1e-6);
	CHECK(fabs(v[2] - ez) < 1e-6);
	// Mutation: the wrong span (the old sample-grid answer, rounded to samples) must miss.
	double m[3];
	leia_gyro_ring_integrate(&g_r, NS(1000.0 + 41.0 / 97.0), NS(1000.0 + 125.0 / 97.0), 0, m);
	CHECK(fabs(m[0] - ex) > 1e-4);

	// A 1.3 Hz sine at 200 Hz: within 0.2 % of the closed form over a frame gap.
	fill(200.0, 2.0, sine_rate);
	const double t0 = 0.6123, t1 = 0.6123 + 0.024;
	CHECK(leia_gyro_ring_integrate(&g_r, NS(1000.0 + t0), NS(1000.0 + t1), 0, v));
	const double w = 2.0 * M_PI * 1.3;
	const double exs = 1.2 / w * (cos(w * t0) - cos(w * t1));
	CHECK(fabs(v[0] - exs) < 2e-3 * fabs(exs) + 1e-7);
	double mr[3];
	CHECK(leia_gyro_ring_mean_rate(&g_r, NS(1000.0 + t0), NS(1000.0 + t1), 0, mr));
	CHECK(fabs(mr[0] - exs / 0.024) < 2e-3 * fabs(exs / 0.024) + 1e-5);
	// Mean rate over a zero span = the rate there.
	CHECK(leia_gyro_ring_mean_rate(&g_r, NS(1000.0 + t0), NS(1000.0 + t0), 0, mr));
	CHECK(fabs(mr[0] - 1.2 * sin(w * t0)) < 5e-3);
}

static void
test_quaternion(void)
{
	// Constant rate about a fixed axis: q = exp(theta / 2 axis) exactly.
	fill(200.0, 2.0, const_rate);
	double q[4];
	const double dt = 0.5;
	CHECK(leia_gyro_ring_rotation(&g_r, NS(1000.25), NS(1000.25 + dt), 0, q));
	const double wv[3] = {0.5 * dt, -0.25 * dt, 0.1 * dt};
	double e[4];
	leia_quat_from_rotvec(wv, e);
	for (int i = 0; i < 4; i++) {
		CHECK(fabs(q[i] - e[i]) < 1e-6);
	}
	// Backwards = the inverse.
	double qi[4], id[4];
	CHECK(leia_gyro_ring_rotation(&g_r, NS(1000.25 + dt), NS(1000.25), 0, qi));
	leia_quat_mul(q, qi, id);
	CHECK(fabs(id[3] - 1.0) < 1e-9 && fabs(id[0]) < 1e-9);

	// Body frame, composed on the right: a rate about x for the first half,
	// about y for the second gives q = qx * qy (not qy * qx).
	leia_gyro_ring_reset(&g_r);
	for (int k = 0; k <= 400; k++) {
		const double t = k * 0.005;
		const bool first = t < 1.0;
		leia_gyro_ring_push(&g_r, NS(1000.0 + t), first ? 1.0f : 0.0f, first ? 0.0f : 1.0f, 0.0f);
	}
	// Sample 200 (t = 1.0) carries the second half's rate, so the switch is a
	// ramp over [0.995, 1.0]; integrate [0, 0.995] and [1.0, 2.0] cleanly.
	double qa[4], qb[4], qab[4], qba[4], qall[4];
	CHECK(leia_gyro_ring_rotation(&g_r, NS(1000.0), NS(1000.995), 0, qa));
	CHECK(leia_gyro_ring_rotation(&g_r, NS(1001.0), NS(1002.0), 0, qb));
	leia_quat_mul(qa, qb, qab);
	leia_quat_mul(qb, qa, qba);
	double qr[4];
	CHECK(leia_gyro_ring_rotation(&g_r, NS(1000.995), NS(1001.0), 0, qr));
	double t1[4];
	leia_quat_mul(qa, qr, t1);
	leia_quat_mul(t1, qb, qall);
	CHECK(leia_gyro_ring_rotation(&g_r, NS(1000.0), NS(1002.0), 0, q));
	for (int i = 0; i < 4; i++) {
		CHECK(fabs(q[i] - qall[i]) < 1e-9);
	}
	// Mutation: the other order is a different rotation (0.5 rad apart), so it must not match.
	double d = 0;
	for (int i = 0; i < 4; i++) {
		d += fabs(qab[i] - qba[i]);
	}
	CHECK(d > 0.1);
	// Meaning of q: a world-fixed direction seen at t1 is q d q^-1 at t0. A rate
	// about +z by 90 deg: the world x axis, seen at t1 along -y_body, was +x_body at t0.
	leia_gyro_ring_reset(&g_r);
	leia_gyro_ring_push(&g_r, NS(1000.0), 0, 0, (float)(M_PI / 2));
	leia_gyro_ring_push(&g_r, NS(1001.0), 0, 0, (float)(M_PI / 2));
	CHECK(leia_gyro_ring_rotation(&g_r, NS(1000.0), NS(1001.0), 0, q));
	const double seen_t1[3] = {0.0, -1.0, 0.0};
	double at_t0[3];
	leia_quat_rotate(q, seen_t1, at_t0);
	CHECK(fabs(at_t0[0] - 1.0) < 1e-6 && fabs(at_t0[1]) < 1e-6);
	// Mutation: the inverse must put it elsewhere.
	const double qinv[4] = {-q[0], -q[1], -q[2], q[3]};
	leia_quat_rotate(qinv, seen_t1, at_t0);
	CHECK(fabs(at_t0[0] - 1.0) > 0.5);
}

int
main(void)
{
	test_coverage();
	test_integrate();
	test_quaternion();
	if (g_fail != 0) {
		fprintf(stderr, "%d check(s) failed\n", g_fail);
		return 1;
	}
	printf("test_gyro_ring: all passed\n");
	return 0;
}
