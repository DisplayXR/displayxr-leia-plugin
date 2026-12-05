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
 *    a module's physical stamps (tens of microseconds). A request whose two
 *    lenses carry one shared stamp is not fed at all (leia_scam_follow_*,
 *    below): it says nothing about the gap.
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

#include "leia_stereo_camera_android_modes.h"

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
//! The shift's range when none is configured (r->max_shift 0): -1 .. +1, phase 1's.
#define LEIA_SCAM_RELOCK_MAX_SHIFT 1
/*!
 * The largest configurable bound (leia_scam_relock_set_max). Each frame of
 * bound costs one more image held per eye (the driver's pending depth).
 */
#define LEIA_SCAM_RELOCK_MAX_SHIFT_LIMIT 8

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
	int max_shift;                      //!< |shift| bound (0 = LEIA_SCAM_RELOCK_MAX_SHIFT)
	//! The gap now needs more than max_shift frames: the shift stays at the bound (the pair is not consistent).
	bool saturated;
	uint32_t saturations;               //!< times it became saturated this session
};

/*!
 * The lock decided @p shift for a session (or a session was rebuilt and its
 * lock decided again): forget everything, follow the gap from @p shift
 * (clamped to phase 1's bound, LEIA_SCAM_RELOCK_MAX_SHIFT). Reads nothing of
 * @p r: it may be uninitialised.
 */
void
leia_scam_relock_reset(struct leia_scam_relock *r, int shift);

//! The same with the bound @p max_shift (as leia_scam_relock_set_max; 0 = phase 1's).
void
leia_scam_relock_reset_within(struct leia_scam_relock *r, int shift, int max_shift);

//! The |shift| bound: 1 .. LEIA_SCAM_RELOCK_MAX_SHIFT_LIMIT (0 = LEIA_SCAM_RELOCK_MAX_SHIFT).
void
leia_scam_relock_set_max(struct leia_scam_relock *r, int max_shift);

//! The bound in force (LEIA_SCAM_RELOCK_MAX_SHIFT when none was set).
int
leia_scam_relock_max(const struct leia_scam_relock *r);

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
 * The same within -@p max_shift..+@p max_shift. @p out_saturated (may be
 * NULL): the unbounded best lies outside the bound (the answer is the bound).
 */
int
leia_scam_relock_best_shift_within(int64_t gap_ns, int64_t period_ns, int prefer, int max_shift, bool *out_saturated);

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


/*
 *
 * The session's pairing decision, start to end (leia_scam_follow_*).
 *
 * One stream request's result at a time: until the lock decided it goes to the
 * lock (leia_scam_phase_*), and the lock's choice is where the pairing starts;
 * from then on it goes to the re-lock above, so the shift is the nearest frame
 * in capture time for the whole session, with the hysteresis above. Nothing
 * assumes the gap is monotonic, settles, or stays within its start-up value:
 * it may cross 0 and keep going, in either direction, and the shift follows
 * it through -1, 0, +1 (a gap that moves past +-1.5 periods leaves the range
 * of the pending queue; the residual is then over half a period until the
 * HAL's own request pairing brings it back). That is the default;
 * cfg.follow = false is the old behaviour (decide once).
 *
 * The gap is only known from requests whose two lenses' results carry their
 * OWN start of exposure. Some HALs, on a pair whose sync type is not
 * CALIBRATED, report one stamp for both lenses (usually the shared, logical
 * one) for a whole session, or from some point in a session on: the two
 * per-lens stamps are then bit-identical while the lenses' frames still start
 * apart. A request whose two stamps are identical therefore says NOTHING about
 * the gap (cfg.copy_pin, the default): it is not a sample of 0, it is no
 * sample. Two stamps that differ, by however little, are a real sample. On a
 * pair that declares CALIBRATED sync, identical stamps are a real gap of 0.
 *
 *  - A session whose first cfg.samples stamped requests are all copies is
 *    COPY from the start: the lock decides shift 0 (pairs as the requests
 *    deliver them), the gap unknown.
 *  - A REAL session that sees LEIA_SCAM_FOLLOW_COPY_RUN copies in a row turns
 *    COPY: the shift is RELEASED to 0, not held. The last real gap is not
 *    extrapolated: its drift is not known to be steady (a lens can step its
 *    timing by several ms) and a held shift that went stale is a whole frame
 *    wrong, while 0 is the HAL's own pairing, the same as a session that was
 *    COPY from the start.
 *  - A COPY session whose stamps differ again is REAL again: the re-lock
 *    starts over from the shift in force and follows once it has a window.
 *
 * A live estimate of the gap (leia_scam_gap_est.h: from the image shift
 * between the eyes and the device's rotation, not from stamps) takes the
 * stamps' place while they are copies (cfg.use_estimate, the default;
 * debug.dxr.leia.scam_phase_gap_estimate=0 is the behaviour above). The
 * driver hands the newest estimate in before each request
 * (leia_scam_follow_set_estimate); while it is usable:
 *
 *  - a COPY session follows the estimated gap with the same re-lock,
 *    margin, dwell and hold-off (EST_FOLLOW when that starts);
 *  - a REAL session that turns COPY keeps following, from the shift in
 *    force, on the estimate instead of being released to 0;
 *  - an estimate that turns unusable (UNKNOWN: the device was still too long)
 *    while it was followed releases the shift to 0 (EST_LOST), exactly as
 *    copies without an estimate do.
 *
 * While the stamps are real the estimate is only a cross-check: a gap
 * median (full window) that differs from it by more than
 * max(3 sigma, LEIA_SCAM_FOLLOW_DISAGREE_MIN_NS) sets EST_DISAGREE (the
 * driver logs it, throttled). Stamps always win while they are real.
 *
 */

