// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Rate accounting for the in-app tracking feed (the stereo camera's
 *         640x480 frames handed to the CNSDK shared-camera sink).
 *
 * The feeder thread hands every frame to CNSDK synchronously, and the CNSDK
 * engine runs detection on the CALLER's thread. Its idle throttle (engine
 * FrameThrottle: active 5 s after start once no face was seen for 2 s) does
 * not drop a frame quietly: it sleeps the caller 500 ms. So the rate the sink
 * actually receives is decided by the engine, not by the camera, and the only
 * honest place to see it is the feed call itself. This module turns the feed
 * calls into one periodic report: frames captured/s, fed/s, the longest call
 * and the longest gap between calls, and how many calls looked like the
 * engine's 500 ms throttle sleep.
 *
 * It also says how OLD a frame is when its sink call starts (now - the stamp
 * passed: p50 / p95 / max from a fixed 1 ms histogram, and the same for the
 * frames that carry their own capture result's stamp), how many frames were
 * counted as fed although no sink took them (the sink calls return nothing:
 * "no active sink" and "not handed over at all" are all this side can know),
 * and how many stamps were not after the one before.
 *
 * No Android, CNSDK or runtime dependency: host-tested
 * (tests/test_tracking_feed_stats.c, Linux CI).
 *
 * @ingroup drv_leia_android
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! A feed call at least this long is counted as an engine stall (the CNSDK
//! idle throttle sleeps 500 ms; detection itself is tens of ms).
#define LEIA_TFS_STALL_NS (400LL * 1000 * 1000)

//! Report period.
#define LEIA_TFS_PERIOD_NS (10000LL * 1000 * 1000)

//! Ages are counted in 1 ms bins; the last bin takes everything from there up.
#define LEIA_TFS_AGE_BINS 256

struct leia_tfs_age
{
	uint32_t bin[LEIA_TFS_AGE_BINS];
	uint32_t n;
	int64_t max_ns;
};

struct leia_tfs
{
	int64_t window_ns;  //!< start of the current window (0 = not started)
	uint64_t fed;       //!< feed calls finished in the window
	uint64_t stalls;    //!< of which >= LEIA_TFS_STALL_NS
	int64_t busy_ns;    //!< summed call time in the window
	int64_t max_call_ns;
	int64_t max_gap_ns; //!< longest start-to-start gap between calls
	int64_t last_start_ns;
	struct leia_tfs_age age;     //!< every frame a sink took
	struct leia_tfs_age age_own; //!< of which stamped with their own capture result
	uint64_t not_handed;         //!< counted in @ref fed, taken by no sink
	uint64_t stamp_back;         //!< stamps not after the previous one handed over
	int64_t last_stamp_ns;       //!< 0 = none yet
	//! Totals seen at the last report (the counters passed in are cumulative).
	uint64_t captured_at, faces_at, polls_at;
};

struct leia_tfs_report
{
	double seconds;
	double captured_per_s; //!< frames the capture callback produced
	double fed_per_s;      //!< frames the sink received
	double faces_per_s;    //!< face polls that returned a face
	double polls_per_s;    //!< face polls
	double avg_call_ms, max_call_ms, max_gap_ms;
	uint64_t stalls;
	//! Age at the start of the sink call (1 ms resolution, bin centre; 0 with no frame).
	double age_p50_ms, age_p95_ms, age_max_ms;
	double own_p50_ms, own_max_ms;
	uint32_t age_n, own_n;
	uint64_t not_handed, stamp_back;
};

//! Start (or restart) the accounting at @p now_ns.
void
leia_tfs_init(struct leia_tfs *s, int64_t now_ns);

//! One feed call, from @p start_ns to @p end_ns (monotonic).
void
leia_tfs_on_feed(struct leia_tfs *s, int64_t start_ns, int64_t end_ns);

/*!
 * The same call seen from the frame: it went in with @p stamp_ns and the call
 * started at @p now_ns (the stamp's clock). @p own_stamp: the stamp is the
 * frame's own capture result's, not an estimate or the image's. @p handed
 * false = no sink took the frame (then only that is counted).
 */
void
leia_tfs_on_handover(struct leia_tfs *s, int64_t stamp_ns, int64_t now_ns, bool own_stamp, bool handed);

/*!
 * True once per LEIA_TFS_PERIOD_NS: fills @p out for the window that just
 * ended and starts the next one. The three totals are cumulative counters
 * owned by the caller (frames captured, face polls with a face, face polls).
 */
bool
leia_tfs_report_due(struct leia_tfs *s,
                    int64_t now_ns,
                    uint64_t captured_total,
                    uint64_t faces_total,
                    uint64_t polls_total,
                    struct leia_tfs_report *out);

#ifdef __cplusplus
}
#endif
