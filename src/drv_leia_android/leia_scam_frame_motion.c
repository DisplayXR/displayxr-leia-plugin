// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Per-frame motion of a delivered stereo pair; the stamp clock owner.
 * @ingroup drv_leia_android
 */

#include "leia_scam_frame_motion.h"

#include <math.h>
#include <string.h>

void
leia_scam_fm_quat_to_frame(const double q_dev[4], const double frame_from_dev[3][3], double out[4])
{
	double v[3];
	for (int i = 0; i < 3; i++) {
		v[i] = frame_from_dev[i][0] * q_dev[0] + frame_from_dev[i][1] * q_dev[1] + frame_from_dev[i][2] * q_dev[2];
	}
	out[0] = v[0];
	out[1] = v[1];
	out[2] = v[2];
	out[3] = q_dev[3];
}

void
leia_scam_fm_compute(const struct leia_scam_fm_in *in,
                     const struct leia_gyro_ring *ring,
                     const double eye_from_dev[3][3],
                     struct leia_scam_fm_out *out)
{
	memset(out, 0, sizeof(*out));
	out->q[3] = 1.0;
	if (in->saturated) {
		return;
	}
	int64_t t_l = 0, t_r = 0;
	bool placed = true;
	switch (in->source) {
	case LEIA_SCAM_FM_MEASURED:
		if (in->eye_ns[0] == 0 || in->eye_ns[1] == 0) {
			return;
		}
		t_l = in->eye_ns[0];
		t_r = in->eye_ns[1];
		out->gap_ns = t_r - t_l;
		out->flags = LEIA_SCAM_FM_GAP_MEASURED;
		break;
	case LEIA_SCAM_FM_ESTIMATED: {
		if (in->period_ns <= 0) {
			return;
		}
		// Left = request m, right = request m + k: t_R(m + k) - t_L(m) =
		// [t_R(m + k) - t_L(m + k)] + [t_L(m + k) - t_L(m)] = gap + k P.
		out->gap_ns = in->est_gap_ns + (int64_t)in->shift * in->period_ns;
		out->flags = LEIA_SCAM_FM_GAP_ESTIMATED;
		out->sigma_ns = in->est_sigma_ns > 0 ? in->est_sigma_ns : 0;
		if (in->owner == 0) {
			t_l = in->shared_ns;
		} else if (in->owner == 1) {
			t_l = in->shared_ns - in->est_gap_ns; // the shared stamp is the right lens's start of request m
		} else {
			placed = false;
		}
		t_r = t_l + out->gap_ns;
		break;
	}
	default: return;
	}
	out->late_eye = out->gap_ns > 0 ? 1u : 0u;
	if (ring == NULL || !placed) {
		return; // no gyroscope, or the instants cannot be placed: no rotation
	}
	const int64_t te = (out->late_eye == 1 ? t_l : t_r) + in->mid_ns;
	const int64_t tl = (out->late_eye == 1 ? t_r : t_l) + in->mid_ns;
	double qd[4];
	if (!leia_gyro_ring_rotation(ring, te, tl, in->slack_ns, qd)) {
		return; // the samples do not span the gap: no rotation, never extrapolated
	}
	leia_scam_fm_quat_to_frame(qd, eye_from_dev, out->q);
	out->flags |= LEIA_SCAM_FM_ROTATION_VALID;
	out->t_early_ns = te;
	out->t_late_ns = tl;
}

void
leia_scam_owner_init(struct leia_scam_owner *o, int assumed_eye)
{
	memset(o, 0, sizeof(*o));
	o->assumed_eye = assumed_eye == 0 || assumed_eye == 1 ? assumed_eye : -1;
	o->owner = o->assumed_eye;
	o->basis = o->owner >= 0 ? LEIA_SCAM_OWNER_ASSUMED : LEIA_SCAM_OWNER_UNKNOWN;
}

void
leia_scam_owner_feed(struct leia_scam_owner *o, int64_t img_ns, int64_t left_ns, int64_t right_ns)
{
	if (left_ns == 0 || right_ns == 0 || left_ns == right_ns || img_ns == 0) {
		return; // copies (or nothing): they say nothing about whose clock it is
	}
	if (img_ns == left_ns) {
		o->owner = 0;
		o->basis = LEIA_SCAM_OWNER_OBSERVED;
		o->observed_left++;
	} else if (img_ns == right_ns) {
		o->owner = 1;
		o->basis = LEIA_SCAM_OWNER_OBSERVED;
		o->observed_right++;
	}
}

void
leia_scam_owner_clock_event(struct leia_scam_owner *o)
{
	o->events++;
	o->owner = -1;
	o->basis = LEIA_SCAM_OWNER_UNKNOWN;
	o->assumed_eye = -1; // no assumption after evidence that the clock moves
}

int
leia_scam_owner_get(const struct leia_scam_owner *o)
{
	return o->owner;
}
