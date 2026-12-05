// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Gyroscope rate ring: integration between two instants.
 * @ingroup drv_leia_android
 */

#include "leia_gyro_ring.h"

#include <math.h>
#include <string.h>

void
leia_gyro_ring_reset(struct leia_gyro_ring *r)
{
	memset(r, 0, sizeof(*r));
}

//! The k-th oldest sample (k < n).
static const struct leia_gyro_sample *
at(const struct leia_gyro_ring *r, uint32_t k)
{
	return &r->s[(r->next + LEIA_GYRO_RING_CAP - r->n + k) % LEIA_GYRO_RING_CAP];
}

bool
leia_gyro_ring_push(struct leia_gyro_ring *r, int64_t t_ns, float wx, float wy, float wz)
{
	if (r->n > 0 && t_ns <= at(r, r->n - 1)->t_ns) {
		r->rejected++;
		return false;
	}
	struct leia_gyro_sample *s = &r->s[r->next];
	s->t_ns = t_ns;
	s->w[0] = wx;
	s->w[1] = wy;
	s->w[2] = wz;
	r->next = (r->next + 1) % LEIA_GYRO_RING_CAP;
	if (r->n < LEIA_GYRO_RING_CAP) {
		r->n++;
	}
	r->pushed++;
	return true;
}

bool
leia_gyro_ring_span(const struct leia_gyro_ring *r, int64_t *out_oldest_ns, int64_t *out_newest_ns)
{
	if (r->n == 0) {
		return false;
	}
	if (out_oldest_ns != NULL) {
		*out_oldest_ns = at(r, 0)->t_ns;
	}
	if (out_newest_ns != NULL) {
		*out_newest_ns = at(r, r->n - 1)->t_ns;
	}
	return true;
}

bool
leia_gyro_ring_covers(const struct leia_gyro_ring *r, int64_t t0_ns, int64_t t1_ns, int64_t slack_ns)
{
	if (r->n < 2) {
		return false;
	}
	const int64_t lo = t0_ns < t1_ns ? t0_ns : t1_ns;
	const int64_t hi = t0_ns < t1_ns ? t1_ns : t0_ns;
	return lo >= at(r, 0)->t_ns && hi <= at(r, r->n - 1)->t_ns + (slack_ns > 0 ? slack_ns : 0);
}

