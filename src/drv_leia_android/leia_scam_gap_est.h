// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The R - L capture gap of a stereo pair, from the picture and the gyroscope.
 *
 * Two lenses that free-run start their frames G apart (G = right - left start
 * of exposure of one request; it moves slowly, either sign). While the device
 * rotates, the eye captured later sees the scene moved by the rotation over
 * G. Along the estimator's image axis (the sensor axis across the lens
 * baseline, so a change of scene depth moves the eyes' disparity along the
 * other one) the shift of the right eye against the left one is
 *
 *     s = c + kappa * omega * (G + dt)
 *
 * with c the scene disparity and the lenses' mounting offset along that axis
 * (an intercept), kappa the image's gain (band pixels per radian: the focal
 * length in band pixels, see leia_scam_axes_image_rate for its sign), omega
 * the device's rotation rate mapped to that image axis (mean over the span
 * between the two captures), and dt the delivered pair's image-stamp
 * distance (shift x period; 0 when the pair is the request's own). The
 * estimator fits c and G over a sliding window (4 s) by weighted least
 * squares, with a slowly moving G (a drift term, held near 0 by a prior of
 * 2 ms/s), one pass of outlier rejection, and reports G at the newest sample
 * with its standard error: gap = slope / kappa.
 *
 * kappa is self-calibrated from one lens's own motion: the shift between two
 * of its frames against the rotation integrated between them
 * (leia_scam_gap_est_add_motion), a fit through the origin. Until that
 * counts, the calibration intrinsics give it when the driver has them
 * (leia_scam_gap_est_set_kappa); afterwards they are the cross-check (the
 * driver logs a disagreement). See leia_scam_gap_est_kappa for why the
 * self-calibrated gain wins.
 *
 * Convergence is honest: the slope needs rotation. With the device still the
 * fit is degenerate and is not taken; the last estimate is HELD while its
 * sigma grows at the drift bound (cfg.drift_bound, 0.6 ms/s: the gap has
 * been seen moving 0.3 to 0.6 ms/s), and once the sigma passes the
 * acceptance (period / 8, given per update) the gap is UNKNOWN.
 *
 * The gap is never a constant here and never assumed monotonic or settled.
 *
 * No Android, vendor SDK or runtime dependency: host-tested
 * (tests/test_scam_gap_est.c, Linux CI).
 *
 * @ingroup drv_leia_android
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Pair observations held (over 4 s at 15 Hz with room).
#define LEIA_SCAM_GAP_OBS_CAP 128u

enum leia_scam_gap_state
{
	LEIA_SCAM_GAP_UNKNOWN = 0, //!< no estimate, or its sigma passed the acceptance
	LEIA_SCAM_GAP_VALID = 1,   //!< fitted from the window just now
	LEIA_SCAM_GAP_HELD = 2,    //!< the window has too little rotation: the last fit, aged
};

struct leia_scam_gap_cfg
{
	int64_t window_ns;          //!< sliding window (4 s)
	uint32_t min_obs;           //!< observations in the window before a fit (12)
	double min_rate_rms;        //!< rms of the mapped rate in the window below this: no fit (rad/s, 0.08)
	double drift_prior;         //!< prior sigma of the gap's drift (s/s, 2e-3)
	double drift_bound;         //!< how fast a held gap's sigma grows (s/s, 0.6e-3)
	double noise_floor_px;      //!< the residual's sigma is at least this (band px, 0.15)
	double kappa_rel_sigma;     //!< relative uncertainty of a given kappa (0.03)
	uint32_t self_min_obs;      //!< motion observations before the self-calibrated kappa counts (20)
	double self_rel_sigma;      //!< and its relative sigma at most (0.05)
};

void
leia_scam_gap_cfg_default(struct leia_scam_gap_cfg *cfg);

struct leia_scam_gap_obs
{
	int64_t t_ns;      //!< the left eye's capture (any one clock; only differences count)
	double shift_px;   //!< right against left, along the estimator axis (band px)
	double rate;       //!< mapped rotation rate (rad/s; leia_scam_axes_image_rate)
	int64_t dt_ns;     //!< the pair's image-stamp distance (right - left)
	double weight;     //!< 0..1 (the shift's confidence)
};

//! What the estimator says at one instant.
struct leia_scam_gap_report
{
	enum leia_scam_gap_state state;
	int64_t gap_ns;      //!< R - L of one request (0 when UNKNOWN)
	int64_t sigma_ns;    //!< its standard error (aged when HELD)
	int64_t fitted_at_ns; //!< when the estimate was last fitted
	uint32_t obs_used;   //!< observations in the last fit
	double rate_rms;     //!< the window's rms mapped rate (rad/s)
	double resid_px;     //!< the last fit's residual sigma (band px)
	double kappa;        //!< the gain in use (band px / rad)
	bool kappa_self;     //!< ... self-calibrated (no intrinsics)
	bool kappa_flipped;  //!< the self-calibration's sign overrode the given kappa's (an axis mapping off by a turn)
};

struct leia_scam_gap_est
{
	struct leia_scam_gap_cfg cfg;
	struct leia_scam_gap_obs obs[LEIA_SCAM_GAP_OBS_CAP];
	uint32_t next, n;
	//! kappa from intrinsics (0 = none).
	double kappa_given;
	//! Self-calibration sums (theta, shift): through the origin.
	double s_tt, s_td, s_dd;
	uint32_t s_n;
	//! The last accepted fit.
	bool have_fit;
	int64_t fit_gap_ns, fit_sigma_ns, fit_t_ns;
	uint32_t fit_used;
	double fit_resid_px;
	//! Counters.
	uint32_t fits, rejected_fits, motion_rejected;
};

//! A fresh estimator (a new camera open): nothing known.
void
leia_scam_gap_est_init(struct leia_scam_gap_est *e, const struct leia_scam_gap_cfg *cfg);

//! Forget the observations and the fit, keep kappa and its self-calibration (a new session of the same lenses).
void
leia_scam_gap_est_session(struct leia_scam_gap_est *e);

//! The gain from the intrinsics (band px / rad, > 0; 0 = none: self-calibrate).
void
leia_scam_gap_est_set_kappa(struct leia_scam_gap_est *e, double kappa);

/*!
 * One lens's own motion: its frames at two instants shifted by @p shift_px
 * along the estimator axis while the mapped rotation integrated to
 * @p theta_rad between them. Feeds the self-calibrated kappa.
 */
void
leia_scam_gap_est_add_motion(struct leia_scam_gap_est *e, double theta_rad, double shift_px, double weight);

//! The self-calibrated kappa (0 until it counts) and its relative sigma.
double
leia_scam_gap_est_self_kappa(const struct leia_scam_gap_est *e, double *out_rel_sigma);

/*!
 * The gain in use: the self-calibrated one once it counts, else the given one
 * (intrinsics), else 0 (no estimate possible). The self-calibrated gain is
 * preferred because it is measured with the same shift measure and the same
 * axis mapping as the slope: a scale or a sign that either gets wrong cancels
 * in slope / kappa (a band-shift measure that under-reads large shifts, or an
 * axis mapping off by a turn, would otherwise bias every gap).
 * @p out_flipped: the self-calibrated sign is the opposite of the given one.
 */
double
leia_scam_gap_est_kappa(const struct leia_scam_gap_est *e, bool *out_self, bool *out_flipped);

//! One pair observation (older than the newest by more than the window: ignored).
void
leia_scam_gap_est_add(struct leia_scam_gap_est *e, const struct leia_scam_gap_obs *o);

/*!
 * Fit the window ending at @p now_ns and report, with the acceptance
 * @p accept_ns (period / 8: a sigma above it is UNKNOWN).
 */
void
leia_scam_gap_est_update(struct leia_scam_gap_est *e, int64_t now_ns, int64_t accept_ns, struct leia_scam_gap_report *out);

//! The gap to assume for the next observation's rate span (the last fit's, else 0).
int64_t
leia_scam_gap_est_guess(const struct leia_scam_gap_est *e);

//! Short name of a state, for logs.
const char *
leia_scam_gap_state_str(enum leia_scam_gap_state s);


/*
 *
 * Axes: from the gyroscope to the image (leia_scam_axes_*).
 *
 * The device frame D is Android's sensor frame: x to the right, y up, z out
 * of the screen, in the device's natural orientation. The camera frame C of a
 * lens (the raw capture, before the driver's eye turn): x along increasing
 * column, y along increasing row (down), z along the optical axis into the
 * scene. With SENSOR_ORIENTATION theta (the clockwise turn that makes the
 * capture upright in the natural orientation) and U the upright frame:
 *
 *   back lens:  x_U = +x_D, y_U = -y_D, z_U = -z_D
 *   front lens: x_U = -x_D, y_U = -y_D, z_U = +z_D   (the capture, not a mirror)
 *   x_C = cos(theta) x_U + sin(theta) y_U
 *   y_C = -sin(theta) x_U + cos(theta) y_U
 *   z_C = z_U
 *
 * The published eye E is the capture turned clockwise by the driver's rot:
 *
 *   x_E = cos(rot) x_C - sin(rot) y_C
 *   y_E = sin(rot) x_C + cos(rot) y_C
 *   z_E = z_C
 *
 * The rotation rate seen by the lens is omega_C = M_CD omega_D (rows of M_CD:
 * x_C, y_C, z_C in device coordinates). A rotation of the camera moves the
 * image of the scene at the centre by d(column)/dt = -f omega_Cy and
 * d(row)/dt = +f omega_Cx (pinhole, small angles). The estimator's "mapped
 * rate" is defined so that kappa = +f on both axes:
 *
 *   axis x (columns): rate = -omega_Cy
 *   axis y (rows):    rate = +omega_Cx
 *
 */

//! @p out = the rows x_C, y_C, z_C in device coordinates, for a lens facing @p front with SENSOR_ORIENTATION @p theta_deg.
void
leia_scam_axes_camera_from_device(bool front, int32_t theta_deg, double out[3][3]);

//! @p out = the rows x_E, y_E, z_E in camera coordinates for the driver's clockwise eye turn @p rot_deg.
void
leia_scam_axes_eye_from_camera(uint32_t rot_deg, double out[3][3]);

//! out = a b (3x3).
void
leia_scam_axes_mul(const double a[3][3], const double b[3][3], double out[3][3]);

//! out = m v.
void
leia_scam_axes_apply(const double m[3][3], const double v[3], double out[3]);

/*!
 * The estimator axis: 0 = capture columns (x), 1 = capture rows (y): the
 * axis across the lens baseline. x when the driver turns the eyes by 90 or
 * 270 (the lenses are stacked along the capture's y axis, so the scene's
 * disparity lies along y), else y.
 */
int
leia_scam_axes_estimator_axis(uint32_t rot_deg);

//! The mapped rate on @p axis (0 = x, 1 = y) of a device-frame vector @p v_d (a rate, or an integrated rotation).
double
leia_scam_axes_image_rate(const double cam_from_dev[3][3], int axis, const double v_d[3]);

#ifdef __cplusplus
}
#endif
