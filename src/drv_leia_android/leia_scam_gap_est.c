// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The R - L capture gap from the inter-eye shift and the gyroscope.
 * @ingroup drv_leia_android
 */

#include "leia_scam_gap_est.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

void
leia_scam_gap_cfg_default(struct leia_scam_gap_cfg *cfg)
{
	cfg->window_ns = 4000LL * 1000 * 1000;
	cfg->min_obs = 12;
	cfg->min_rate_rms = 0.08;
	cfg->drift_prior = 2e-3;
	cfg->drift_bound = 0.6e-3;
	cfg->noise_floor_px = 0.15;
	cfg->kappa_rel_sigma = 0.03;
	cfg->self_min_obs = 20;
	cfg->self_rel_sigma = 0.05;
}

void
leia_scam_gap_est_init(struct leia_scam_gap_est *e, const struct leia_scam_gap_cfg *cfg)
{
	memset(e, 0, sizeof(*e));
	e->cfg = *cfg;
}

void
leia_scam_gap_est_session(struct leia_scam_gap_est *e)
{
	e->next = 0;
	e->n = 0;
	e->have_fit = false;
	e->fit_gap_ns = e->fit_sigma_ns = e->fit_t_ns = 0;
	e->fit_used = 0;
	e->fit_resid_px = 0.0;
}

void
leia_scam_gap_est_set_kappa(struct leia_scam_gap_est *e, double kappa)
{
	e->kappa_given = kappa > 0.0 ? kappa : 0.0;
}

double
leia_scam_gap_est_self_kappa(const struct leia_scam_gap_est *e, double *out_rel_sigma)
{
	if (out_rel_sigma != NULL) {
		*out_rel_sigma = 1.0;
	}
	if (e->s_n < 2 || e->s_tt <= 0.0) {
		return 0.0;
	}
	const double k = e->s_td / e->s_tt;
	double var = (e->s_dd - 2.0 * k * e->s_td + k * k * e->s_tt) / (double)(e->s_n - 1);
	if (var < 0.0) {
		var = 0.0;
	}
	// Per unit weight; the sums are weighted, so var / s_tt is the slope's variance.
	const double rel = k != 0.0 ? sqrt(var / e->s_tt) / fabs(k) : 1.0;
	if (out_rel_sigma != NULL) {
		*out_rel_sigma = rel;
	}
	if (e->s_n < e->cfg.self_min_obs || rel > e->cfg.self_rel_sigma) {
		return 0.0;
	}
	return k;
}

void
leia_scam_gap_est_add_motion(struct leia_scam_gap_est *e, double theta_rad, double shift_px, double weight)
{
	if (!(weight > 0.0) || !isfinite(theta_rad) || !isfinite(shift_px)) {
		return;
	}
	// Once the gain is known, a shift far off it is a mismatch, not a sample.
	const double k = leia_scam_gap_est_self_kappa(e, NULL);
	if (k != 0.0) {
		const double r = shift_px - k * theta_rad;
		const double lim = fmax(3.0, 0.25 * fabs(shift_px));
		if (fabs(r) > lim) {
			e->motion_rejected++;
			return;
		}
	}
	e->s_tt += weight * theta_rad * theta_rad;
	e->s_td += weight * theta_rad * shift_px;
	e->s_dd += weight * shift_px * shift_px;
	e->s_n++;
}

double
leia_scam_gap_est_kappa(const struct leia_scam_gap_est *e, bool *out_self, bool *out_flipped)
{
	const double ks = leia_scam_gap_est_self_kappa(e, NULL);
	if (out_self != NULL) {
		*out_self = ks != 0.0;
	}
	if (out_flipped != NULL) {
		*out_flipped = ks < 0.0 && e->kappa_given > 0.0;
	}
	// The self-calibrated gain once it counts: it is measured with the same
	// shift measure and the same axis mapping as the slope, so a scale or a
	// sign either of them gets wrong cancels in slope / kappa. The given one
	// (intrinsics) until then.
	return ks != 0.0 ? ks : e->kappa_given;
}