//! What the per-lens stamps of a session are, now.
enum leia_scam_stamp_kind
{
	LEIA_SCAM_STAMPS_PENDING = 0, //!< the lock has not decided yet (or the HAL gives no per-lens stamps)
	LEIA_SCAM_STAMPS_REAL = 1,    //!< the lenses' own start-of-exposure stamps: the gap is measured
	LEIA_SCAM_STAMPS_COPY = 2,    //!< one stamp copied to both lenses, sync not CALIBRATED: the gap is unknown
	LEIA_SCAM_STAMPS_SYNCED = 3,  //!< identical stamps on a pair that declares CALIBRATED sync: the gap is 0
};

//! Identical-stamp requests in a row that turn a REAL session COPY (0.5 s at 30 fps).
#define LEIA_SCAM_FOLLOW_COPY_RUN 15u
//! The cross-check flags a real-stamp gap this far from the estimate at least.
#define LEIA_SCAM_FOLLOW_DISAGREE_MIN_NS (2000LL * 1000)

struct leia_scam_follow_cfg
{
	bool follow;          //!< keep following the gap after the lock decided (debug.dxr.leia.scam_phase_relock)
	bool copy_pin;        //!< identical stamps are no sample (debug.dxr.leia.scam_phase_copy_pin; off: a gap of 0)
	bool sync_calibrated; //!< the logical camera declares CALIBRATED sensor sync
	bool use_estimate;    //!< follow the live estimate while the stamps are copies (debug.dxr.leia.scam_phase_gap_estimate)
	//! |shift| bound in frames (debug.dxr.leia.scam_phase_max_shift; 0 = 1, phase 1's range).
	int max_shift;
};

//! leia_scam_follow_feed() result bits.
#define LEIA_SCAM_FOLLOW_DECIDED (1u << 0)       //!< the lock decided on this request (l->state is no longer MEASURING)
#define LEIA_SCAM_FOLLOW_SHIFT_CHANGED (1u << 1) //!< the shift moved (f->old_shift: from what)
#define LEIA_SCAM_FOLLOW_TO_COPY (1u << 2)       //!< the stamps are COPY now (from the start with DECIDED, else mid-session)
#define LEIA_SCAM_FOLLOW_TO_REAL (1u << 3)       //!< the stamps were COPY and differ again: followed again
#define LEIA_SCAM_FOLLOW_EST_FOLLOW (1u << 4)    //!< copies: the shift follows the estimated gap from here
#define LEIA_SCAM_FOLLOW_EST_LOST (1u << 5)      //!< the followed estimate turned unusable: released to the request
#define LEIA_SCAM_FOLLOW_EST_DISAGREE (1u << 6)  //!< real stamps: their gap and the estimate's disagree (f->disagree_ns)
#define LEIA_SCAM_FOLLOW_SATURATED (1u << 7)      //!< the gap now needs more than max_shift frames (f->relock.saturated)
#define LEIA_SCAM_FOLLOW_UNSATURATED (1u << 8)    //!< it fits within the bound again

struct leia_scam_follow
{
	struct leia_scam_follow_cfg cfg;
	struct leia_scam_relock relock;
	enum leia_scam_stamp_kind kind;
	bool copy_of_logical; //!< the last identical pair of stamps also equalled the logical stamp
	uint32_t copy_run;    //!< identical-stamp requests in a row
	uint32_t copies;      //!< identical-stamp requests this session
	uint32_t to_copy;     //!< REAL -> COPY transitions this session (the start not counted)
	uint32_t to_real;     //!< COPY -> REAL transitions this session
	int64_t last_real_gap_ns; //!< the re-lock's gap when the stamps last turned COPY (log only)
	int old_shift;        //!< with LEIA_SCAM_FOLLOW_SHIFT_CHANGED: the shift before
	//! The newest estimate the driver handed in (leia_scam_follow_set_estimate).
	bool est_usable;
	int64_t est_gap_ns, est_sigma_ns;
	//! COPY and the re-lock follows the estimate.
	bool estimating;
	uint32_t est_samples;  //!< requests fed with the estimate this session
	uint32_t est_follows, est_losses, est_disagrees; //!< this session
	int64_t disagree_ns;   //!< with EST_DISAGREE: real-stamp gap - estimate
	bool sat_reported;     //!< the saturation last reported (SATURATED / UNSATURATED)
};