//! First index whose sample is newer than @p t (n when none).
static uint32_t
first_after(const struct leia_gyro_ring *r, int64_t t)
{
	uint32_t lo = 0, hi = r->n;
	while (lo < hi) {
		const uint32_t mid = (lo + hi) / 2;
		if (at(r, mid)->t_ns <= t) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	return lo;
}

//! The rate at @p t (linear between samples, held after the newest). @p t must be covered.
static void
rate_at(const struct leia_gyro_ring *r, int64_t t, double out[3])
{
	const uint32_t k = first_after(r, t);
	if (k >= r->n) {
		const struct leia_gyro_sample *s = at(r, r->n - 1);
		for (int i = 0; i < 3; i++) {
			out[i] = s->w[i];
		}
		return;
	}
	if (k == 0) {
		const struct leia_gyro_sample *s = at(r, 0);
		for (int i = 0; i < 3; i++) {
			out[i] = s->w[i];
		}
		return;
	}
	const struct leia_gyro_sample *a = at(r, k - 1), *b = at(r, k);
	const double f = (double)(t - a->t_ns) / (double)(b->t_ns - a->t_ns);
	for (int i = 0; i < 3; i++) {
		out[i] = a->w[i] + (b->w[i] - a->w[i]) * f;
	}
}

/*!
 * Calls @p fn for each sub-interval of [lo, hi] between consecutive
 * breakpoints (lo, the samples strictly inside, hi) with its length (s) and
 * mean rate (exact for a linear rate).
 */
typedef void (*span_fn)(void *ctx, double dt_s, const double mean_rate[3]);

static void
walk(const struct leia_gyro_ring *r, int64_t lo, int64_t hi, span_fn fn, void *ctx)
{
	int64_t ta = lo;
	double wa[3];
	rate_at(r, lo, wa);
	for (uint32_t k = first_after(r, lo); k < r->n; k++) {
		const struct leia_gyro_sample *s = at(r, k);
		if (s->t_ns >= hi) {
			break;
		}
		const double wb[3] = {s->w[0], s->w[1], s->w[2]};
		const double m[3] = {(wa[0] + wb[0]) * 0.5, (wa[1] + wb[1]) * 0.5, (wa[2] + wb[2]) * 0.5};
		fn(ctx, (double)(s->t_ns - ta) * 1e-9, m);
		ta = s->t_ns;
		memcpy(wa, wb, sizeof(wa));
	}
	if (hi > ta) {
		double wb[3];
		rate_at(r, hi, wb);
		const double m[3] = {(wa[0] + wb[0]) * 0.5, (wa[1] + wb[1]) * 0.5, (wa[2] + wb[2]) * 0.5};
		fn(ctx, (double)(hi - ta) * 1e-9, m);
	}
}

static void
sum_fn(void *ctx, double dt_s, const double m[3])
{
	double *acc = (double *)ctx;
	for (int i = 0; i < 3; i++) {
		acc[i] += m[i] * dt_s;
	}
}

bool
leia_gyro_ring_integrate(const struct leia_gyro_ring *r, int64_t t0_ns, int64_t t1_ns, int64_t slack_ns, double out[3])
{
	out[0] = out[1] = out[2] = 0.0;
	if (!leia_gyro_ring_covers(r, t0_ns, t1_ns, slack_ns)) {
		return false;
	}
	if (t0_ns == t1_ns) {
		return true;
	}
	const bool fwd = t1_ns > t0_ns;
	double acc[3] = {0, 0, 0};
	walk(r, fwd ? t0_ns : t1_ns, fwd ? t1_ns : t0_ns, sum_fn, acc);
	for (int i = 0; i < 3; i++) {
		out[i] = fwd ? acc[i] : -acc[i];
	}
	return true;
}

void
leia_quat_mul(const double a[4], const double b[4], double out[4])
{
	const double x = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
	const double y = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
	const double z = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
	const double w = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
	out[0] = x;
	out[1] = y;
	out[2] = z;
	out[3] = w;
}

void
leia_quat_from_rotvec(const double v[3], double out[4])
{
	const double th = sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
	// sin(th/2)/th, by its series near 0.
	const double k = th < 1e-6 ? 0.5 - th * th / 48.0 : sin(th * 0.5) / th;
	out[0] = v[0] * k;
	out[1] = v[1] * k;
	out[2] = v[2] * k;
	out[3] = cos(th * 0.5);
}

void
leia_quat_rotate(const double q[4], const double v[3], double out[3])
{
	const double p[4] = {v[0], v[1], v[2], 0.0};
	const double qi[4] = {-q[0], -q[1], -q[2], q[3]};
	double t[4], u[4];
	leia_quat_mul(q, p, t);
	leia_quat_mul(t, qi, u);
	out[0] = u[0];
	out[1] = u[1];
	out[2] = u[2];
}

static void
compose_fn(void *ctx, double dt_s, const double m[3])
{
	double *q = (double *)ctx;
	const double v[3] = {m[0] * dt_s, m[1] * dt_s, m[2] * dt_s};
	double dq[4], o[4];
	leia_quat_from_rotvec(v, dq);
	leia_quat_mul(q, dq, o); // body frame: each later increment on the right
	memcpy(q, o, sizeof(o));
}

bool
leia_gyro_ring_rotation(const struct leia_gyro_ring *r, int64_t t0_ns, int64_t t1_ns, int64_t slack_ns, double out_xyzw[4])
{
	out_xyzw[0] = out_xyzw[1] = out_xyzw[2] = 0.0;
	out_xyzw[3] = 1.0;
	if (!leia_gyro_ring_covers(r, t0_ns, t1_ns, slack_ns)) {
		return false;
	}
	if (t0_ns == t1_ns) {
		return true;
	}
	const bool fwd = t1_ns > t0_ns;
	double q[4] = {0, 0, 0, 1};
	walk(r, fwd ? t0_ns : t1_ns, fwd ? t1_ns : t0_ns, compose_fn, q);
	const double n = sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
	for (int i = 0; i < 4; i++) {
		q[i] /= n;
	}
	if (!fwd) {
		q[0] = -q[0];
		q[1] = -q[1];
		q[2] = -q[2];
	}
	memcpy(out_xyzw, q, sizeof(q));
	return true;
}

bool
leia_gyro_ring_mean_rate(const struct leia_gyro_ring *r, int64_t t0_ns, int64_t t1_ns, int64_t slack_ns, double out[3])
{
	out[0] = out[1] = out[2] = 0.0;
	if (!leia_gyro_ring_covers(r, t0_ns, t1_ns, slack_ns)) {
		return false;
	}
	if (t0_ns == t1_ns) {
		rate_at(r, t0_ns, out);
		return true;
	}
	double v[3];
	leia_gyro_ring_integrate(r, t0_ns, t1_ns, slack_ns, v);
	const double dt = (double)(t1_ns - t0_ns) * 1e-9;
	for (int i = 0; i < 3; i++) {
		out[i] = v[i] / dt;
	}
	return true;
}
