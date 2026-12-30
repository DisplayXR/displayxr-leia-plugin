// Copyright 2026, Leia Inc / DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The absolute weave target and the eyes-at time on Linux: pure
 *         arithmetic, no SR or runtime types.
 *
 * The Linux twin of what the Windows arms do in leia_sr.cpp
 * (leiasr_weave's push block, w_push_target_time, leiasr_predict_eye_positions_at)
 * and leia_sr_v2_common.cpp (the clock gate). The TARGET_TIME setting rules
 * (auto|on|off, sources and their order) are not here: both platforms share
 * drv_leia/leia_sr_target_time_setting.c.
 *
 * ## Where the times come from
 *
 * The runtime's vk_native compositor calls, before every weave:
 *
 *  - `set_frame_timing(weave_to_scanout_ns, frame_period_ns)`: on Linux the
 *    first value is always 0 (the measured residual is a Windows feed), the
 *    second is the display's refresh period;
 *  - `set_predicted_scanout(predicted_weave_to_scanout_ns)`: the time from
 *    this weave's start to its scan-out, measured from presentation feedback
 *    (wp_presentation, VK_GOOGLE_display_timing or VK_KHR_present_wait). The
 *    runtime refuses feedback that is not on os_monotonic_get_ns(), which on
 *    Linux is CLOCK_MONOTONIC.
 *
 * The plug-in stamps the arrival of the second one with CLOCK_MONOTONIC, so
 * the scan-out instant of this weave is `stamp + horizon`, on CLOCK_MONOTONIC.
 * That is what Windows does with QPC (leiasr_set_predicted_scanout stamps the
 * arrival; w_push_target_time pushes `stamp + horizon`).
 *
 * The app's eyes: xrLocateViews hands the DP's `get_eye_positions_at` the
 * frame's displayTime, also on os_monotonic_get_ns() = CLOCK_MONOTONIC.
 *
 * ## The SR clock
 *
 * srWeaverSetTargetTime and srWeaverPredictEyePositionsAt take microseconds
 * on the srGetTimeUs clock. The SR runtimes that offer these calls on Linux
 * document that clock as CLOCK_MONOTONIC. This plug-in does not take that on
 * trust: the gate below compares srGetTimeUs with CLOCK_MONOTONIC read around
 * it and refuses the whole path when they differ by more than call latency.
 * The conversion itself is relative (@ref leia_lnx_mono_to_sr_us): the
 * instant is carried across as its distance from "now" on each clock, read
 * back to back, so an offset between the two clocks would cancel anyway.
 *
 * ## No runtime horizon
 *
 * A weaver only tries the absolute target once a runtime horizon has arrived;
 * until then nothing is pushed and the SR weaver keeps its own default, as it
 * always has on Linux. Once engaged, every weave sets a target (a skipped
 * target ages rather than holds) and a stale horizon falls back to one panel
 * period ahead, as on Windows.
 *
 * @ingroup drv_leia_linux
 */

#pragma once

#include "leia_sr_target_time_setting.h" // enum leia_target_time

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! A runtime horizon older than this is stale (the runtime sends one per weave).
#define LEIA_WEAVE_FORWARD_FRESH_NS (100ull * 1000000ull)
//! The horizon clamp, the Windows VK arm's defaults (latency_min_us / latency_max_us).
#define LEIA_WEAVE_HORIZON_MIN_US 5000ull
#define LEIA_WEAVE_HORIZON_MAX_US 60000ull
/*!
 * Ceiling for a target's horizon, applied by the plug-in before the SDK sees
 * it. Same value as the Windows LEIA_SR_TARGET_MAX_HORIZON_US.
 */
#define LEIA_WEAVE_TARGET_MAX_HORIZON_US 150000ull
/*!
 * Clock gate on Linux: srGetTimeUs and CLOCK_MONOTONIC must agree within
 * this, or the target-time path is not used. Both are documented as the same
 * clock, so honest agreement is the time of one call. Windows fails closed
 * only at 250 ms and warns above 1 ms; Linux refuses above 1 ms because a
 * second clock there (CLOCK_BOOTTIME, CLOCK_REALTIME) is either far off or
 * drifts away after a suspend, and neither is safe to build targets on.
 */
#define LEIA_LNX_CLOCK_GATE_MAX_US 1000

//! Where this weave's target came from.
enum leia_weave_target_source
{
	LEIA_WEAVE_TARGET_NONE = 0,    //!< nothing to push this weave
	LEIA_WEAVE_TARGET_FORWARD = 1, //!< the runtime's horizon, stamped on arrival
	LEIA_WEAVE_TARGET_PERIOD = 2,  //!< engaged, horizon stale: one panel period ahead
	LEIA_WEAVE_TARGET_LAST = 3,    //!< engaged, stale, no period known: the last horizon, from now
};

//! The runtime's timing feed, as the DP received it. Render thread only.
struct leia_weave_timing
{
	uint64_t forward_us;       //!< last set_predicted_scanout, us (0 = unknown)
	uint64_t forward_stamp_ns; //!< CLOCK_MONOTONIC when it arrived
	uint64_t period_us;        //!< last set_frame_timing refresh period, us (0 = unknown)
	uint64_t last_horizon_us;  //!< horizon of the last target picked (0 = none yet)
};

//! set_predicted_scanout: this weave's horizon (0 = no measurement; the freshness stamp is kept).
static inline void
leia_weave_timing_set_forward(struct leia_weave_timing *t, uint64_t predicted_ns, uint64_t now_ns)
{
	t->forward_us = predicted_ns / 1000;
	if (predicted_ns > 0) {
		t->forward_stamp_ns = now_ns;
	}
}

//! set_frame_timing: only the refresh period is used on Linux.
static inline void
leia_weave_timing_set_period(struct leia_weave_timing *t, uint64_t frame_period_ns)
{
	if (frame_period_ns > 0) {
		t->period_us = frame_period_ns / 1000;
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
 * This weave's scan-out instant, on CLOCK_MONOTONIC. Call once per weave,
 * right before it.
 *
 * - The runtime's horizon is fresh: `stamp + clamp(horizon)`.
 * - Otherwise, when the weaver is not engaged: NONE (nothing is pushed, and a
 *   weaver never engages on anything but a runtime horizon).
 * - Otherwise (engaged): `now + one panel period`, or `now + the last horizon`
 *   when no period is known.
 *
 * @param engaged       The weaver's target mode has engaged.
 * @param[out] out_target_ns  The instant, CLOCK_MONOTONIC ns; untouched for NONE.
 * @param[out] out_horizon_us The horizon it was built from; untouched for NONE.
 */
static inline enum leia_weave_target_source
leia_weave_target_pick(struct leia_weave_timing *t,
                       uint64_t now_ns,
                       bool engaged,
                       uint64_t *out_target_ns,
                       uint64_t *out_horizon_us)
{
	if (t->forward_us > 0 && now_ns >= t->forward_stamp_ns &&
	    now_ns - t->forward_stamp_ns < LEIA_WEAVE_FORWARD_FRESH_NS) {
		const uint64_t h = leia_weave_horizon_clamp(t->forward_us);
		*out_target_ns = t->forward_stamp_ns + h * 1000ull;
		*out_horizon_us = h;
		t->last_horizon_us = h;
		return LEIA_WEAVE_TARGET_FORWARD;
	}
	if (!engaged) {
		return LEIA_WEAVE_TARGET_NONE;
	}
	if (t->period_us > 0) {
		const uint64_t h = leia_weave_horizon_clamp(t->period_us);
		*out_target_ns = now_ns + h * 1000ull;
		*out_horizon_us = h;
		return LEIA_WEAVE_TARGET_PERIOD;
	}
	if (t->last_horizon_us > 0) {
		*out_target_ns = now_ns + t->last_horizon_us * 1000ull;
		*out_horizon_us = t->last_horizon_us;
		return LEIA_WEAVE_TARGET_LAST;
	}
	return LEIA_WEAVE_TARGET_NONE;
}

/*!
 * Does `srGetTimeUs - CLOCK_MONOTONIC (us)`, read around the srGetTimeUs
 * call, say the two are one clock?
 */
static inline bool
leia_lnx_clock_gate_ok(int64_t delta_us)
{
	const int64_t mag = delta_us < 0 ? -delta_us : delta_us;
	return mag <= LEIA_LNX_CLOCK_GATE_MAX_US;
}

/*!
 * A CLOCK_MONOTONIC instant as srGetTimeUs microseconds, from the two clocks
 * read back to back (@p mono_now_ns, @p sr_now_us). Relative: an instant in
 * the future stays that far ahead on the SR clock, whatever the offset between
 * the clocks. An instant in the past is "now" (srWeaverPredictEyePositionsAt
 * answers a past time as now; srWeaverSetTargetTime does the same).
 *
 * Returns 0 only for @p sr_now_us == 0, which a live SR runtime never reads;
 * 0 is srWeaverSetTargetTime's clear, so the caller must not push it.
 */
static inline uint64_t
leia_lnx_mono_to_sr_us(uint64_t target_mono_ns, uint64_t mono_now_ns, uint64_t sr_now_us)
{
	if (sr_now_us == 0) {
		return 0;
	}
	if (target_mono_ns <= mono_now_ns) {
		return sr_now_us;
	}
	return sr_now_us + (target_mono_ns - mono_now_ns) / 1000ull;
}

/*!
 * A target in SR microseconds, its horizon from @p sr_now_us clamped to
 * LEIA_WEAVE_TARGET_MAX_HORIZON_US (the plug-in's own ceiling, as on Windows).
 */
static inline uint64_t
leia_lnx_target_clamp_us(uint64_t target_sr_us, uint64_t sr_now_us)
{
	if (target_sr_us > sr_now_us + LEIA_WEAVE_TARGET_MAX_HORIZON_US) {
		return sr_now_us + LEIA_WEAVE_TARGET_MAX_HORIZON_US;
	}
	return target_sr_us;
}

//! What a weaver does with its weave horizon, decided once per weaver.
enum leia_lnx_target_decision
{
	LEIA_LNX_TARGET_TRY = 0,        //!< go on to the clock gate and the probe
	LEIA_LNX_TARGET_OFF = 1,        //!< TARGET_TIME=off
	LEIA_LNX_TARGET_AUTO_NO = 2,    //!< auto, and the SR runtime does not report panel timing
	LEIA_LNX_TARGET_NOT_BUILT = 3,  //!< this build's SR SDK has no srWeaverSetTargetTime/srGetTimeUs
	LEIA_LNX_TARGET_AUTO_NOT_BUILT = 4, //!< auto, and this build's SR SDK has no srWeaverGetPanelTiming
};

/*!
 * The per-weaver decision before any target-time call: TARGET_TIME's value
 * (leia_target_time_choose), what this build can call, and, for `auto`,
 * whether the installed SR runtime answers srWeaverGetPanelTiming for the
 * weaver. Same rule as Windows (leia_sr_v2_target_time_wanted), with the two
 * build-time gaps the Linux SDK pins can have spelled out.
 */
static inline enum leia_lnx_target_decision
leia_lnx_target_decide(enum leia_target_time mode,
                       bool built_target_time,
                       bool built_panel_timing,
                       bool runtime_reports_panel_timing)
{
	if (mode == LEIA_TARGET_TIME_OFF) {
		return LEIA_LNX_TARGET_OFF;
	}
	if (!built_target_time) {
		return LEIA_LNX_TARGET_NOT_BUILT;
	}
	if (mode == LEIA_TARGET_TIME_AUTO && !built_panel_timing) {
		return LEIA_LNX_TARGET_AUTO_NOT_BUILT;
	}
	if (!leia_target_time_resolve(mode, runtime_reports_panel_timing)) {
		return LEIA_LNX_TARGET_AUTO_NO;
	}
	return LEIA_LNX_TARGET_TRY;
}

#ifdef __cplusplus
}
#endif