//! A fresh follower (an open): nothing known.
void
leia_scam_follow_init(struct leia_scam_follow *f, const struct leia_scam_follow_cfg *cfg);

//! A new capture session (its lock starts over, leia_scam_phase_init / _restart): forget the old one.
void
leia_scam_follow_session(struct leia_scam_follow *f);

/*!
 * One stream request's result. @p have_stamps: both lenses' results carry a
 * SENSOR_TIMESTAMP (@p left_ns, @p right_ns, BOOTTIME); @p logical_ns is the
 * logical result's (the image stamp; 0 = none). @p period_ns: the frame period
 * now (<= 0 = unknown). Drives @p l while it measures and the re-lock after;
 * on a change l->shift / l->residual_ns / l->state follow it, as the lock's
 * own decision would have set them. Returns LEIA_SCAM_FOLLOW_* bits.
 */
uint32_t
leia_scam_follow_feed(struct leia_scam_follow *f,
                      struct leia_scam_phase_lock *l,
                      bool have_stamps,
                      int64_t logical_ns,
                      int64_t left_ns,
                      int64_t right_ns,
                      int64_t period_ns);

/*!
 * The newest estimate of one request's R - L gap: @p usable (the estimator
 * says VALID or HELD within its acceptance), @p gap_ns, @p sigma_ns. Kept
 * until replaced; a new session forgets it.
 */
void
leia_scam_follow_set_estimate(struct leia_scam_follow *f, bool usable, int64_t gap_ns, int64_t sigma_ns);

//! True when the re-lock is following this session's gap now (on, the lock decided, the stamps real, or copies with a usable estimate).
bool
leia_scam_follow_active(const struct leia_scam_follow *f, const struct leia_scam_phase_lock *l);

//! Short name of a stamp kind, for logs.
const char *
leia_scam_stamp_kind_str(enum leia_scam_stamp_kind k);

/*
 *
 * Image-stamp cadence (leia_scam_cadence_*): a stamp that moved to another
 * clock. The image stamps of a stream are periodic. When the HAL takes the
 * shared stamp from the other lens, mid-session, the stamps move by up to the
 * lenses' gap: one interval off the period by d (the stamps stay moved: a
 * STEP of d), or two in a row off by d and -d (one stamp, or a short run,
 * taken from the other lens: PAIRED, as 5 / 61 ms at a 33 ms period). Either
 * is evidence about the stamps, not the lenses. A dropped frame (an interval
 * of 2, 3 ... periods) is neither. Log only: the pairing does not use it.
 *
 */

enum leia_scam_cadence_event
{
	LEIA_SCAM_CADENCE_NONE = 0,
	LEIA_SCAM_CADENCE_STEP = 1,   //!< the stamps moved by out_offset and stayed there
	LEIA_SCAM_CADENCE_PAIRED = 2, //!< an interval off by out_offset, the next off by about -out_offset
};

struct leia_scam_cadence
{
	int64_t last_ns;    //!< the last stamp (0 = none)
	bool pending;       //!< the last interval was off the period (not a drop)
	int64_t pending_dev_ns; //!< by how much (interval - period)
	int64_t pending_interval_ns;
	uint32_t steps, paired; //!< this session
	int64_t last_offset_ns; //!< the last event's offset
	int64_t last_intervals_ns[2]; //!< the last event's two intervals (the second 0 for a STEP)
};

//! A new session: forget the stamps.
void
leia_scam_cadence_reset(struct leia_scam_cadence *c);

//! max(@p period_ns / 8, 1 ms): how far off the period an interval may be and still be regular.
int64_t
leia_scam_cadence_tolerance_ns(int64_t period_ns);

/*!
 * One stream request's image stamp @p ts_ns (in order; a repeated or older one
 * is ignored), at frame period @p period_ns (<= 0: unknown, the stamp is only
 * remembered). Returns the event the stamp completes; @p out_offset_ns (may be
 * NULL) gets its offset.
 */
enum leia_scam_cadence_event
leia_scam_cadence_feed(struct leia_scam_cadence *c, int64_t ts_ns, int64_t period_ns, int64_t *out_offset_ns);

#ifdef __cplusplus
}
#endif
