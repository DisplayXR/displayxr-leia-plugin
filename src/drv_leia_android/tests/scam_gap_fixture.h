// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Test helper: load a capture-gap fixture (tests/fixtures/scam_gap_take*.csv)
 *         and replay it through the gyro ring and the gap estimator the way the
 *         driver's gap worker does.
 *
 * Header-only, for the host tests.
 */

#pragma once

#include "leia_gyro_ring.h"
#include "leia_scam_gap_est.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef LEIA_TEST_FIXTURE_DIR
#define LEIA_TEST_FIXTURE_DIR "."
#endif

#define FX_MAX_FRAMES 4096
#define FX_MAX_GYRO 8192
#define FX_MAX_REFS 128

struct fx_frame
{
	double t_ms;
	int lr_ok;
	double lr_dx, lr_dy, lr_conf;
	int m0_ok;
	double m0_dx, m0_conf;
	bool have_phys;
	double phys_gap_ms;
};

struct fx_take
{
	int64_t exposure_ns, skew_ns;
	struct fx_frame f[FX_MAX_FRAMES];
	uint32_t nf;
	double g_t_ms[FX_MAX_GYRO], g_wx[FX_MAX_GYRO], g_wy[FX_MAX_GYRO];
	uint32_t ng;
	double ref_t[FX_MAX_REFS], ref_gap[FX_MAX_REFS];
	uint32_t nref;
};

static bool
fx_load(const char *name, struct fx_take *t)
{
	char path[512];
	snprintf(path, sizeof(path), "%s/%s", LEIA_TEST_FIXTURE_DIR, name);
	FILE *fp = fopen(path, "r");
	if (fp == NULL) {
		fprintf(stderr, "cannot open fixture %s\n", path);
		return false;
	}
	memset(t, 0, sizeof(*t));
	char line[512];
	while (fgets(line, sizeof(line), fp) != NULL) {
		long long a, b;
		double x, y;
		if (sscanf(line, "# exposure_ns %lld skew_ns %lld", &a, &b) == 2) {
			t->exposure_ns = a;
			t->skew_ns = b;
		} else if (sscanf(line, "# ref %lf %lf", &x, &y) == 2 && t->nref < FX_MAX_REFS) {
			t->ref_t[t->nref] = x;
			t->ref_gap[t->nref] = y;
			t->nref++;
		} else if (line[0] == 'F' && line[1] == ',' && line[2] != 't' && t->nf < FX_MAX_FRAMES) {
			struct fx_frame *f = &t->f[t->nf];
			char tail[64] = {0};
			const int n = sscanf(line, "F,%lf,%d,%lf,%lf,%lf,%d,%lf,%lf,%63s", &f->t_ms, &f->lr_ok, &f->lr_dx,
			                     &f->lr_dy, &f->lr_conf, &f->m0_ok, &f->m0_dx, &f->m0_conf, tail);
			if (n >= 8) {
				f->have_phys = n == 9 && tail[0] != '\0';
				f->phys_gap_ms = f->have_phys ? atof(tail) : 0.0;
				t->nf++;
			}
		} else if (line[0] == 'G' && line[1] == ',' && line[2] != 't' && t->ng < FX_MAX_GYRO) {
			double gt, wx, wy;
			if (sscanf(line, "G,%lf,%lf,%lf", &gt, &wx, &wy) == 3) {
				t->g_t_ms[t->ng] = gt;
				t->g_wx[t->ng] = wx * 1e-3;
				t->g_wy[t->ng] = wy * 1e-3;
				t->ng++;
			}
		}
	}
	fclose(fp);
	return t->nf > 10 && t->ng > 100;
}

#define FX_NS(ms) ((int64_t)llround((ms)*1e6))

//! What a replay does differently (the mutations check that the tests notice).
struct fx_replay_cfg
{
	bool front;
	int32_t theta;        //!< SENSOR_ORIENTATION the replay assumes
	uint32_t rot;         //!< eye turn
	double kappa_given;   //!< 0 = self-calibrate
	double gyro_sign;     //!< +1; -1 flips the gyroscope
	double time_shift_ms; //!< added to every capture time (where the gyro is read)
	bool no_self;         //!< never self-calibrate kappa (the given one only)
	double after_s;       //!< ref points before this are not counted (convergence)
};

struct fx_replay_out
{
	uint32_t checked, within; //!< ref points compared, and how many within the tolerance
	double max_err_ms;
	double first_ms, last_ms; //!< the estimate at the first and last ref point
	double kappa;
	bool kappa_self;
	uint32_t valid_reports;
	//! The estimate at each counted ref point (ms; NAN = UNKNOWN there).
	double est_ms[FX_MAX_REFS];
};

