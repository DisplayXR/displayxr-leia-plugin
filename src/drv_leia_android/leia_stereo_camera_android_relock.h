// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Lens phase re-lock: keep choosing the pairing shift after the lock decided.
 *
 * The lens-phase lock (leia_scam_phase_*, in _modes.h) measures the R - L gap G
 * of the two lenses' physical start of exposure over the first pairs of a
 * session and picks, once, the shift n (-1, 0, +1 frame of period P) that
 * makes the residual G + n P smallest. On some modules the gap does not stay
 * where it was measured: it slews by a fraction of a millisecond per second
 * for tens of seconds (for instance from about -25 ms to 0, then stays), so a
 * shift chosen at the start ends up a whole frame wrong.
 *
 * This is the decision that follows the gap afterwards: every stream request's
 * gap goes in, the median of the last LEIA_SCAM_RELOCK_WINDOW of them is the
 * gap now, and the shift moves to the one with the smallest residual, with
 * hysteresis so it cannot flap while the gap sits near half a period:
 *
 *  - margin: the other shift must be better than the one in force by at least
 *    max(P / 8, 1 ms). Two neighbouring shifts' residuals differ by 2 x the
 *    distance of the gap from their midpoint, so the switch happens P / 16
 *    past half a period (2.1 ms at 30 fps, 1.0 ms at 60, 0.7 ms at 90; the
 *    1 ms floor only binds above 125 fps). That is well above the scatter of
 *    a module's physical stamps (tens of microseconds), and the median absorbs
 *    the odd request whose two lenses carry one shared stamp (a gap of
 *    exactly 0) as long as they are fewer than half the window.
 *  - dwell: the other shift must stay better by that margin for
 *    LEIA_SCAM_RELOCK_DWELL_NS (1 s, 30 to 90 consecutive requests) of sensor
 *    time. At the slew seen (about 0.3 ms/s) that delays a due switch by about
 *    0.3 ms of residual; noise would have to hold the median past the margin
 *    for a whole second.
 *  - hold-off: after a switch, no other one for LEIA_SCAM_RELOCK_HOLDOFF_NS
 *    (5 s). A slewing gap needs one switch per half period of slew (about a
 *    minute at 0.3 ms/s and 30 fps), so this never delays a real one, and it
 *    bounds a pathological source to one switch per 5 s.
 *
 * The shift stays within -1..+1, as the lock's own: the pairing keeps two
 * pending images per eye, so a partner more than one frame away is never
 * still there to be picked.
 *
 * No Android, vendor SDK or runtime dependency: host-tested
 * (tests/test_stereo_camera_android_relock.c, Linux CI).
 *
 * @ingroup drv_leia_android
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Requests whose gap median is "the gap now" (0.5 s at 30 fps, 0.17 s at 90).
#define LEIA_SCAM_RELOCK_WINDOW 15u
//! How long the other shift must stay better by the margin before it is taken.
#define LEIA_SCAM_RELOCK_DWELL_NS (1000LL * 1000 * 1000)
//! No second switch within this long of one.
#define LEIA_SCAM_RELOCK_HOLDOFF_NS (5000LL * 1000 * 1000)
//! The margin's floor.
#define LEIA_SCAM_RELOCK_MARGIN_MIN_NS (1000LL * 1000)
//! The shift's range: -LEIA_SCAM_RELOCK_MAX_SHIFT .. +LEIA_SCAM_RELOCK_MAX_SHIFT.
#define LEIA_SCAM_RELOCK_MAX_SHIFT 1

//! Shift changes logged per camera open before the log is rate-limited.
#define LEIA_SCAM_RELOCK_LOG_FREE 4u
//! Past those: at most one WARN per this long (it carries the changes it stood for).
#define LEIA_SCAM_RELOCK_LOG_INTERVAL_NS (60000LL * 1000 * 1000)

struct leia_scam_relock
{
	int64_t g[LEIA_SCAM_RELOCK_WINDOW]; //!< the last gaps (ring)
	uint32_t n;                         //!< gaps held (<= LEIA_SCAM_RELOCK_WINDOW)
	uint32_t next;                      //!< ring write index
	int shift;                          //!< the shift in force
	int candidate;                      //!< the shift that has been better by the margin (== shift: none)
	int64_t candidate_since_ns;         //!< since when (sample time)
	bool switched;                      //!< a switch happened this session
	int64_t last_switch_ns;             //!< when (sample time)
	uint32_t switches;                  //!< switches this session
	int64_t gap_ns;                     //!< the gap now (window median; 0 until the first sample)
	int64_t residual_ns;                //!< gap_ns + shift x period, at the last sample
	int64_t period_ns;                  //!< the period at the last sample
};

/*!
 * The lock decided @p shift for a session (or a session was rebuilt and its
 * lock decided again): forget everything, follow the gap from @p shift.
 */
void
leia_scam_relock_reset(struct leia_scam_relock *r, int shift);

//! max(@p period_ns / 8, LEIA_SCAM_RELOCK_MARGIN_MIN_NS).
int64_t
leia_scam_relock_margin_ns(int64_t period_ns);

/*!
 * The shift in -LEIA_SCAM_RELOCK_MAX_SHIFT..+LEIA_SCAM_RELOCK_MAX_SHIFT with
 * the smallest |gap + shift x period|; on a tie, @p prefer when it is one of
 * the tied, else the smaller |shift|.
 */
int
leia_scam_relock_best_shift(int64_t gap_ns, int64_t period_ns, int prefer);

/*!
 * One stream request's R - L physical gap @p gap_ns at sample time @p t_ns
 * (its left lens's sensor stamp; only differences are used), at frame period
 * @p period_ns (<= 0: unknown, the sample is ignored). Returns true when the
 * shift changed; then @p out_old (may be NULL) gets the previous one, and
 * r->shift / r->gap_ns / r->residual_ns describe the new pairing.
 */
bool
leia_scam_relock_feed(struct leia_scam_relock *r, int64_t t_ns, int64_t gap_ns, int64_t period_ns, int *out_old);

//! The WARN rate limit of shift changes, per camera open (not per session).
struct leia_scam_relock_log
{
	uint32_t changes;     //!< changes so far
	uint32_t unlogged;    //!< changes since the last WARN, not logged
	bool logged_any;
	int64_t last_warn_ns; //!< when the last WARN went out
};

/*!
 * A shift change happened at @p now_ns: true when it gets its WARN. Then
 * @p out_unlogged (may be NULL) gets how many changes since the previous WARN
 * went without one.
 */
bool
leia_scam_relock_log_due(struct leia_scam_relock_log *g, int64_t now_ns, uint32_t *out_unlogged);

#ifdef __cplusplus
}
#endif