void
leia_scam_gap_est_add(struct leia_scam_gap_est *e, const struct leia_scam_gap_obs *o)
{
	if (!(o->weight > 0.0) || !isfinite(o->shift_px) || !isfinite(o->rate)) {
		return;
	}
	if (e->n > 0) {
		const struct leia_scam_gap_obs *newest = &e->obs[(e->next + LEIA_SCAM_GAP_OBS_CAP - 1) % LEIA_SCAM_GAP_OBS_CAP];
		if (newest->t_ns - o->t_ns > e->cfg.window_ns) {
			return;
		}
	}
	e->obs[e->next] = *o;
	e->next = (e->next + 1) % LEIA_SCAM_GAP_OBS_CAP;
	if (e->n < LEIA_SCAM_GAP_OBS_CAP) {
		e->n++;
	}
}

int64_t
leia_scam_gap_est_guess(const struct leia_scam_gap_est *e)
{
	return e->have_fit ? e->fit_gap_ns : 0;
}

//! Solve the symmetric 3x3 system @p a x = @p b; also the inverse's (1,1) entry. False when singular.
static bool
solve3(const double a[3][3], const double b[3], double x[3], double *inv11)
{
	const double det = a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) -
	                   a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) +
	                   a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
	if (!(fabs(det) > 1e-300)) {
		return false;
	}
	double inv[3][3];
	inv[0][0] = (a[1][1] * a[2][2] - a[1][2] * a[2][1]) / det;
	inv[0][1] = (a[0][2] * a[2][1] - a[0][1] * a[2][2]) / det;
	inv[0][2] = (a[0][1] * a[1][2] - a[0][2] * a[1][1]) / det;
	inv[1][0] = (a[1][2] * a[2][0] - a[1][0] * a[2][2]) / det;
	inv[1][1] = (a[0][0] * a[2][2] - a[0][2] * a[2][0]) / det;
	inv[1][2] = (a[0][2] * a[1][0] - a[0][0] * a[1][2]) / det;
	inv[2][0] = (a[1][0] * a[2][1] - a[1][1] * a[2][0]) / det;
	inv[2][1] = (a[0][1] * a[2][0] - a[0][0] * a[2][1]) / det;
	inv[2][2] = (a[0][0] * a[1][1] - a[0][1] * a[1][0]) / det;
	for (int i = 0; i < 3; i++) {
		x[i] = inv[i][0] * b[0] + inv[i][1] * b[1] + inv[i][2] * b[2];
	}
	*inv11 = inv[1][1];
	return inv[1][1] > 0.0;
}

struct fit_out
{
	double c, g0, g1; //!< px, s, s/s
	double sigma_g0;  //!< s
	double resid;     //!< px
	uint32_t used;
};

/*!
 * Weighted LS of y = c + X (g0 + g1 tau) over the observations flagged in
 * @p use, with the drift prior on g1 (needs the residual sigma: iterated
 * twice from @p sigma0).
 */
static bool
fit_once(const struct leia_scam_gap_est *e,
         const uint32_t *idx,
         uint32_t m,
         const bool *use,
         double kappa,
         int64_t now_ns,
         double sigma0,
         struct fit_out *out)
{
	double s = sigma0;
	for (int iter = 0; iter < 2; iter++) {
		double a[3][3] = {{0}}, b[3] = {0};
		double sw = 0.0;
		uint32_t used = 0;
		for (uint32_t k = 0; k < m; k++) {
			if (!use[k]) {
				continue;
			}
			const struct leia_scam_gap_obs *o = &e->obs[idx[k]];
			const double X = kappa * o->rate;
			const double tau = (double)(o->t_ns - now_ns) * 1e-9;
			const double y = o->shift_px - X * (double)o->dt_ns * 1e-9;
			const double r[3] = {1.0, X, X * tau};
			for (int i = 0; i < 3; i++) {
				for (int j = 0; j < 3; j++) {
					a[i][j] += o->weight * r[i] * r[j];
				}
				b[i] += o->weight * r[i] * y;
			}
			sw += o->weight;
			used++;
		}
		if (used < 4 || sw <= 0.0) {
			return false;
		}
		const double lambda = (s * s) / (e->cfg.drift_prior * e->cfg.drift_prior);
		a[2][2] += lambda;
		double x[3], inv11;
		if (!solve3(a, b, x, &inv11)) {
			return false;
		}
		double ssr = 0.0;
		for (uint32_t k = 0; k < m; k++) {
			if (!use[k]) {
				continue;
			}
			const struct leia_scam_gap_obs *o = &e->obs[idx[k]];
			const double X = kappa * o->rate;
			const double tau = (double)(o->t_ns - now_ns) * 1e-9;
			const double y = o->shift_px - X * (double)o->dt_ns * 1e-9;
			const double rr = y - x[0] - X * (x[1] + x[2] * tau);
			ssr += o->weight * rr * rr;
		}
		const double dof = sw * (double)(used - 3) / (double)used;
		s = sqrt(ssr / (dof > 1.0 ? dof : 1.0));
		if (s < e->cfg.noise_floor_px) {
			s = e->cfg.noise_floor_px;
		}
		out->c = x[0];
		out->g0 = x[1];
		out->g1 = x[2];
		out->sigma_g0 = s * sqrt(inv11);
		out->resid = s;
		out->used = used;
	}
	return true;
}

