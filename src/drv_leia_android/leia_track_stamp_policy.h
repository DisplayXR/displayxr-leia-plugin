// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  How a fed tracking frame gets its stamp when the tracking lens's
 *         capture result is not there yet: wait for it, or estimate.
 *
 * A fed frame carries the lens's PHYSICAL capture-result stamp. The result is
 * paired to the image by the image stamp and may come after it. When results
 * have proved late, the feeder can stamp a frame at once with
 * image stamp - the last known (image - physical) offset. That estimate is
 * only as good as the offset is constant: it is used only while the offset
 * has been STABLE (it changed by no more than LEIA_TSP_MOVE_NS over the last
 * LEIA_TSP_WINDOW_NS, on at least LEIA_TSP_MIN_SAMPLES results). While it is
 * moving, or not yet proven stable, the feeder waits for the result itself,
 * within its usual bound.
 *
 * No Android, CNSDK or runtime dependency: host-tested
 * (tests/test_track_stamp_policy.c, Linux CI).
 *
 * @ingroup drv_leia_android
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! The offset is looked at over this long.
#define LEIA_TSP_WINDOW_NS (1000LL * 1000 * 1000)
//! A spread (max - min) above this within the window = the offset is moving.
#define LEIA_TSP_MOVE_NS (500LL * 1000)
//! Fewer results than this within the window: stability is not proven.
#define LEIA_TSP_MIN_SAMPLES 8
//! Results remembered (over one second at 60 fps).
#define LEIA_TSP_RING 96

enum leia_tsp_offset_state
{
	LEIA_TSP_OFFSET_UNPROVEN = 0, //!< too few results within the window
	LEIA_TSP_OFFSET_STABLE,       //!< spread within LEIA_TSP_MOVE_NS
	LEIA_TSP_OFFSET_MOVING,       //!< spread above it
};

//! The (image - physical) offsets of the newest results, with when each came.
struct leia_tsp_drift
{
	struct
	{
		int64_t t_ns, off_ns;
	} s[LEIA_TSP_RING];
	uint32_t next, n;
};

//! Forget everything (a new camera session).
void
leia_tsp_reset(struct leia_tsp_drift *d);

//! One result: its offset @p off_ns, seen at @p t_ns (any monotonic clock).
void
leia_tsp_push(struct leia_tsp_drift *d, int64_t t_ns, int64_t off_ns);

//! The offset over the LEIA_TSP_WINDOW_NS before @p now_ns. @p out_spread_ns (may be NULL): max - min there, 0 = none.
enum leia_tsp_offset_state
leia_tsp_state(const struct leia_tsp_drift *d, int64_t now_ns, int64_t *out_spread_ns);

//! How one frame got its stamp. The values are the recorder's E-row column: keep them.
enum leia_tsp_path
{
	LEIA_TSP_PATH_PHYSICAL = 0,     //!< the result was there when the frame arrived: its own stamp
	LEIA_TSP_PATH_HELD = 1,         //!< held for the result (the usual wait), got it: its own stamp
	LEIA_TSP_PATH_ESTIMATED = 2,    //!< not waited for (results late, offset stable): image stamp - last offset
	LEIA_TSP_PATH_WAITED_DRIFT = 3, //!< results late but the offset moving / unproven: waited, got it: its own stamp
	LEIA_TSP_PATH_TIMEOUT = 4,      //!< a wait of either kind ran out: image stamp - last offset
	LEIA_TSP_PATH_IMAGE = 5,        //!< no result and no offset (or image stamps asked for): the image stamp
	LEIA_TSP_PATH_DROPPED = 6,      //!< no result and no offset at the start of a session: not fed
	//! The per-lens stamps are copies of the other lens's start: its stamp + the estimated R - L gap (leia_tsp_gap_offset).
	LEIA_TSP_PATH_GAP_CORRECTED = 7,
	LEIA_TSP_PATH_COUNT
};

/*!
 * The result of a frame is not there. Wait for it?
 *
 * @param late_regime  results have proved too late to wait for as a rule
 * @param have_offset  an (image - physical) offset of this session is known
 * @param offset       leia_tsp_state() now
 * @param out_for_drift set when the wait is only because the offset is not stable
 */
bool
leia_tsp_should_wait(bool late_regime, bool have_offset, enum leia_tsp_offset_state offset, bool *out_for_drift);

/*!
 * The path of a frame, from what happened to it.
 *
 * @param got_result  the result's own stamp is in hand
 * @param waited      the feeder waited for it (leia_tsp_should_wait said so and the bound was not already past)
 * @param for_drift   leia_tsp_should_wait's out_for_drift
 * @param have_offset as above, for a frame without its result
 * @param dropped     the frame was not fed
 */
enum leia_tsp_path
leia_tsp_path_of(bool got_result, bool waited, bool for_drift, bool have_offset, bool dropped);

//! Short name of a path, for logs.
const char *
leia_tsp_path_str(enum leia_tsp_path p);

/*
 * A copied stamp (the HAL reports one stamp for both lenses of a pair that
 * does not declare calibrated sync): the tracking lens's "own" stamp is then
 * the stamp of the lens that owns the shared clock (leia_scam_owner_*), wrong
 * by the R - L gap when the tracking lens is the other one. With a usable
 * estimate of the gap (leia_scam_gap_est.h) it is corrected:
 *
 *   tracking right, owner left:   stamp + gap   (the right lens starts gap after the left)
 *   tracking left,  owner right:  stamp - gap
 *   tracking lens = owner:        stamp         (already its own start)
 *
 * Owner unknown, or no usable estimate: not corrected (UNKNOWN; the driver
 * counts it and logs, throttled). Never a guess in the other direction.
 */
enum leia_tsp_gap_verdict
{
	LEIA_TSP_GAP_REAL = 0,    //!< the stamps are not copies: nothing to do
	LEIA_TSP_GAP_OWN = 1,     //!< copies, and the tracking lens owns the shared clock: its stamp is right
	LEIA_TSP_GAP_CORRECT = 2, //!< copies: add *out_offset_ns
	LEIA_TSP_GAP_UNKNOWN = 3, //!< copies, and the owner or the gap is not known: left as it is
};

/*!
 * @param copies        the session's per-lens stamps are copies now
 * @param tracking_eye  the tracking lens's eye (0 left, 1 right)
 * @param owner         the shared clock's owner (0 left, 1 right, -1 unknown)
 * @param est_usable    a usable estimate of the R - L gap exists
 * @param gap_rl_ns     that estimate (right minus left start of one request)
 */
enum leia_tsp_gap_verdict
leia_tsp_gap_offset(bool copies, int tracking_eye, int owner, bool est_usable, int64_t gap_rl_ns, int64_t *out_offset_ns);

#ifdef __cplusplus
}
#endif
