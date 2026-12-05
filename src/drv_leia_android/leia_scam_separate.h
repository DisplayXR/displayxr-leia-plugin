// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Front pair on two separate capture sessions: which route a pair
 *         takes, what a failure on it means, how its two free-running streams
 *         are paired, and when the following lens's exposure is updated.
 *
 * A front pair whose logical camera does not declare CALIBRATED sensor sync
 * free-runs its two lenses. Through the logical camera the per-lens stamps
 * are not a reliable witness of that (they turn into copies of one stamp, go
 * backwards, and the HAL pairs by request whatever the lenses did). Opened as
 * two cameras of their own (the logical camera's two physical ids, one
 * capture session each), every image carries its own lens's SENSOR_TIMESTAMP,
 * and the R - L gap is MEASURED from the two streams' stamps.
 *
 * Route (leia_scam_route_pick): SEPARATE for such a pair unless the switch
 * (debug.dxr.leia.scam_front_separate=0) or an earlier failure of this open
 * says otherwise; the rear pair and a CALIBRATED pair stay on the logical
 * camera.
 *
 * Failure (leia_scam_sep_on_failure): a refusal by policy, a device taken
 * away, or our other pair still closing says nothing about the route: the
 * same route is retried as the logical route would be. Anything else while a
 * physical camera is opened or configured alone falls back to the logical
 * route for the rest of the open.
 *
 * Pairing (leia_scam_sep_follow_*): each image pairs with the other lens's
 * image nearest the gap being followed (the gap of the pairs going out now).
 * The two lenses' periods differ slightly, so that gap moves without bound;
 * once it has been past half a period by the re-lock's margin for its dwell
 * (leia_scam_relock_*, the same hysteresis as the logical route's follower),
 * the followed gap moves by one period, toward 0. A pair's own two stamps
 * are each lens's start of exposure, so its gap is always the measured one.
 *
 * Exposure (leia_scam_sep_ae_*): two sessions run AE and AWB on their own.
 * One lens (the tracking lens, whose exposure the tracker relies on) keeps
 * its own; the other follows the leader's exposure time, sensitivity and
 * colour gains from its capture results, when the follower lists the manual
 * controls. A new value goes to the follower's request only when it moved by
 * more than LEIA_SCAM_SEP_AE_REL.
 *
 * No Android, vendor SDK or runtime dependency: host-tested
 * (tests/test_scam_separate.c, Linux CI).
 *
 * @ingroup drv_leia_android
 */

#pragma once

#include "leia_stereo_camera_android_relock.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 *
 * Route.
 *
 */

enum leia_scam_route
{
	LEIA_SCAM_ROUTE_LOGICAL = 0,  //!< one session on the logical camera (both lenses as its physical streams)
	LEIA_SCAM_ROUTE_SEPARATE = 1, //!< one session per lens, each lens opened as a camera of its own
};

enum leia_scam_route_why
{
	LEIA_SCAM_ROUTE_WHY_FREE_RUNNING = 0, //!< separate: a front pair whose sync is not CALIBRATED
	LEIA_SCAM_ROUTE_WHY_REAR = 1,         //!< logical: the rear pair
	LEIA_SCAM_ROUTE_WHY_CALIBRATED = 2,   //!< logical: the pair declares CALIBRATED sync
	LEIA_SCAM_ROUTE_WHY_SWITCH_OFF = 3,   //!< logical: debug.dxr.leia.scam_front_separate=0
	LEIA_SCAM_ROUTE_WHY_NO_LENS_IDS = 4,  //!< logical: the two physical ids are not known
	LEIA_SCAM_ROUTE_WHY_FELL_BACK = 5,    //!< logical: a lens could not be used alone earlier in this open
};

struct leia_scam_route_in
{
	bool front;
	bool sync_calibrated;
	bool switch_on;     //!< debug.dxr.leia.scam_front_separate (default on)
	bool have_lens_ids; //!< both physical ids are known and differ
	bool fell_back;     //!< this open already fell back (leia_scam_sep_on_failure)
};

enum leia_scam_route
leia_scam_route_pick(const struct leia_scam_route_in *in, enum leia_scam_route_why *out_why);

//! Short text of @p why, for logs.
const char *
leia_scam_route_why_str(enum leia_scam_route_why why);

/*
 *
 * Failure on the separate route.
 *
 */

//! What went wrong while a lens was opened or configured alone (the driver maps camera statuses).
enum leia_scam_sep_fail
{
	LEIA_SCAM_SEP_FAIL_REFUSED = 0,   //!< refused by policy (background, sensor privacy): the open is retried as is
	LEIA_SCAM_SEP_FAIL_TAKEN = 1,     //!< the device was taken away / is in use by another client
	LEIA_SCAM_SEP_FAIL_OURS_BUSY = 2, //!< too many cameras while our other pair still closes (retried behind it)
	LEIA_SCAM_SEP_FAIL_TOO_MANY = 3,  //!< too many cameras with nothing of ours open: two lenses alone do not fit
	LEIA_SCAM_SEP_FAIL_CONFIG = 4,    //!< the session or the request was rejected as such
	LEIA_SCAM_SEP_FAIL_OTHER = 5,     //!< any other error
};

enum leia_scam_sep_action
{
	LEIA_SCAM_SEP_RETRY = 0,     //!< keep the separate route; the usual retry / watchdog applies
	LEIA_SCAM_SEP_FALL_BACK = 1, //!< open the logical route instead, for the rest of this open
};

enum leia_scam_sep_action
leia_scam_sep_on_failure(enum leia_scam_sep_fail f);

/*
 *
 * Pairing of two free-running streams.
 *
 */

struct leia_scam_sep_follow
{
	struct leia_scam_relock relock; //!< the gap of the pairs going out, and when it moves by a period
	bool have;                      //!< a pair went out this session: gap_ns is known
	int64_t gap_ns;                 //!< R - L the pairing aims at (the followed gap)
	int64_t last_gap_ns;            //!< R - L of the last pair that went out
	uint32_t steps;                 //!< times the followed gap moved by a period this session
	uint64_t pairs;                 //!< pairs fed this session
};

//! A new session: nothing known.
void
leia_scam_sep_follow_reset(struct leia_scam_sep_follow *f);

/*!
 * The stamp an image at @p ts (of the left lens when @p is_left) wants for a
 * partner, and how far from it a partner may be: the followed gap, half a
 * period either side (the other lens's images are a period apart, so exactly
 * one is that near). Before the first pair, or with the period unknown
 * (@p period_ns <= 0): @p ts itself, within half a period, or within
 * @p tol_unknown_ns when the period is not known.
 */
void
leia_scam_sep_follow_target(const struct leia_scam_sep_follow *f,
                            int64_t ts,
                            bool is_left,
                            int64_t period_ns,
                            int64_t tol_unknown_ns,
                            int64_t *out_target,
                            int64_t *out_tol);

/*!
 * One lens's frame period after an interval @p interval_ns between two of its
 * stamps, from @p period_ns (0 = none yet): the interval when it is the first
 * (under 200 ms) or within 1.5x either way of the period; else the period as it
 * was (a lost image is two periods, not a new period, and would let the
 * tolerance span a whole frame).
 */
int64_t
leia_scam_sep_period_update(int64_t period_ns, int64_t interval_ns);

/*!
 * A pair went out: left image at @p left_ns, right at @p right_ns (each its
 * lens's own stamp), at period @p period_ns. Returns 0, or +1 / -1 when the
 * followed gap moved by one period (the right eye's partner one frame later
 * / earlier from here).
 */
int
leia_scam_sep_follow_feed(struct leia_scam_sep_follow *f, int64_t left_ns, int64_t right_ns, int64_t period_ns);

/*
 *
 * Exposure following.
 *
 */

//! Relative change of exposure, sensitivity or a colour gain that is worth a request update.
#define LEIA_SCAM_SEP_AE_REL 0.01

//! What the leading lens's capture result says (have_* = the tag was present).
struct leia_scam_sep_ae
{
	bool have_exposure, have_iso, have_gains, have_xform;
	int64_t exposure_ns;
	int32_t iso;
	float gains[4];             //!< R, G_even, G_odd, B
	int32_t xform[18];          //!< 3x3 rationals: numerator, denominator per element
};

/*!
 * True when @p now differs from @p applied (what the follower's request
 * carries) by enough to update it: exposure or sensitivity by more than
 * LEIA_SCAM_SEP_AE_REL relative, a colour gain likewise, an element of the
 * colour transform by more than LEIA_SCAM_SEP_AE_REL absolute, or something
 * present now that was not before. Nothing present = false.
 */
bool
leia_scam_sep_ae_changed(const struct leia_scam_sep_ae *applied, const struct leia_scam_sep_ae *now);

#ifdef __cplusplus
}
#endif