static int
cmp_double(const void *a, const void *b)
{
	const double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : (x > y ? 1 : 0);
}

void
leia_scam_gap_est_update(struct leia_scam_gap_est *e, int64_t now_ns, int64_t accept_ns, struct leia_scam_gap_report *out)
{
	memset(out, 0, sizeof(*out));
	bool self = false, flipped = false;
	const double kappa = leia_scam_gap_est_kappa(e, &self, &flipped);
	out->kappa = kappa;
	out->kappa_self = self;
	out->kappa_flipped = flipped;

	// The window.
	uint32_t idx[LEIA_SCAM_GAP_OBS_CAP];
	bool use[LEIA_SCAM_GAP_OBS_CAP];
	uint32_t m = 0;
	double r2 = 0.0, sw = 0.0;
	for (uint32_t k = 0; k < e->n; k++) {
		const uint32_t i = (e->next + LEIA_SCAM_GAP_OBS_CAP - e->n + k) % LEIA_SCAM_GAP_OBS_CAP;
		const int64_t age = now_ns - e->obs[i].t_ns;
		if (age < 0 || age > e->cfg.window_ns) {
			continue;
		}
		idx[m] = i;
		use[m] = true;
		r2 += e->obs[i].weight * e->obs[i].rate * e->obs[i].rate;
		sw += e->obs[i].weight;
		m++;
	}
	out->rate_rms = sw > 0.0 ? sqrt(r2 / sw) : 0.0;

	bool fresh = false;
	struct fit_out f = {0};
	if (kappa != 0.0 && m >= e->cfg.min_obs && out->rate_rms >= e->cfg.min_rate_rms &&
	    fit_once(e, idx, m, use, kappa, now_ns, 0.5, &f)) {
		// One pass of outlier rejection (a mismatched pair, a moving subject).
		double res[LEIA_SCAM_GAP_OBS_CAP], ab[LEIA_SCAM_GAP_OBS_CAP];
		for (uint32_t k = 0; k < m; k++) {
			const struct leia_scam_gap_obs *o = &e->obs[idx[k]];
			const double X = kappa * o->rate;
			const double tau = (double)(o->t_ns - now_ns) * 1e-9;
			const double y = o->shift_px - X * (double)o->dt_ns * 1e-9;
			res[k] = y - f.c - X * (f.g0 + f.g1 * tau);
			ab[k] = fabs(res[k]);
		}
		qsort(ab, m, sizeof(double), cmp_double);
		const double mad = 1.4826 * ab[m / 2];
		const double lim = fmax(4.0 * mad, 1.0);
		uint32_t kept = 0;
		for (uint32_t k = 0; k < m; k++) {
			use[k] = fabs(res[k]) <= lim;
			kept += use[k] ? 1 : 0;
		}
		struct fit_out f2 = f;
		if (kept >= e->cfg.min_obs && kept < m && fit_once(e, idx, m, use, kappa, now_ns, f.resid, &f2)) {
			f = f2;
		}
		double rel = 0.0;
		if (self) {
			leia_scam_gap_est_self_kappa(e, &rel);
		} else {
			rel = e->cfg.kappa_rel_sigma;
		}
		const double sig = sqrt(f.sigma_g0 * f.sigma_g0 + (f.g0 * rel) * (f.g0 * rel));
		const int64_t sig_ns = (int64_t)llround(sig * 1e9);
		// A window thinning out (the device coming to rest) gives worse fits
		// than the last good one aged: keep holding that one instead.
		const double prev_aged = e->have_fit ? (double)e->fit_sigma_ns + e->cfg.drift_bound * (double)(now_ns - e->fit_t_ns)
		                                     : 1e30;
		if (sig_ns <= accept_ns && (double)sig_ns <= prev_aged) {
			fresh = true;
			e->have_fit = true;
			e->fit_gap_ns = (int64_t)llround(f.g0 * 1e9);
			e->fit_sigma_ns = sig_ns;
			e->fit_t_ns = now_ns;
			e->fit_used = f.used;
			e->fit_resid_px = f.resid;
			e->fits++;
		} else {
			e->rejected_fits++;
		}
	}
	if (!e->have_fit) {
		out->state = LEIA_SCAM_GAP_UNKNOWN;
		return;
	}
	out->fitted_at_ns = e->fit_t_ns;
	out->obs_used = e->fit_used;
	out->resid_px = e->fit_resid_px;
	if (fresh) {
		out->state = LEIA_SCAM_GAP_VALID;
		out->gap_ns = e->fit_gap_ns;
		out->sigma_ns = e->fit_sigma_ns;
		return;
	}
	const double aged = (double)e->fit_sigma_ns + e->cfg.drift_bound * (double)(now_ns - e->fit_t_ns);
	out->sigma_ns = (int64_t)aged;
	if (aged > (double)accept_ns) {
		out->state = LEIA_SCAM_GAP_UNKNOWN;
		return;
	}
	out->state = LEIA_SCAM_GAP_HELD;
	out->gap_ns = e->fit_gap_ns;
}

