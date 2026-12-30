// Copyright 2026, Leia Inc / DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Weave prediction horizon from the runtime's timing feed (Linux).
 *
 * The runtime tells the VK display processor two things about timing:
 *
 *  - `set_predicted_scanout` (#206): the FORWARD horizon of THIS weave, from
 *    the vsync-locked vblank grid -- exact, fed RAW (no EMA, no deadband);
 *  - `set_frame_timing`: the MEASURED weave->scanout residual of the last
 *    completed frame plus the refresh period -- retrospective, smoothed.
 *
 * Until this header the Linux DP had neither slot, so the SR weaver predicted
 * eyes to its own default horizon whatever the compositor measured. The pick
 * below is the Windows VK arm's (drv_leia/leia_sr.cpp, leiasr_weave), minus
 * the frame-interval heuristic: on Linux a path the runtime never measures
 * keeps the SDK's own default exactly as before, instead of gaining a new
 * guess.
 *
 *  - forward fresh (< 100 ms old)  -> forward, raw, clamped;
 *  - else measured fresh (< 250 ms) -> EMA of measured, clamped, deadbanded
 *    (a setLatency push only on a >= 250 us change);
 *  - else nothing: the weaver keeps whatever it was last told (sticky).
 *
 * How the horizon reaches the SDK -- a duration (srWeaverSetLatency) or an
 * instant (srWeaverSetTargetTime(srGetTimeUs() + horizon)) -- is the backend's
 * business (leiasr_lnx_set_weave_horizon_us). The clock-gate classification
 * for the instant path lives here too because it is pure arithmetic.
 *
 * Times are CLOCK_MONOTONIC nanoseconds supplied by the caller.
 *
 * @ingroup drv_leia_linux
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LEIA_WEAVE_HORIZON_FORWARD_FRESH_NS (100ull * 1000000ull)
#define LEIA_WEAVE_HORIZON_MEASURED_FRESH_NS (250ull * 1000000ull)
#define LEIA_WEAVE_HORIZON_MIN_US 5000ull
#define LEIA_WEAVE_HORIZON_MAX_US 60000ull
#define LEIA_WEAVE_HORIZON_DEADBAND_US 250ull
#define LEIA_WEAVE_HORIZON_EMA_ALPHA 0.15

/*!
 * Ceiling for an absolute target's horizon, applied by us before the SDK
 * sees it (SR 1584 defect 2 is about the SDK's own bounds handling). Same
 * value as the Windows LEIA_SR_TARGET_MAX_HORIZON_US.
 */
#define LEIA_WEAVE_TARGET_MAX_HORIZON_US 150000ull

enum leia_weave_horizon_source
{
	LEIA_WEAVE_HORIZON_NONE = 0,     //!< no fresh feed: push nothing
	LEIA_WEAVE_HORIZON_FORWARD = 1,  //!< #206 forward grid prediction
	LEIA_WEAVE_HORIZON_MEASURED = 2, //!< retrospective measured residual
};

struct leia_weave_horizon
{
	uint64_t forward_us;       //!< last set_predicted_scanout, us (0 = unknown)
	uint64_t forward_seen_ns;  //!< when it arrived
	uint64_t measured_us;      //!< last set_frame_timing residual, us (0 = unknown)
	uint64_t measured_seen_ns; //!< when it arrived
	uint64_t period_us;        //!< last set_frame_timing refresh period, us (0 = unknown)
	double measured_ema_us;    //!< smoothed measured residual (0 = not started)
	uint64_t last_latency_us;  //!< last value a DURATION push carried (deadband reference)
};

//! set_predicted_scanout: a forward horizon for the next weave (0 = no trusted grid).
static inline void
leia_weave_horizon_set_forward(struct leia_weave_horizon *h, uint64_t predicted_ns, uint64_t now_ns)
{
	h->forward_us = predicted_ns / 1000;
	if (predicted_ns > 0) {
		h->forward_seen_ns = now_ns;
	}
}

//! set_frame_timing: the measured residual of the last completed frame + refresh period.
static inline void
leia_weave_horizon_set_measured(struct leia_weave_horizon *h,
                                uint64_t weave_to_scanout_ns,
                                uint64_t frame_period_ns,
                                uint64_t now_ns)
{
	h->measured_us = weave_to_scanout_ns / 1000;
	if (weave_to_scanout_ns > 0) {
		h->measured_seen_ns = now_ns;
	}
	if (frame_period_ns > 0) {
		h->period_us = frame_period_ns / 1000;
	}
}

static inline uint64_t
leia_weave_horizon_clamp(uint64_t us)
{
	if (us < LEIA_WEAVE_HORIZON_MIN_US) {
		return LEIA_WEAVE_HORIZON_MIN_US;
	}
	if (us > LEIA_WEAVE_HORIZON_MAX_US) {
		return LEIA_WEAVE_HORIZON_MAX_US;
	}
	return us;
}

/*!
 * Pick this weave's horizon. Call once per weave, right before it.
 *
 * @param[out] out_us  The horizon, clamped to [MIN, MAX]; untouched for NONE.
 * @return the source used; NONE means "push nothing this weave".
 */
static inline enum leia_weave_horizon_source
leia_weave_horizon_pick(struct leia_weave_horizon *h, uint64_t now_ns, uint64_t *out_us)
{
	if (h->forward_us > 0 && now_ns >= h->forward_seen_ns &&
	    now_ns - h->forward_seen_ns < LEIA_WEAVE_HORIZON_FORWARD_FRESH_NS) {
		*out_us = leia_weave_horizon_clamp(h->forward_us);
		return LEIA_WEAVE_HORIZON_FORWARD;
	}
	if (h->measured_us > 0 && now_ns >= h->measured_seen_ns &&
	    now_ns - h->measured_seen_ns < LEIA_WEAVE_HORIZON_MEASURED_FRESH_NS) {
		const double a = LEIA_WEAVE_HORIZON_EMA_ALPHA;
		h->measured_ema_us = h->measured_ema_us <= 0.0
		                         ? (double)h->measured_us
		                         : a * (double)h->measured_us + (1.0 - a) * h->measured_ema_us;
		*out_us = leia_weave_horizon_clamp((uint64_t)(h->measured_ema_us + 0.5));
		return LEIA_WEAVE_HORIZON_MEASURED;
	}
	return LEIA_WEAVE_HORIZON_NONE;
}

/*!
 * Should a DURATION (srWeaverSetLatency) push carry @p us this weave?
 *
 * Forward horizons always push (raw; a deadband would quantise an exact
 * per-weave value). Measured ones push on the first value and on a change of
 * at least LEIA_WEAVE_HORIZON_DEADBAND_US. An absolute TARGET is never
 * deadbanded -- skipping it would let the instant age -- so the backend does
 * not consult this on that path.
 */
static inline bool
leia_weave_horizon_latency_push_due(const struct leia_weave_horizon *h,
                                    enum leia_weave_horizon_source src,
                                    uint64_t us)
{
	if (src == LEIA_WEAVE_HORIZON_NONE) {
		return false;
	}
	if (src == LEIA_WEAVE_HORIZON_FORWARD || h->last_latency_us == 0) {
		return true;
	}
	const uint64_t prev = h->last_latency_us;
	const uint64_t diff = us > prev ? us - prev : prev - us;
	return diff >= LEIA_WEAVE_HORIZON_DEADBAND_US;
}

enum leia_weave_clock_gate
{
	LEIA_WEAVE_CLOCK_REFUSE = 0, //!< > 250 ms apart: not our clock, never build a target on it
	LEIA_WEAVE_CLOCK_WEAK = 1,   //!< > 1 ms apart: engage, but say so
	LEIA_WEAVE_CLOCK_OK = 2,     //!< agreement within call latency
};

/*!
 * Classify `srGetTimeUs - our CLOCK_MONOTONIC us`. On Linux both sides are
 * CLOCK_MONOTONIC microseconds, so honest agreement is tens of microseconds.
 * Same thresholds as the Windows gate (leia_sr_v2_clock_gate).
 */
static inline enum leia_weave_clock_gate
leia_weave_clock_gate_classify(int64_t delta_us)
{
	const int64_t mag = delta_us < 0 ? -delta_us : delta_us;
	if (mag > 250000) {
		return LEIA_WEAVE_CLOCK_REFUSE;
	}
	if (mag > 1000) {
		return LEIA_WEAVE_CLOCK_WEAK;
	}
	return LEIA_WEAVE_CLOCK_OK;
}

/*!
 * The absolute target for a weave at SR time @p now_us with @p horizon_us.
 * The horizon is clamped to LEIA_WEAVE_TARGET_MAX_HORIZON_US. Returns 0 only
 * when the sum would be 0 -- and 0 is the SDK's CLEAR, which is broken in
 * 1584, so the caller must not push a 0 (the one-shot probe is the only call
 * that ever passes 0).
 */
static inline uint64_t
leia_weave_target_us(uint64_t now_us, uint64_t horizon_us)
{
	const uint64_t h =
	    horizon_us > LEIA_WEAVE_TARGET_MAX_HORIZON_US ? LEIA_WEAVE_TARGET_MAX_HORIZON_US : horizon_us;
	return now_us + h;
}

#ifdef __cplusplus
}
#endif