/*!
 * Replay @p t; compare the estimate against the take's ref points (the
 * offline windowed fit) within @p tol_ms. The capture time of a kept frame is
 * its image stamp + exposure / 2 + skew x the band's row fraction (0.5).
 */
static void
fx_replay(const struct fx_take *t, const struct fx_replay_cfg *rc, double tol_ms, struct fx_replay_out *out, bool verbose)
{
	memset(out, 0, sizeof(*out));
	static struct leia_gyro_ring ring;
	leia_gyro_ring_reset(&ring);
	double cfd[3][3];
	leia_scam_axes_camera_from_device(rc->front, rc->theta, cfd);
	const int axis = leia_scam_axes_estimator_axis(rc->rot);
	struct leia_scam_gap_cfg gc;
	leia_scam_gap_cfg_default(&gc);
	if (rc->no_self) {
		gc.self_min_obs = UINT32_MAX;
	}
	static struct leia_scam_gap_est e;
	leia_scam_gap_est_init(&e, &gc);
	leia_scam_gap_est_set_kappa(&e, rc->kappa_given);
	const int64_t mid = t->exposure_ns / 2 + t->skew_ns / 2;
	const int64_t period = 33333333;
	uint32_t gi = 0;
	uint32_t ri = 0;
	int64_t prev_t = 0;
	bool have_prev = false;
	for (uint32_t k = 0; k < t->nf; k++) {
		const struct fx_frame *f = &t->f[k];
		const int64_t tc = FX_NS(f->t_ms + rc->time_shift_ms) + mid;
		// The gyro as the reader would have it 150 ms after the capture.
		while (gi < t->ng && FX_NS(t->g_t_ms[gi]) <= tc + 150000000LL) {
			leia_gyro_ring_push(&ring, FX_NS(t->g_t_ms[gi]), (float)(rc->gyro_sign * t->g_wx[gi]),
			                    (float)(rc->gyro_sign * t->g_wy[gi]), 0.0f);
			gi++;
		}
		if (f->m0_ok && have_prev) {
			double v[3];
			if (leia_gyro_ring_integrate(&ring, prev_t, tc, 0, v)) {
				leia_scam_gap_est_add_motion(&e, leia_scam_axes_image_rate(cfd, axis, v), f->m0_dx, f->m0_conf);
			}
		}
		prev_t = tc;
		have_prev = true;
		if (f->lr_ok) {
			const int64_t g = leia_scam_gap_est_guess(&e);
			double w[3];
			if (leia_gyro_ring_mean_rate(&ring, tc, tc + g, 0, w)) {
				struct leia_scam_gap_obs o = {tc, f->lr_dx, leia_scam_axes_image_rate(cfd, axis, w), 0, f->lr_conf};
				leia_scam_gap_est_add(&e, &o);
			}
		}
		struct leia_scam_gap_report r;
		leia_scam_gap_est_update(&e, tc, period / 8, &r);
		out->valid_reports += r.state == LEIA_SCAM_GAP_VALID ? 1 : 0;
		out->kappa = r.kappa;
		out->kappa_self = r.kappa_self;
		// Compare at each ref point the first time the replay passes it.
		while (ri < t->nref && f->t_ms * 1e-3 >= t->ref_t[ri]) {
			out->est_ms[ri] = NAN;
			if (t->ref_t[ri] < rc->after_s) {
				ri++;
				continue;
			}
			if (r.state != LEIA_SCAM_GAP_UNKNOWN) {
				out->est_ms[ri] = (double)r.gap_ns / 1e6;
				const double est = (double)r.gap_ns / 1e6;
				const double err = fabs(est - t->ref_gap[ri]);
				out->checked++;
				out->within += err <= tol_ms ? 1 : 0;
				out->max_err_ms = err > out->max_err_ms ? err : out->max_err_ms;
				if (out->checked == 1) {
					out->first_ms = est;
				}
				out->last_ms = est;
				if (verbose) {
					printf("    t %5.1f s  ref %6.2f ms  est %6.2f +- %4.2f ms (%s, kappa %.1f%s)\n", t->ref_t[ri],
					       t->ref_gap[ri], est, (double)r.sigma_ns / 1e6, leia_scam_gap_state_str(r.state),
					       r.kappa, r.kappa_self ? " self" : "");
				}
			} else if (verbose) {
				printf("    t %5.1f s  ref %6.2f ms  est UNKNOWN\n", t->ref_t[ri], t->ref_gap[ri]);
			}
			ri++;
		}
	}
}