const char *
leia_scam_gap_state_str(enum leia_scam_gap_state s)
{
	switch (s) {
	case LEIA_SCAM_GAP_VALID: return "VALID";
	case LEIA_SCAM_GAP_HELD: return "HELD (no rotation, aging)";
	default: return "UNKNOWN";
	}
}

/*
 *
 * Axes.
 *
 */

//! cos / sin of a multiple of 90 degrees, exactly.
static void
quarter(int32_t deg, int *c, int *s)
{
	const int q = (int)((((deg % 360) + 360) % 360) / 90);
	static const int cs[4][2] = {{1, 0}, {0, 1}, {-1, 0}, {0, -1}};
	*c = cs[q][0];
	*s = cs[q][1];
}

void
leia_scam_axes_camera_from_device(bool front, int32_t theta_deg, double out[3][3])
{
	const double xu[3] = {front ? -1.0 : 1.0, 0.0, 0.0};
	const double yu[3] = {0.0, -1.0, 0.0};
	const double zu[3] = {0.0, 0.0, front ? 1.0 : -1.0};
	int c, s;
	quarter(theta_deg, &c, &s);
	for (int i = 0; i < 3; i++) {
		out[0][i] = c * xu[i] + s * yu[i];
		out[1][i] = -s * xu[i] + c * yu[i];
		out[2][i] = zu[i];
	}
}

void
leia_scam_axes_eye_from_camera(uint32_t rot_deg, double out[3][3])
{
	int c, s;
	quarter((int32_t)rot_deg, &c, &s);
	// Rows x_E, y_E, z_E in camera coordinates.
	out[0][0] = c;
	out[0][1] = -s;
	out[0][2] = 0;
	out[1][0] = s;
	out[1][1] = c;
	out[1][2] = 0;
	out[2][0] = 0;
	out[2][1] = 0;
	out[2][2] = 1;
}

void
leia_scam_axes_mul(const double a[3][3], const double b[3][3], double out[3][3])
{
	double t[3][3];
	for (int i = 0; i < 3; i++) {
		for (int j = 0; j < 3; j++) {
			t[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j];
		}
	}
	memcpy(out, t, sizeof(t));
}

void
leia_scam_axes_apply(const double m[3][3], const double v[3], double out[3])
{
	double t[3];
	for (int i = 0; i < 3; i++) {
		t[i] = m[i][0] * v[0] + m[i][1] * v[1] + m[i][2] * v[2];
	}
	memcpy(out, t, sizeof(t));
}

int
leia_scam_axes_estimator_axis(uint32_t rot_deg)
{
	return (rot_deg % 180) == 90 ? 0 : 1;
}

double
leia_scam_axes_image_rate(const double cam_from_dev[3][3], int axis, const double v_d[3])
{
	double c[3];
	leia_scam_axes_apply(cam_from_dev, v_d, c);
	return axis == 0 ? -c[1] : c[0];
}
