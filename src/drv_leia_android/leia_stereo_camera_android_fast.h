// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The front pair's opt-in fast sensor mode: which rate to ask, whether
 *         the camera honoured it, and which pairs the app stream gets.
 *
 * The front pair is also the head tracker's camera. Its normal session rate
 * (pick_front_fps) is what the HAL lists for the capture; a faster rate it
 * does not list can still be honoured, and the rate alone then selects a
 * faster (narrower) sensor mode. debug.dxr.leia.scam_front_fast asks for one
 * (off by default). Then:
 *
 *  - the session asks the fast rate (TEMPLATE_PREVIEW, AE target range only);
 *  - the first ~1 s of one lens's sensor stamps say whether it was honoured
 *    (leia_scam_rate_check); if not, the session is rebuilt at the normal rate;
 *  - the tracking feed takes every sensor frame, and the app stream is
 *    decimated to at most the normal rate (leia_scam_decim), so what the
 *    consumer gets does not exceed what the normal mode gives it.
 *
 * No Android, vendor SDK or runtime dependency: host-tested
 * (tests/test_stereo_camera_android_fast.c, Linux CI).
 *
 * @ingroup drv_leia_android
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * The fast rate a debug.dxr.leia.scam_front_fast value asks for: 60 or 90,
 * else 0 (off). NULL, "", "0", "off" and "auto" are off without complaint;
 * anything else that is not 60 or 90 is off and sets @p out_bad (may be NULL).
 */
int
leia_scam_fast_parse(const char *value, bool *out_bad);

/*!
 * The sensor rate a session asks for. @p fast: the parsed fast rate (0 =
 * off); @p normal: the normal rule's rate (pick_front_fps). The fast rate
 * only when it is above the normal one; else the normal one (fast mode is
 * then a no-op).
 */
int
leia_scam_fast_session_rate(int fast, int normal);

/*!
 * The decimation factor N for an app stream that must not exceed @p app_fps
 * while the sensor runs at @p sensor_fps: the smallest N with
 * sensor_fps / N <= app_fps, i.e. ceil(sensor_fps / app_fps), at least 1.
 * Both are the REQUESTED (nominal) rates. 90 over 30 = 3, 60 over 30 = 2,
 * 90 over 60 = 2 (45 per second, never above 60).
 */
uint32_t
leia_scam_decim_factor(int sensor_fps, int app_fps);

//! The app stream's decimation gate (one per session).
struct leia_scam_decim
{
	uint32_t n;      //!< 1 = every pair
	bool have;       //!< a pair was taken this session
	int64_t last_ts; //!< the sensor stamp of the last pair taken
	uint32_t since;  //!< pairs offered since the last one taken (count fallback)
};

void
leia_scam_decim_init(struct leia_scam_decim *d, uint32_t n);

/*!
 * Does the pair stamped @p ts go to the app stream? By sensor time, not by
 * count, so a lost pair does not stretch the gap: taken when at least
 * n * period - period / 2 passed since the last one taken. @p period_ns must
 * be a STABLE sensor period (leia_scam_rate_check_period_ns), never the last
 * interval between two frames: one dropped frame doubles that and would widen
 * the next gap. Without a period (<= 0) every n-th pair. A stamp that goes
 * back (a new session) is taken and restarts the gate.
 */
bool
leia_scam_decim_take(struct leia_scam_decim *d, int64_t ts, int64_t period_ns);

//! The verdict of leia_scam_rate_check.
enum leia_scam_rate_state
{
	LEIA_SCAM_RATE_OFF = 0,       //!< nothing asked (not a fast session)
	LEIA_SCAM_RATE_MEASURING,     //!< not enough stamps yet
	LEIA_SCAM_RATE_HONOURED,      //!< measured at least LEIA_SCAM_RATE_HONOUR_FRAC of the asked rate
	LEIA_SCAM_RATE_NOT_HONOURED,  //!< measured less
};

//! Stamps skipped at a session start (the first frames of a session are not paced yet).
#define LEIA_SCAM_RATE_SKIP 3
//! The stamp span the verdict needs.
#define LEIA_SCAM_RATE_WINDOW_NS (1000LL * 1000 * 1000)
//! The intervals the verdict needs at least (a stall can fill the span with few of them).
#define LEIA_SCAM_RATE_MIN_INTERVALS 20
//! The intervals kept (fixed size); the verdict is taken when it is full, whatever the span.
#define LEIA_SCAM_RATE_MAX_INTERVALS 192
//! Honoured = measured >= this fraction of the asked rate.
#define LEIA_SCAM_RATE_HONOUR_FRAC 0.9
//! A "long" interval (a stall or a dropped frame) is longer than this many medians.
#define LEIA_SCAM_RATE_LONG_FRAC 1.5

/*!
 * Measures one lens's sensor rate from its stamps, once per session.
 *
 * The verdict comes from the MEDIAN interval between consecutive stamps, not
 * from count / span: frames dropped on the way to us, or a delivery stall,
 * make a few long intervals and leave the median at the sensor's period,
 * while a camera that ignored the request runs every interval at its normal
 * period. The delivered rate (count / span), the largest interval and how
 * many intervals were long are kept for the log, so a stall stays visible.
 */
struct leia_scam_rate_check
{
	int asked; //!< 0 = off
	enum leia_scam_rate_state state;
	uint32_t skipped;
	uint32_t n; //!< stamps in the window
	int64_t first_ts, last_ts;
	uint32_t n_iv;                                  //!< intervals in iv
	int64_t iv[LEIA_SCAM_RATE_MAX_INTERVALS];       //!< consecutive stamp intervals, in order
	// Once decided:
	double rate;         //!< the sensor rate, 1e9 / median_ns
	double delivered;    //!< stamps per second over the window (count / span), for the log
	int64_t median_ns;   //!< the median interval
	int64_t max_gap_ns;  //!< the largest interval
	uint32_t long_gaps;  //!< intervals longer than LEIA_SCAM_RATE_LONG_FRAC x the median
};

//! Arm for a session that asked @p asked_fps (0 = off: the state stays OFF).
void
leia_scam_rate_check_init(struct leia_scam_rate_check *rc, int asked_fps);

/*!
 * One sensor stamp of the measured lens. Returns the state AFTER it; the
 * verdict (HONOURED / NOT_HONOURED) is returned exactly once, by the stamp
 * that decided it, and the state stays there (later calls return it but
 * @p out_decided says false). The verdict needs a span of at least
 * LEIA_SCAM_RATE_WINDOW_NS and LEIA_SCAM_RATE_MIN_INTERVALS intervals (or a
 * full interval buffer). A stamp that goes back (or repeats) restarts the
 * window.
 */
enum leia_scam_rate_state
leia_scam_rate_check_push(struct leia_scam_rate_check *rc, int64_t ts, bool *out_decided);

/*!
 * A stable sensor period for the app stream's decimation gate
 * (leia_scam_decim_take): the verified median interval once HONOURED, the
 * asked period (1e9 / asked) before the verdict or when not honoured, 0 when
 * off. Never a single interval.
 */
int64_t
leia_scam_rate_check_period_ns(const struct leia_scam_rate_check *rc);

#ifdef __cplusplus
}
#endif
