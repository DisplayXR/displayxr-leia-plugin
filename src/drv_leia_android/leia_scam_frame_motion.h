// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Per-frame motion of a delivered stereo pair: the inter-eye capture gap
 *         and the late eye's rotation over it; which lens owns the shared stamp.
 *
 * Frame motion (leia_scam_fm_*): for the pair a consumer holds, the R - L
 * capture gap of ITS two eyes (after the driver's pairing: the right eye may
 * come from a request k frames from the left eye's) and the device rotation
 * between the two eyes' capture instants, expressed in the late eye's camera
 * frame as delivered (OpenCV axes: +x towards increasing column, +y towards
 * increasing row, +z forward; after the driver's eye turn). The rotation q
 * maps a static direction seen by the late eye at its capture to the same
 * direction in the same eye's frame at the early eye's capture
 * (d_early = R(q) d_late): the late eye's body rotation from t_early to
 * t_late. It is the gyroscope's rotation over that span, re-expressed from the
 * device frame to the eye frame (leia_scam_axes_*, leia_scam_gap_est.h). It is
 * reported only when the gyroscope's samples span the whole gap, never
 * extrapolated. After a pairing of k frames the gap is only the residual
 * (|gap| <= P/2 + the re-lock's margin), so is the rotation.
 *
 * The input is per-eye capture instants, known or estimated, whatever the
 * capture architecture:
 *
 *  - MEASURED: each eye's own start of exposure (its lens's result stamp,
 *    or a session of its own with a truthful clock);
 *  - ESTIMATED: one shared stamp per request (the HAL copies it to both
 *    lenses) plus the estimate of one request's R - L gap
 *    (leia_scam_gap_est.h). The pair's gap is then gap_est + k x P whatever
 *    lens owns the shared clock (the stamps' own differences are not used:
 *    they jump where the shared stamp changes clock). WHERE the two instants
 *    sit needs the owner (leia_scam_owner_*): owner unknown, no rotation.
 *
 * A pairing whose shift sits at its bound while the gap needs more
 * (saturated, leia_scam_relock) reports nothing (UNKNOWN): the pair is not
 * one moment, and its gap is past what the consumer is told to expect.
 *
 * Stamp clock owner (leia_scam_owner_*): when a HAL reports one stamp for both
 * lenses, that stamp is one lens's start of exposure (usually the first
 * physical lens's). Which one matters to correct the other lens's stamp (the
 * tracking feed, leia_tsp_gap_offset): it is known while the per-lens stamps
 * are real (the shared image stamp equals one of them), and it can change
 * mid-session (a stamp-clock step / jump, leia_scam_cadence_*). After such an
 * event, or when it was never observed and no assumption is allowed, the
 * owner is UNKNOWN and nothing is corrected.
 *
 * No Android, vendor SDK or runtime dependency: host-tested
 * (tests/test_scam_frame_motion.c, Linux CI).
 *
 * @ingroup drv_leia_android
 */

#pragma once

#include "leia_gyro_ring.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Same values as the runtime's XRT_PLUGIN_STEREO_CAMERA_MOTION_* (the driver asserts it).
#define LEIA_SCAM_FM_GAP_MEASURED (1u << 0)
#define LEIA_SCAM_FM_GAP_ESTIMATED (1u << 1)
#define LEIA_SCAM_FM_ROTATION_VALID (1u << 2)

//! Where the gap of a pair comes from.
enum leia_scam_fm_source
{
	LEIA_SCAM_FM_NONE = 0,      //!< not known
	LEIA_SCAM_FM_MEASURED = 1,  //!< each eye's own start of exposure
	LEIA_SCAM_FM_ESTIMATED = 2, //!< a shared stamp per request + the estimated R - L gap of one request
};

struct leia_scam_fm_in
{
	enum leia_scam_fm_source source;
	int64_t eye_ns[2];   //!< MEASURED: each eye's start of exposure (left, right)
	int64_t shared_ns;   //!< ESTIMATED: the shared stamp of the LEFT eye's request
	int shift;           //!< ESTIMATED: the right eye's request is the left's + shift
	int64_t period_ns;   //!< ESTIMATED: the frame period
	int64_t est_gap_ns;  //!< ESTIMATED: R - L of one request
	int64_t est_sigma_ns;
	int owner;           //!< ESTIMATED: the lens whose start the shared stamps are (0 left, 1 right, -1 unknown)
	bool saturated;      //!< the pairing is at its bound and the gap needs more: UNKNOWN
	int64_t mid_ns;      //!< start of exposure -> the instant the rotation is taken at (exposure / 2 + skew / 2)
	int64_t slack_ns;    //!< how far past the newest gyro sample a span may end
};

struct leia_scam_fm_out
{
	uint32_t flags;    //!< LEIA_SCAM_FM_*
	int64_t gap_ns;    //!< right - left start of exposure of this pair
	int64_t sigma_ns;  //!< 0 = not known
	uint32_t late_eye; //!< 0 left, 1 right
	double q[4];       //!< x, y, z, w; identity unless ROTATION_VALID
	int64_t t_early_ns, t_late_ns; //!< the instants the rotation spans (0 = none)
};

/*!
 * The motion of one pair. @p ring may be NULL (no gyroscope: no rotation).
 * @p eye_from_dev: rows x_E, y_E, z_E in device coordinates
 * (leia_scam_axes_eye_from_camera x leia_scam_axes_camera_from_device).
 */
void
leia_scam_fm_compute(const struct leia_scam_fm_in *in,
                     const struct leia_gyro_ring *ring,
                     const double eye_from_dev[3][3],
                     struct leia_scam_fm_out *out);

/*!
 * A device-frame unit quaternion re-expressed in the frame whose rows (in
 * device coordinates) are @p frame_from_dev: the vector part rotates, the
 * scalar part stays.
 */
void
leia_scam_fm_quat_to_frame(const double q_dev[4], const double frame_from_dev[3][3], double out[4]);


/*
 *
 * Stamp clock owner.
 *
 */

enum leia_scam_owner_basis
{
	LEIA_SCAM_OWNER_UNKNOWN = 0,  //!< nothing known (or an event made it ambiguous)
	LEIA_SCAM_OWNER_OBSERVED = 1, //!< seen: the image stamp equalled that lens's own stamp
	LEIA_SCAM_OWNER_ASSUMED = 2,  //!< never seen this open: the first physical lens, until a clock event
};

struct leia_scam_owner
{
	int owner;                        //!< 0 left, 1 right, -1 unknown
	enum leia_scam_owner_basis basis;
	int assumed_eye;                  //!< the eye of the first physical lens (-1 = no assumption allowed)
	uint32_t observed_left, observed_right, events;
};

/*!
 * A fresh owner tracker (an open). @p assumed_eye: the eye whose lens the HAL
 * lists first (0 / 1), the owner assumed until something is observed; -1 =
 * assume nothing.
 */
void
leia_scam_owner_init(struct leia_scam_owner *o, int assumed_eye);

/*!
 * One request: its image stamp and its two per-lens stamps (0 = none). Real
 * stamps that differ, one equal to the image stamp: the owner is OBSERVED.
 */
void
leia_scam_owner_feed(struct leia_scam_owner *o, int64_t img_ns, int64_t left_ns, int64_t right_ns);

//! The image stamps stepped or jumped (leia_scam_cadence_*): the owner may have changed, so it is UNKNOWN until observed again.
void
leia_scam_owner_clock_event(struct leia_scam_owner *o);

//! The owner now: 0 left, 1 right, -1 unknown.
int
leia_scam_owner_get(const struct leia_scam_owner *o);

#ifdef __cplusplus
}
#endif
