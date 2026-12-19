// Copyright 2026, Leia Inc / DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The runtime's per-weave forward horizon (#206, the DP's
 *         `set_predicted_scanout` slot) turned into what the SR weaver is
 *         handed: freshness, clamps, the absolute-target arithmetic and the
 *         DXR_LEIA_SR_TARGET_TIME opt-in. Plain C, no SDK types, so the rules
 *         are host-testable (tests/test_sr_forward_horizon.c).
 *
 * The numbers are the D3D11 arm's (leia_sr_d3d11.cpp, leiasr_d3d11_weave):
 *
 *  - the runtime recomputes the horizon every weave, so one older than
 *    @ref LEIA_SR_FORWARD_FRESH_NS means the feed stopped;
 *  - a fresh horizon is clamped to [@ref LEIA_SR_FORWARD_LATENCY_MIN_US,
 *    @ref LEIA_SR_FORWARD_LATENCY_MAX_US] (the D3D11 defaults of
 *    LEIA_D3D11_LATENCY_MIN_US / _MAX_US) and handed RAW: no smoothing, no
 *    deadband;
 *  - as an absolute target (opt-in) it is clamped again to
 *    @ref LEIA_SR_FORWARD_TARGET_MAX_US (= LEIA_SR_TARGET_MAX_HORIZON_US in
 *    leia_sr_v2_common.h) and added to the SR SDK's OWN "now" (srGetTimeUs).
 *    The runtime's clock is never passed to SR: on macOS the two differ.
 *
 * Used by the macOS arm (leia_display_processor_macos.m). The Windows arms keep
 * their own copies of these numbers (with env overrides) inside the weave paths
 * and are not changed by this header; leia_sr_v2_common.cpp, where the opt-in
 * reader lives on Windows, is Windows-only (windows.h, QueryPerformanceCounter)
 * and cannot be built on macOS.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! A horizon older than this is stale (the runtime stopped sending).
#define LEIA_SR_FORWARD_FRESH_NS (100ULL * 1000ULL * 1000ULL)
//! Clamp floor of a fresh horizon, us (D3D11 LEIA_D3D11_LATENCY_MIN_US default).
#define LEIA_SR_FORWARD_LATENCY_MIN_US 5000ULL
//! Clamp ceiling of a fresh horizon, us (D3D11 LEIA_D3D11_LATENCY_MAX_US default).
#define LEIA_SR_FORWARD_LATENCY_MAX_US 60000ULL
/*!
 * Ceiling of a target's horizon, us (LEIA_SR_TARGET_MAX_HORIZON_US).
 *
 * The target path gets the SAME horizon the setLatency path would push, already
 * clamped by @ref leia_sr_forward_latency_us to 60 ms, exactly as the D3D11 arm
 * (leiasr_d3d11_weave hands `push_us`, the clamped latency, to
 * w_push_target_time). So with the runtime's horizon this ceiling is never
 * reached; on Windows it bounds only the diagnostic
 * DXR_LEIA_SR_TARGET_HORIZON_OVERRIDE_US, which the macOS arm does not have.
 * Kept as the guard on @ref leia_sr_forward_target_us itself.
 */
#define LEIA_SR_FORWARD_TARGET_MAX_US 150000ULL

/*!
 * The runtime's horizon in ns as the weaver's unit (us), truncated as the
 * D3D11 arm does (`predicted_weave_to_scanout_ns / 1000`).
 */
static inline uint64_t
leia_sr_forward_horizon_us(uint64_t predicted_weave_to_scanout_ns)
{
	return predicted_weave_to_scanout_ns / 1000ULL;
}

/*!
 * Is the horizon @p horizon_us, last set at @p seen_ns, usable for a weave at
 * @p now_ns? 0 is "unknown"; a @p seen_ns after @p now_ns (cannot happen on one
 * monotonic clock) is not trusted.
 */
static inline bool
leia_sr_forward_fresh(uint64_t horizon_us, uint64_t seen_ns, uint64_t now_ns)
{
	return horizon_us > 0 && seen_ns != 0 && now_ns >= seen_ns && now_ns - seen_ns < LEIA_SR_FORWARD_FRESH_NS;
}

//! @p horizon_us clamped to [@ref LEIA_SR_FORWARD_LATENCY_MIN_US, @ref LEIA_SR_FORWARD_LATENCY_MAX_US].
static inline uint64_t
leia_sr_forward_latency_us(uint64_t horizon_us)
{
	if (horizon_us < LEIA_SR_FORWARD_LATENCY_MIN_US) {
		return LEIA_SR_FORWARD_LATENCY_MIN_US;
	}
	if (horizon_us > LEIA_SR_FORWARD_LATENCY_MAX_US) {
		return LEIA_SR_FORWARD_LATENCY_MAX_US;
	}
	return horizon_us;
}

/*!
 * The absolute target for a weave: SR's own @p sr_now_us (srGetTimeUs) plus
 * @p horizon_us clamped to @ref LEIA_SR_FORWARD_TARGET_MAX_US.
 *
 * @return 0 only if the sum is 0 (or wraps), which the caller must never push:
 *         0 is the SDK's CLEAR, whose behaviour is broken in SDK 1584 (see
 *         leia_sr_v2_common.h).
 */
static inline uint64_t
leia_sr_forward_target_us(uint64_t sr_now_us, uint64_t horizon_us)
{
	const uint64_t h = horizon_us > LEIA_SR_FORWARD_TARGET_MAX_US ? LEIA_SR_FORWARD_TARGET_MAX_US : horizon_us;
	const uint64_t t = sr_now_us + h;
	return t < sr_now_us ? 0 : t;
}

//! ASCII case-insensitive equality (no strcasecmp / _stricmp split).
static inline bool
leia_sr_forward_ieq(const char *a, const char *b)
{
	for (;; a++, b++) {
		char ca = *a, cb = *b;
		if (ca >= 'A' && ca <= 'Z') {
			ca = (char)(ca - 'A' + 'a');
		}
		if (cb >= 'A' && cb <= 'Z') {
			cb = (char)(cb - 'A' + 'a');
		}
		if (ca != cb) {
			return false;
		}
		if (ca == '\0') {
			return true;
		}
	}
}

/*!
 * Does the value of DXR_LEIA_SR_TARGET_TIME opt in? `1`, `true` or `on`
 * (case-insensitive for the words), exactly as leia_sr_target_time_opt_in on
 * Windows. NULL (unset) and anything else: no.
 */
static inline bool
leia_sr_forward_target_opt_in_value(const char *v)
{
	return v != NULL && (leia_sr_forward_ieq(v, "1") || leia_sr_forward_ieq(v, "true") || leia_sr_forward_ieq(v, "on"));
}

#ifdef __cplusplus
}
#endif
