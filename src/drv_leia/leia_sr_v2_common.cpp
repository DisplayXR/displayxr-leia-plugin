// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Implementation of the shared SR v2 instance/display/lens helpers.
 * @ingroup drv_leia
 */

#include "leia_sr_v2_common.h"
#include "leia_display_claims_win.h" // #480: SR display / monitor enumeration (plain C)
#include "leia_multi_viewer.h" // MULTI_VIEWER setting values (#446)
#include "leia_sr_multi_win.h" // multi-screen M6 caps (plain C)
#include "leia_sr_presence.h"  // per-display user presence values (plain C)
#include "leia_sr_serialize.h" // #661: one lock around SR create / query / destroy
#include "leia_sr_target_time_setting.h" // TARGET_TIME rules (plain C)

#ifdef DXR_LEIA_HAS_SR_V2

#include "util/u_logging.h"

#include <sr/sr_instance.h>
#include <sr/sr_version.h>
#include <sr/sr_weaver.h>
#ifdef DXR_LEIA_HAS_SR_MULTI_WIN
#include <sr/sr_display.h> // SrDisplayBindingInfo / capabilities, srDisplayGetIdentifier
#endif
#ifdef DXR_LEIA_HAS_SR_LENS_BINDING
#include <sr/sr_lens.h> // SrLensBindingCapabilities (SR D3)
#endif
#ifdef DXR_LEIA_HAS_SR_TRACKER_BINDING
#include <sr/sr_eye_tracker.h> // SrEyeTrackerBindingCapabilities (SR D4)
#endif
#ifdef DXR_LEIA_HAS_SR_USER_PRESENCE
#include <sr/sr_system.h> // SrDisplayUserPresenceCapabilities
#endif
#ifdef DXR_LEIA_HAS_SR_MULTI_VIEWER
#include <sr/sr_viewer_tracker.h> // SrMultiViewerCapabilities, SrMultiViewerMode (#446)
#endif

#include <atomic>
#include <mutex>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

bool
leia_sr_v2_snap_to_phase(SrWeaver weaver,
                         const char *arm,
                         int32_t origin_x,
                         int32_t origin_y,
                         int32_t target_x,
                         int32_t target_y,
                         int32_t *out_x,
                         int32_t *out_y)
{
	if (weaver == nullptr || out_x == nullptr || out_y == nullptr) {
		return false;
	}
	int32_t sx = target_x;
	int32_t sy = target_y;
	const SrResult r = srWeaverSnapToPhase(weaver, origin_x, origin_y, target_x, target_y, &sx, &sy);
	if (r == SR_ERROR_FUNCTION_UNSUPPORTED) {
		// Window threads of several sessions can get here at once: latch atomically.
		static std::atomic<bool> warned{false};
		if (!warned.exchange(true)) {
			U_LOG_W("#625 snap (%s): this SR runtime has no srWeaverSnapToPhase - window drags will not "
			        "phase-snap (DXR_LEIA_SR_API=v1 still snaps D3D11)",
			        arm);
		}
		return false;
	}
	if (r == SR_DECLINED) {
		return false; // "nothing to correct": a real answer, the caller keeps its target
	}
	if (!SR_SUCCEEDED(r)) {
		U_LOG_E("srWeaverSnapToPhase (%s) failed: %s (%d)", arm, leia_sr_v2_result_str(r), (int)r);
		return false;
	}
	// First successful snap, once: tells "ran and corrected" from "never called"
	// (the ambiguity behind LeiaInc/LeiaSR#163). A zero delta is still logged.
	static std::atomic<bool> logged_first{false};
	if (!logged_first.exchange(true)) {
		U_LOG_W("#625 snap (%s): v2 srWeaverSnapToPhase LIVE — (%d,%d) -> (%d,%d), delta (%d,%d)", arm, target_x,
		        target_y, sx, sy, sx - target_x, sy - target_y);
	}
	*out_x = sx;
	*out_y = sy;
	return true;
}

const char *
leia_sr_v2_result_str(SrResult r)
{
	switch (r) {
	case SR_SUCCESS: return "SR_SUCCESS";
	case SR_TIMEOUT: return "SR_TIMEOUT";
	case SR_EVENT_UNAVAILABLE: return "SR_EVENT_UNAVAILABLE";
	case SR_ERROR_VALIDATION_FAILURE: return "SR_ERROR_VALIDATION_FAILURE";
	case SR_ERROR_RUNTIME_FAILURE: return "SR_ERROR_RUNTIME_FAILURE";
	case SR_ERROR_OUT_OF_MEMORY: return "SR_ERROR_OUT_OF_MEMORY";
	case SR_ERROR_RUNTIME_UNAVAILABLE: return "SR_ERROR_RUNTIME_UNAVAILABLE";
	case SR_ERROR_DEVICE_NOT_AVAILABLE: return "SR_ERROR_DEVICE_NOT_AVAILABLE";
	case SR_ERROR_HANDLE_INVALID: return "SR_ERROR_HANDLE_INVALID";
	case SR_ERROR_DISPLAY_NOT_FOUND: return "SR_ERROR_DISPLAY_NOT_FOUND";
	case SR_ERROR_FEATURE_NOT_SUPPORTED: return "SR_ERROR_FEATURE_NOT_SUPPORTED";
	case SR_ERROR_GRAPHICS_DEVICE_LOST: return "SR_ERROR_GRAPHICS_DEVICE_LOST";
	case SR_ERROR_FUNCTION_UNSUPPORTED: return "SR_ERROR_FUNCTION_UNSUPPORTED";
	case SR_ERROR_API_VERSION_UNSUPPORTED: return "SR_ERROR_API_VERSION_UNSUPPORTED";
	case SR_ERROR_LENS_NOT_AVAILABLE: return "SR_ERROR_LENS_NOT_AVAILABLE";
	default: return "SR_<unknown>";
	}
}

/* ------------------------------------------------------------------ *
 * Absolute target time -- see the long comment in the header.
 * ------------------------------------------------------------------ */

int
leia_sr_target_time_mode(int *out_source)
{
	// Read on every call (the callers are per weaver, never per frame), so a
	// `dp set` applies to the next weaver. The environment variable comes
	// first, then the setting through the host, which brings its own chain
	// (DXR_DP_LEIA_SR_TARGET_TIME, per-user store, machine store) and is the
	// one that reaches displayxr-service on the IPC route.
	const char *legacy = getenv(LEIA_TARGET_TIME_LEGACY_ENV);
	char setting[64];
	const bool have_setting = leia_plugin_read_setting(LEIA_TARGET_TIME_KEY, setting, sizeof(setting));

	enum leia_target_time_source src = LEIA_TARGET_TIME_SRC_DEFAULT;
	bool bad_legacy = false;
	bool bad_setting = false;
	const enum leia_target_time mode =
	    leia_target_time_choose(legacy, have_setting ? setting : nullptr, &src, &bad_legacy, &bad_setting);

	// An unknown word is skipped, never read as "off": one WARN per process
	// per source (several weavers, threads of several sessions).
	static std::atomic<bool> warned_legacy{false};
	static std::atomic<bool> warned_setting{false};
	if (bad_legacy && !warned_legacy.exchange(true)) {
		U_LOG_W("Leia SR: %s='%s' is not one of auto|on|off|1|0|true|false|yes|no - ignored",
		        LEIA_TARGET_TIME_LEGACY_ENV, legacy);
	}
	if (bad_setting && !warned_setting.exchange(true)) {
		U_LOG_W("Leia SR: setting %s='%s' is not one of auto|on|off|1|0|true|false|yes|no - ignored", LEIA_TARGET_TIME_KEY, setting);
	}

	if (out_source != nullptr) {
		*out_source = (int)src;
	}
	return (int)mode;
}

bool
leia_sr_v2_target_time_wanted(SrWeaver weaver, const char *arm)
{
	int src_i = 0;
	const enum leia_target_time mode = (enum leia_target_time)leia_sr_target_time_mode(&src_i);
	const enum leia_target_time_source src = (enum leia_target_time_source)src_i;

	bool capable = false;
	const char *why = nullptr;
	if (mode == LEIA_TARGET_TIME_AUTO) {
		why = "this plug-in was built against an SR SDK without srWeaverGetPanelTiming";
#ifdef DXR_LEIA_HAS_SR_PANEL_TIMING
		SrPanelTiming pt{};
		pt.sType = SR_TYPE_PANEL_TIMING;
		SrResult r = SR_ERROR_HANDLE_INVALID;
		if (weaver != nullptr) {
			try {
				r = srWeaverGetPanelTiming(weaver, &pt);
			} catch (...) {
				r = SR_ERROR_RUNTIME_FAILURE;
			}
		}
		capable = SR_SUCCEEDED(r);
		why = capable ? "the installed SR runtime answers srWeaverGetPanelTiming" : leia_sr_v2_result_str(r);
#else
		(void)weaver;
#endif
	} else {
		(void)weaver;
		why = mode == LEIA_TARGET_TIME_ON ? "forced on" : "forced off";
	}
	const bool want = leia_target_time_resolve(mode, capable);

	// Once per arm, and again when that arm's decision changes (a setting
	// changed between two weavers). Arms are string literals, a handful per
	// process. Several sessions' weave threads can get here at once (the
	// service), so the table has a lock; this runs once per weaver.
	struct seen
	{
		const char *arm;
		int key;
	};
	static seen logged[8] = {};
	static std::mutex logged_lock;
	const int key = 1 + (want ? 1 : 0) + 2 * (int)mode + 8 * (int)src;
	{
		std::lock_guard<std::mutex> g(logged_lock);
		for (int i = 0; i < 8; i++) {
			if (logged[i].arm == arm || logged[i].arm == nullptr) {
				if (logged[i].arm == arm && logged[i].key == key) {
					return want;
				}
				logged[i].arm = arm;
				logged[i].key = key;
				break;
			}
		}
	}
	U_LOG_W("Leia %s target time: %s, %s (%s; TARGET_TIME=%s from %s; %s or the setting TARGET_TIME "
	        "overrides)",
	        arm, want ? "ABSOLUTE TARGET" : "adaptive setLatency path",
	        mode == LEIA_TARGET_TIME_AUTO ? "by default" : "forced", why, leia_target_time_name(mode),
	        leia_target_time_source_name(src), LEIA_TARGET_TIME_LEGACY_ENV);
	return want;
}

#ifdef DXR_LEIA_HAS_SR_PANEL_TIMING
static const char *
stamp_to_light_result_str(int32_t r)
{
	switch (r) {
	case SR_STAMP_TO_LIGHT_NOT_USED: return "NOT_USED";
	case SR_STAMP_TO_LIGHT_OTHER_CLOCK: return "OTHER_CLOCK";
	case SR_STAMP_TO_LIGHT_NO_MATCH: return "NO_MATCH";
	case SR_STAMP_TO_LIGHT_APPLIED: return "APPLIED";
	default: return "?";
	}
}
#endif

void
leia_sr_v2_panel_timing_poll(SrWeaver weaver, const char *arm, struct leia_sr_v2_panel_timing_log *st)
{
	if (weaver == nullptr || st == nullptr || st->absent) {
		return;
	}
	const uint32_t n = st->weaves++;
	if (n % 300 != 0) {
		return;
	}
#ifdef DXR_LEIA_HAS_SR_PANEL_TIMING
	SrPanelTiming pt{};
	pt.sType = SR_TYPE_PANEL_TIMING;
	SrResult r = SR_ERROR_RUNTIME_FAILURE;
	try {
		r = srWeaverGetPanelTiming(weaver, &pt);
	} catch (...) {
		r = SR_ERROR_RUNTIME_FAILURE;
	}
	if (!SR_SUCCEEDED(r)) {
		st->absent = true;
		U_LOG_W("Leia %s target time: the weaver reports no panel timing (%s) - it adds 0 us for the "
		        "panel as far as this plug-in can tell",
		        arm, leia_sr_v2_result_str(r));
		return;
	}
	const int32_t res = (int32_t)pt.stampToLightResult;
	const int64_t added = pt.stampToLightAddedUs;
	if (st->logged_any && res == st->last_result && added == st->last_added_us) {
		return;
	}
	if (st->lines >= 8) {
		if (st->lines == 8) {
			st->lines++;
			U_LOG_W("Leia %s target time: stamp-to-light keeps changing - further changes on this "
			        "weaver are not logged",
			        arm);
		}
		return;
	}
	st->lines++;
	const bool was = st->logged_any;
	const int64_t prev = st->last_added_us;
	st->logged_any = true;
	st->last_result = res;
	st->last_added_us = added;
	if (res == SR_STAMP_TO_LIGHT_APPLIED) {
		if (was) {
			U_LOG_W("Leia %s target time: the weaver adds %+lld us stamp-to-light (was %+lld us) - "
			        "%.2f Hz, scan-out %llu us%s",
			        arm, (long long)added, (long long)prev, pt.refreshHz,
			        (unsigned long long)pt.scanOutUs, pt.scanOutStored ? "" : " (not stored)");
		} else {
			U_LOG_W("Leia %s target time: the weaver adds %+lld us stamp-to-light (measured figure "
			        "for this rate) - %.2f Hz, scan-out %llu us%s",
			        arm, (long long)added, pt.refreshHz, (unsigned long long)pt.scanOutUs,
			        pt.scanOutStored ? "" : " (not stored)");
		}
	} else {
		U_LOG_W("Leia %s target time: the weaver adds 0 us stamp-to-light (%s; figure %s for %.2f Hz)", arm,
		        stamp_to_light_result_str(res), pt.stampToLightStored ? "stored" : "not stored", pt.refreshHz);
	}
#else
	st->absent = true;
	U_LOG_W("Leia %s target time: this plug-in was built against an SR SDK without srWeaverGetPanelTiming - "
	        "the stamp-to-light figure the weaver adds is not readable",
	        arm);
#endif
}

uint64_t
leia_sr_target_horizon_override_us(void)
{
	// Read once, cached. DIAGNOSTIC knob for the predict-trace experiment; see
	// the header. Parsed with strtoull so a trailing space from `set X=v &&`
	// in cmd.exe (the DXR_LEIA_SR_API trap) cannot silently zero it.
	static long long cached = -1;
	if (cached < 0) {
		const char *v = getenv("DXR_LEIA_SR_TARGET_HORIZON_OVERRIDE_US");
		unsigned long long us = 0;
		if (v != nullptr && v[0] != '\0') {
			us = strtoull(v, nullptr, 10);
		}
		cached = (long long)us;
		if (us != 0) {
			U_LOG_W("Leia SR: DXR_LEIA_SR_TARGET_HORIZON_OVERRIDE_US=%llu - DIAGNOSTIC: the target "
			        "branch will push now + %llu us instead of the computed horizon (clamped to "
			        "%d us). Not a shipping configuration.",
			        us, us, (int)LEIA_SR_TARGET_MAX_HORIZON_US);
		}
	}
	return (uint64_t)cached;
}

bool
leia_sr_v2_target_time_probe_ok(SrResult r, const char *arm, struct leia_sr_v2_warn_latches *w)
{
	if (r == SR_ERROR_FUNCTION_UNSUPPORTED) {
		// Older SR runtime: srWeaverSetTargetTime is appended dispatch slot 90
		// and is NULL there, so the loader trampoline answered without reaching
		// a backend. Not a fault -- and not a reason to do anything other than
		// keep the adaptive setLatency path we have always had.
		if (w != nullptr && !w->no_slot) {
			U_LOG_W("Leia %s target time: this SR runtime has no srWeaverSetTargetTime "
			        "(SR_ERROR_FUNCTION_UNSUPPORTED) - staying on adaptive setLatency",
			        arm);
			w->no_slot = true;
		}
		return false;
	}

	if (r == SR_ERROR_FEATURE_NOT_SUPPORTED) {
		// Current runtime, but this weaver's backend has no target-time
		// interface. Distinct from the above on purpose: the fix is a backend,
		// not a runtime.
		if (w != nullptr && !w->no_interface) {
			U_LOG_W("Leia %s target time: this weaver backend has no target-time interface "
			        "(SR_ERROR_FEATURE_NOT_SUPPORTED) - staying on adaptive setLatency",
			        arm);
			w->no_interface = true;
		}
		return false;
	}

	if (!SR_SUCCEEDED(r)) {
		if (w != nullptr && !w->probe_failed) {
			U_LOG_W("Leia %s target time: probe failed: %s (%d) - staying on adaptive "
			        "setLatency",
			        arm, leia_sr_v2_result_str(r), (int)r);
			w->probe_failed = true;
		}
		return false;
	}

	return true;
}

namespace {

/*!
 * This process's own QPC-since-boot in microseconds.
 *
 * Deliberately NOT routed through any existing monotonic helper: os_monotonic
 * on Windows is its own normalisation and there is no guarantee it is the same
 * domain, which is the entire thing this gate exists to check. Split-divide so
 * a multi-hour uptime cannot overflow the intermediate.
 */
bool
qpc_since_boot_us(uint64_t *out_us)
{
	LARGE_INTEGER freq{};
	LARGE_INTEGER ctr{};
	if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0) {
		return false;
	}
	if (!QueryPerformanceCounter(&ctr) || ctr.QuadPart < 0) {
		return false;
	}
	const uint64_t f = (uint64_t)freq.QuadPart;
	const uint64_t c = (uint64_t)ctr.QuadPart;
	*out_us = (c / f) * 1000000ULL + ((c % f) * 1000000ULL) / f;
	return true;
}

/*!
 * The last delta the gate computed, for @ref leia_sr_v2_clock_gate_last_delta.
 *
 * Two atomics rather than a sentinel value: 0 us is a perfectly possible --
 * indeed the ideal -- delta, so "never ran" has to be its own bit. Written on
 * the weave thread (the gate runs inside the first weave's
 * w_target_time_available), read on a diagnostic thread; relaxed is enough for
 * a value that is only ever printed.
 */
std::atomic<int64_t> g_clock_gate_delta_us{0};
std::atomic<bool> g_clock_gate_ran{false};

} // namespace

bool
leia_sr_v2_clock_gate_last_delta(int64_t *out_delta_us)
{
	if (out_delta_us == nullptr || !g_clock_gate_ran.load(std::memory_order_acquire)) {
		return false;
	}
	*out_delta_us = g_clock_gate_delta_us.load(std::memory_order_relaxed);
	return true;
}

bool
leia_sr_v2_clock_gate(SrInstance instance, const char *arm)
{
	uint64_t sr_us = 0;
	const SrResult r = srGetTimeUs(instance, &sr_us);
	if (!SR_SUCCEEDED(r)) {
		U_LOG_W("Leia %s target time: srGetTimeUs failed: %s (%d) - not using absolute "
		        "target time for this weaver",
		        arm, leia_sr_v2_result_str(r), (int)r);
		return false;
	}

	uint64_t our_us = 0;
	if (!qpc_since_boot_us(&our_us)) {
		U_LOG_W("Leia %s target time: QueryPerformanceCounter unavailable - not using "
		        "absolute target time for this weaver",
		        arm);
		return false;
	}

	// Signed, and always logged: "they were both large numbers" is not a
	// verification. The delta IS the measurement.
	const int64_t delta_us = (int64_t)sr_us - (int64_t)our_us;
	const int64_t mag_us = delta_us < 0 ? -delta_us : delta_us;

	// Publish it for leia_sr_v2_clock_gate_last_delta. Recorded here, at the
	// one place it is measured, and deliberately NOT on the two early-return
	// paths above: if either clock could not be read there is no delta, and a
	// diagnostic must be able to tell that apart from a delta of zero.
	g_clock_gate_delta_us.store(delta_us, std::memory_order_relaxed);
	g_clock_gate_ran.store(true, std::memory_order_release);

	if (mag_us > 250000) {
		U_LOG_W("Leia %s target time: srGetTimeUs is NOT our clock - sr %llu us vs our "
		        "QPC-since-boot %llu us, delta %+lld us (> 250 ms). Not using absolute "
		        "target time for this weaver; adaptive setLatency stays in charge",
		        arm, (unsigned long long)sr_us, (unsigned long long)our_us,
		        (long long)delta_us);
		return false;
	}

	if (mag_us > 1000) {
		// Passes the fail-closed gate, but this is not the agreement the two
		// clocks should have: both are QueryPerformanceCounter divided by
		// QueryPerformanceFrequency, so anything past call latency means a
		// different frequency read or a wall-clock leak somewhere.
		U_LOG_W("Leia %s target time: clock-domain agreement WEAKER THAN EXPECTED - "
		        "delta %+lld us (expected tens of us; both sides are QPC/QPF). Engaging "
		        "anyway (under the 250 ms gate), but treat the prediction with suspicion",
		        arm, (long long)delta_us);
		return true;
	}

	U_LOG_W("Leia %s target time: clock gate OK - srGetTimeUs %llu us vs our "
	        "QPC-since-boot %llu us, delta %+lld us",
	        arm, (unsigned long long)sr_us, (unsigned long long)our_us, (long long)delta_us);
	return true;
}

bool
leia_sr_v2_now_us(SrInstance instance, uint64_t *out_now_us, const char *arm, struct leia_sr_v2_warn_latches *w)
{
	uint64_t now_us = 0;
	const SrResult r = srGetTimeUs(instance, &now_us);
	if (!SR_SUCCEEDED(r)) {
		// Once, not per frame -- this sits on the weave path.
		if (w != nullptr && !w->now_failed) {
			U_LOG_W("Leia %s target time: srGetTimeUs failed mid-run: %s (%d) - this weave "
			        "keeps the previous target",
			        arm, leia_sr_v2_result_str(r), (int)r);
			w->now_failed = true;
		}
		return false;
	}
	*out_now_us = now_us;
	return true;
}

bool
leia_sr_v2_qpc_now_us(uint64_t *out_us)
{
	return out_us != nullptr && qpc_since_boot_us(out_us);
}

void
leia_sr_v2_log_target_accepted(const char *arm, uint64_t target_us, uint64_t horizon_us, uint64_t resolved_us)
{
	// ACCEPTANCE SIGNAL ONLY -- never a horizon for our own maths.
	//
	// srWeaverGetLatency reports the horizon the target RESOLVED to, computed
	// inside srWeaverWeave (updateLatencyState + both predict calls), against
	// the SDK's own clock reading at that point -- not the reading our
	// predictors used. It is read here immediately AFTER the weave returns, so
	// it describes THIS weave; a read taken before the weave would describe the
	// previous one. Either way it is evidence that the target was consumed, and
	// nothing else: feeding it back into the horizon estimate would close a loop
	// between our prediction and the SDK's rounding of it.
	const int64_t delta_us = (int64_t)resolved_us - (int64_t)horizon_us;
	U_LOG_W("Leia %s target time: LIVE - target %llu us, horizon asked %llu us, weaver "
	        "resolved %llu us, delta %+lld us (acceptance readback only; never fed back)",
	        arm, (unsigned long long)target_us, (unsigned long long)horizon_us,
	        (unsigned long long)resolved_us, (long long)delta_us);
}

#ifdef DXR_LEIA_HAS_SR_MULTI_VIEWER
static const char *
mv_mode_str(int32_t m)
{
	switch (m) {
	case SR_MULTI_VIEWER_MODE_FOLLOW_CONFIG: return "FOLLOW_CONFIG";
	case SR_MULTI_VIEWER_MODE_OFF: return "OFF";
	case SR_MULTI_VIEWER_MODE_AWARE: return "AWARE";
	case SR_MULTI_VIEWER_MODE_ON: return "ON";
	default: return "?";
	}
}

void
leia_sr_v2_apply_multiviewer(SrWeaver w,
                             enum leia_multi_viewer setting,
                             struct leia_sr_v2_mv_state *st,
                             const char *backend)
{
	if (w == nullptr || st == nullptr) {
		return;
	}
	if (st->weaver != w) {
		// A weaver we have not touched (first weave, or a recreated weaver):
		// it starts at the SDK default, so "follow the system" costs no call.
		st->weaver = w;
		st->applied = SR_MULTI_VIEWER_MODE_FOLLOW_CONFIG;
		st->failed = -1;
		st->on_refused = false;
		st->unsupported = false;
	}
	if (st->unsupported) {
		return;
	}

	SrMultiViewerMode want;
	switch (setting) {
	case LEIA_MULTI_VIEWER_ON: want = SR_MULTI_VIEWER_MODE_ON; break;
	case LEIA_MULTI_VIEWER_OFF: want = SR_MULTI_VIEWER_MODE_OFF; break;
	case LEIA_MULTI_VIEWER_SYSTEM:
	default: want = SR_MULTI_VIEWER_MODE_FOLLOW_CONFIG; break;
	}
	if ((int32_t)want == st->applied || (int32_t)want == st->failed ||
	    (want == SR_MULTI_VIEWER_MODE_ON && st->on_refused)) {
		return;
	}

	st->failed = -1;
	SrResult r = SR_SUCCESS;
	bool threw = false;
	try {
		r = srWeaverSetMultiViewerMode(w, want);
	} catch (...) {
		threw = true;
	}

	if (!threw && SR_SUCCEEDED(r)) {
		st->applied = (int32_t)want;
		U_LOG_W("Leia %s: multi-viewer weave %s", backend, mv_mode_str((int32_t)want));
		return;
	}
	if (!threw && r == SR_ERROR_FUNCTION_UNSUPPORTED) {
		st->unsupported = true;
		U_LOG_W("Leia %s: multi-viewer weave unavailable -- the installed SR runtime predates "
		        "srWeaverSetMultiViewerMode (%s); weaving the primary viewer only",
		        backend, leia_sr_v2_result_str(r));
		return;
	}
	if (!threw && r == SR_ERROR_FEATURE_NOT_SUPPORTED && want == SR_MULTI_VIEWER_MODE_ON) {
		st->on_refused = true;
		U_LOG_W("Leia %s: multi-viewer weave refused by the SR runtime (%s) -- this backend weaves one "
		        "viewer; weaving the primary viewer only",
		        backend, leia_sr_v2_result_str(r));
		return;
	}
	st->failed = (int32_t)want;
	if (threw) {
		U_LOG_W("Leia %s: srWeaverSetMultiViewerMode(%s) threw -- not retried on this weaver", backend,
		        mv_mode_str((int32_t)want));
	} else {
		U_LOG_W("Leia %s: srWeaverSetMultiViewerMode(%s) failed: %s (%d) -- not retried on this weaver",
		        backend, mv_mode_str((int32_t)want), leia_sr_v2_result_str(r), (int)r);
	}
}
#endif // DXR_LEIA_HAS_SR_MULTI_VIEWER

bool
leia_sr_v2_create_instance(double max_time, SrInstance *out_instance)
{
	*out_instance = nullptr;

	const double start_time = (double)GetTickCount64() / 1000.0;
	SrResult last = SR_ERROR_RUNTIME_UNAVAILABLE;

	for (;;) {
		SrInstanceCreateInfo ci{};
		ci.sType = SR_TYPE_INSTANCE_CREATE_INFO;
		ci.pNext = nullptr;
		ci.apiVersion = SR_CURRENT_API_VERSION;
		ci.networkMode = SR_NETWORK_MODE_STANDALONE;

		SrInstance inst = nullptr;
		last = leia_sr_serialized([&] { return srCreateInstance(&ci, &inst); });
		if (SR_SUCCEEDED(last) && inst != nullptr) {
			*out_instance = inst;
			return true;
		}

		// The server may simply be starting up. Anything else is fatal now and
		// will still be fatal in ten seconds, so do not burn the timeout on it.
		if (last != SR_ERROR_RUNTIME_UNAVAILABLE) {
			U_LOG_E("srCreateInstance failed: %s (%d)", leia_sr_v2_result_str(last), (int)last);
			return false;
		}

		U_LOG_D("Waiting for the SR runtime...");
		Sleep(100);

		const double cur_time = (double)GetTickCount64() / 1000.0;
		if ((cur_time - start_time) > max_time) {
			U_LOG_E("SR runtime did not become available within %.1f seconds (last: %s)", max_time,
			        leia_sr_v2_result_str(last));
			return false;
		}
	}
}

bool
leia_sr_v2_initialize(SrInstance instance)
{
	const SrResult r = srInitialize(instance);
	if (!SR_SUCCEEDED(r)) {
		U_LOG_E("srInitialize failed: %s (%d)", leia_sr_v2_result_str(r), (int)r);
		return false;
	}
	return true;
}

namespace {

/*
 * #552: after a primary-display switch SR Service can be left holding no usable
 * device: the panel enumerates without FPC_VERIFIED and srCreateDisplay fails
 * with SR_ERROR_DEVICE_NOT_AVAILABLE until SR Service is restarted. Each session
 * start reads SR's display list fresh, says so once per change, and retries a
 * DEVICE_NOT_AVAILABLE create once after a short wait.
 */

//! Bounded wait before the one srCreateDisplay retry. Session start only (the
//! D3D11 create runs on its async worker; the others are one-shot DP creates
//! that already wait for SR's geometry), never a per-frame path.
constexpr DWORD DEVICE_RETRY_WAIT_MS = 300;

enum sr_device_auth
{
	SR_DEVICE_AUTH_UNKNOWN = 0,  //!< SR's list could not be read, or does not list the bound id
	SR_DEVICE_AUTH_VERIFIED = 1, //!< the panel is listed FPC_VERIFIED
	SR_DEVICE_AUTH_EDID_ONLY = 2, //!< SR lists the panel, but not FPC_VERIFIED
	SR_DEVICE_AUTH_NONE = 3,     //!< SR lists no display at all
};

//! The display scope (bind id, 0 = unbound) the EDID_ONLY WARN was last given
//! for; UINT64_MAX = none outstanding. Keyed, so the unbound "active display"
//! query of a bound create does not clear a bound panel's WARN.
std::atomic<uint64_t> g_edid_only_warned_for{UINT64_MAX};

/*!
 * Read SR's display list FRESH (past the 2 s cache: a display id or its FPC
 * state may have changed since the last session) and classify the panel this
 * create is for: @p bind_display_id, or any SR display when unbound.
 */
sr_device_auth
sr_device_auth_check(uint64_t bind_display_id)
{
	leia_win_sr_enumerate_refresh_next();
	struct leia_win_sr_display displays[LEIA_WIN_SR_MAX_DISPLAYS];
	const int32_t n = leia_win_sr_enumerate_displays(displays, LEIA_WIN_SR_MAX_DISPLAYS);
	if (n < 0) {
		return SR_DEVICE_AUTH_UNKNOWN; // compiled out, SR runtime predates it, or SR unreachable
	}
	bool listed = false;
	bool verified = false;
	for (int32_t i = 0; i < n; i++) {
		if (bind_display_id != 0 && displays[i].display_id != bind_display_id) {
			continue;
		}
		listed = true;
		verified = verified || displays[i].fpc_verified;
	}
	if (!listed) {
		// A bound id SR no longer lists is #480's re-key, not ours to report.
		return n == 0 ? SR_DEVICE_AUTH_NONE : SR_DEVICE_AUTH_UNKNOWN;
	}
	return verified ? SR_DEVICE_AUTH_VERIFIED : SR_DEVICE_AUTH_EDID_ONLY;
}

//! One WARN when the panel becomes EDID_ONLY for this scope, one when it recovers.
void
sr_device_auth_report(sr_device_auth st, uint64_t bind_display_id)
{
	if (st == SR_DEVICE_AUTH_EDID_ONLY) {
		if (g_edid_only_warned_for.exchange(bind_display_id) != bind_display_id) {
			U_LOG_W("SR v2: SR lists the SR panel%s without FPC_VERIFIED -- SR Service has no authenticated "
			        "SR device right now, so this session may run unwoven. Briefly normal after a display is "
			        "connected; if it persists (e.g. after a primary-display switch), restart SR Service (#552)",
			        bind_display_id != 0 ? " this weaver binds" : "");
		}
	} else if (st == SR_DEVICE_AUTH_VERIFIED) {
		uint64_t expected = bind_display_id;
		if (g_edid_only_warned_for.compare_exchange_strong(expected, UINT64_MAX)) {
			U_LOG_W("SR v2: SR lists the SR panel FPC_VERIFIED again (#552)");
		}
	}
}

/*!
 * The body of @ref leia_sr_v2_query_display. @p out_create receives the last
 * srCreateDisplay result, so @ref leia_sr_v2_query_display_bound can tell a
 * dead display id (#567) from every other failure.
 */
bool
query_display_impl(SrInstance instance,
                   void *hwnd,
                   double max_time,
                   uint64_t bind_display_id,
                   struct leia_sr_v2_display_info *out_info,
                   SrResult *out_create)
{
	*out_info = {};
	*out_create = SR_SUCCESS;

	// #552: a session never trusts an earlier session's view of SR's displays.
	sr_device_auth auth = sr_device_auth_check(bind_display_id);
	sr_device_auth_report(auth, bind_display_id);

	SrDisplayCreateInfo ci{};
	ci.sType = SR_TYPE_DISPLAY_CREATE_INFO;
	ci.pNext = nullptr;
	// Zero means "primary SR display", which is what the v1 path used
	// unconditionally (getPrimaryActiveSRDisplay). Passing the window when we
	// have one is strictly better on a multi-display box.
	ci.window = (SrNativeWindowHandle)hwnd;
#ifdef DXR_LEIA_HAS_SR_MULTI_WIN
	// Multi-screen M6: a screen-bound DP asks for ITS display by id, so the
	// geometry below describes that panel whatever window (or none) it has.
	SrDisplayBindingInfo binding{};
	binding.sType = SR_TYPE_DISPLAY_BINDING_INFO;
	binding.pNext = nullptr;
	binding.displayId = bind_display_id;
	if (bind_display_id != 0) {
		ci.pNext = &binding;
	}
#else
	(void)bind_display_id;
#endif

	SrDisplay display = nullptr;
	SrResult cr = leia_sr_serialized([&] { return srCreateDisplay(instance, &ci, &display); });
	if (cr == SR_ERROR_DEVICE_NOT_AVAILABLE) {
		// #552: SR may still be settling a display-topology change. Wait briefly,
		// re-read SR's list (logged when it changed) and try once more.
		U_LOG_W("srCreateDisplay: %s (%d) -- re-enumerating SR displays in %lu ms and retrying once (#552)",
		        leia_sr_v2_result_str(cr), (int)cr, (unsigned long)DEVICE_RETRY_WAIT_MS);
		Sleep(DEVICE_RETRY_WAIT_MS);
		auth = sr_device_auth_check(bind_display_id);
		sr_device_auth_report(auth, bind_display_id);
		display = nullptr;
		cr = leia_sr_serialized([&] { return srCreateDisplay(instance, &ci, &display); });
	}
	*out_create = cr;
	if (!SR_SUCCEEDED(cr) || display == nullptr) {
		U_LOG_E("srCreateDisplay failed: %s (%d)", leia_sr_v2_result_str(cr), (int)cr);
		if (cr == SR_ERROR_DEVICE_NOT_AVAILABLE) {
			U_LOG_E("SR v2: SR Service reports no available SR device after a retry%s -- this session cannot "
			        "weave. Restart SR Service to recover (#552)",
			        auth == SR_DEVICE_AUTH_EDID_ONLY ? " (SR lists the panel without FPC_VERIFIED)"
			        : auth == SR_DEVICE_AUTH_NONE    ? " (SR lists no display)"
			                                         : "");
			leia_win_sr_set_device_unavailable(true);
		}
		return false;
	}
	leia_win_sr_set_device_unavailable(false);

	// Wait for the display to report a non-degenerate location. A display can
	// exist but not yet have geometry while the service is still enumerating,
	// which is why v1 spun on exactly this condition rather than on validity.
	const double start_time = (double)GetTickCount64() / 1000.0;
	bool ready = false;
	SrRecti loc{};

	for (;;) {
		SrBool32 valid = SR_FALSE;
		if (SR_SUCCEEDED(srDisplayIsValid(display, &valid)) && valid == SR_TRUE) {
			if (SR_SUCCEEDED(srDisplayGetLocation(display, &loc))) {
				if ((loc.right - loc.left) != 0 && (loc.bottom - loc.top) != 0) {
					ready = true;
					break;
				}
			}
		}

		U_LOG_D("Waiting for the SR display...");
		Sleep(100);

		const double cur_time = (double)GetTickCount64() / 1000.0;
		if ((cur_time - start_time) > max_time) {
			break;
		}
	}

	if (!ready) {
		U_LOG_E("SR display not ready within %.1f seconds", max_time);
		leia_sr_serialized([&] { return srDestroyDisplay(display); });
		return false;
	}

	out_info->pixel_width = (uint32_t)(loc.right - loc.left);
	out_info->pixel_height = (uint32_t)(loc.bottom - loc.top);
	out_info->screen_left = (int32_t)loc.left;
	out_info->screen_top = (int32_t)loc.top;
#ifdef DXR_LEIA_HAS_SR_MULTI_WIN
	{
		uint64_t id = 0;
		if (SR_SUCCEEDED(srDisplayGetIdentifier(display, &id))) {
			out_info->display_id = id;
		}
	}
#endif

	float width_cm = 0.0f;
	float height_cm = 0.0f;
	const SrResult pr = srDisplayGetPhysicalSize(display, &width_cm, &height_cm);
	if (!SR_SUCCEEDED(pr)) {
		U_LOG_E("srDisplayGetPhysicalSize failed: %s (%d)", leia_sr_v2_result_str(pr), (int)pr);
		leia_sr_serialized([&] { return srDestroyDisplay(display); });
		return false;
	}
	out_info->width_m = width_cm / 100.0f;
	out_info->height_m = height_cm / 100.0f;

	// Per-eye, and the same underlying getter the v1 path uses — see the note on
	// leia_sr_v2_display_info before "simplifying" this by deriving it from the
	// physical resolution.
	int32_t rec_w = 0;
	int32_t rec_h = 0;
	const SrResult rr = srDisplayGetRecommendedTextureSize(display, &rec_w, &rec_h);
	bool have_view = false;
#ifdef SR_HAS_DISPLAY_RECOMMENDED_VIEW_SCALE
	{
		// LeiaSR q4 (2026-11-28): the per-view scale, from the same display config value.
		float sx = 0.0f;
		float sy = 0.0f;
		if (SR_SUCCEEDED(srDisplayGetRecommendedViewScale(display, &sx, &sy)) && sx > 0.0f && sy > 0.0f &&
		    out_info->pixel_width > 0 && out_info->pixel_height > 0) {
			out_info->recommended_view_width = (uint32_t)(sx * (float)out_info->pixel_width + 0.5f);
			out_info->recommended_view_height = (uint32_t)(sy * (float)out_info->pixel_height + 0.5f);
			out_info->recommended_valid = true;
			have_view = true;
			U_LOG_W("SR recommended view: %ux%u per view (scale %.4f x %.4f)", out_info->recommended_view_width,
			        out_info->recommended_view_height, (double)sx, (double)sy);
		}
	}
#endif
	if (!have_view && SR_SUCCEEDED(rr) && rec_w > 0 && rec_h > 0) {
		// Both views side by side since LeiaSR #429 (SR 1.38+); one view before it. A one-view answer
		// has the panel's aspect rather than twice it (the macOS arm's rule).
		bool per_view_already = false;
		if (out_info->pixel_width > 0 && out_info->pixel_height > 0) {
			const double rec_aspect = (double)rec_w / (double)rec_h;
			const double px_aspect = (double)out_info->pixel_width / (double)out_info->pixel_height;
			per_view_already = rec_aspect < 1.5 * px_aspect;
		}
		out_info->recommended_view_width = (uint32_t)(per_view_already ? rec_w : rec_w / 2);
		out_info->recommended_view_height = (uint32_t)rec_h;
		out_info->recommended_valid = true;
		U_LOG_W("SR recommended texture %dx%d (%s) -> %ux%u per view", rec_w, rec_h,
		        per_view_already ? "one view" : "side by side", out_info->recommended_view_width,
		        out_info->recommended_view_height);
	} else if (!have_view) {
		// Leave invalid rather than substituting a guess; the caller has its own
		// fallback and a wrong view size is worse than a missing one.
		U_LOG_W("SR v2 recommended texture unavailable (%s) - caller will fall back",
		        leia_sr_v2_result_str(rr));
	}

	U_LOG_W("SR v2 display: %ux%u px at (%d,%d), physical %.2fcm x %.2fcm = %.4fm x %.4fm", out_info->pixel_width,
	        out_info->pixel_height, out_info->screen_left, out_info->screen_top, (double)width_cm, (double)height_cm,
	        (double)out_info->width_m, (double)out_info->height_m);

	// The geometry is copied out, so the handle has served its purpose. Holding
	// it would mean tracking staleness across display reconfiguration for no
	// benefit — v1 did not hold one either.
	leia_sr_serialized([&] { return srDestroyDisplay(display); });
	return true;
}

//! #567: the dead id the "no replacement" WARN was last given for (0 = none), so it is once per id.
std::atomic<uint64_t> g_rematch_failed_warned{0};
//! #567: the dead id the probe instance was last re-made for (0 = none), so it is re-made once per id.
std::atomic<uint64_t> g_rematch_reset_for{0};

/*!
 * #567: srCreateDisplay refused @p dead with SR_ERROR_DISPLAY_NOT_FOUND. Read
 * SR's lists fresh and find the panel's current id (see
 * @ref leia_win_sr_rematch_display_id); 0 when none is known.
 */
uint64_t
rematch_dead_display(uint64_t dead,
                     const struct leia_win_screen_origin *origin,
                     uint16_t *io_edid_manufacturer,
                     uint16_t *io_edid_product,
                     uint32_t *io_edid_serial,
                     const char *api)
{
	const bool has_memo = io_edid_manufacturer != nullptr && io_edid_product != nullptr && io_edid_serial != nullptr;
	uint16_t edid_manufacturer = has_memo ? *io_edid_manufacturer : 0;
	uint16_t edid_product = has_memo ? *io_edid_product : 0;
	uint32_t edid_serial = has_memo ? *io_edid_serial : 0;

	struct leia_win_sr_display displays[LEIA_WIN_SR_MAX_DISPLAYS];
	leia_win_sr_enumerate_refresh_next();
	int32_t display_count = leia_win_sr_enumerate_displays(displays, LEIA_WIN_SR_MAX_DISPLAYS);
	if (leia_win_sr_display_listed(dead, displays, display_count) &&
	    g_rematch_reset_for.exchange(dead) != dead) {
		// The probe instance lists an id a fresh instance cannot create: its view may
		// predate the SR Service restart or the resume. Read once through a new one.
		U_LOG_W("SR %s per-screen weaver: SR still lists display 0x%016llx that srCreateDisplay cannot find -- "
		        "re-reading SR's displays through a new client (#567)",
		        api, (unsigned long long)dead);
		leia_win_sr_enumerate_reset();
		display_count = leia_win_sr_enumerate_displays(displays, LEIA_WIN_SR_MAX_DISPLAYS);
	}
	leia_win_sr_note_display_edid(dead, displays, display_count, &edid_manufacturer, &edid_product, &edid_serial);
	if (has_memo) {
		*io_edid_manufacturer = edid_manufacturer;
		*io_edid_product = edid_product;
		*io_edid_serial = edid_serial;
	}
	struct leia_win_sr_monitor monitors[LEIA_WIN_SR_MAX_MONITORS];
	const int32_t monitor_count =
	    display_count >= 0 ? leia_win_sr_enumerate_monitors(monitors, LEIA_WIN_SR_MAX_MONITORS) : -1;
	const bool has_origin = origin != nullptr && origin->bound;
	const int32_t left = has_origin ? origin->left : 0;
	const int32_t top = has_origin ? origin->top : 0;
	const uint64_t id = leia_win_sr_rematch_display_id(dead, has_origin, left, top, edid_manufacturer, edid_product,
	                                                   edid_serial, displays, display_count, monitors, monitor_count);
	if (id != 0) {
		g_rematch_failed_warned.store(0);
		g_rematch_reset_for.store(0);
		U_LOG_W("SR %s per-screen weaver: srCreateDisplay cannot find SR display 0x%016llx; re-matched the panel "
		        "at (%d,%d) (edid=0x%04X/0x%04X) to SR display 0x%016llx -- binding that (#567)",
		        api, (unsigned long long)dead, left, top, edid_manufacturer, edid_product,
		        (unsigned long long)id);
	} else if (g_rematch_failed_warned.exchange(dead) != dead) {
		U_LOG_W("SR %s per-screen weaver: srCreateDisplay cannot find SR display 0x%016llx and SR lists no "
		        "other display for the panel at (%d,%d) (edid=0x%04X/0x%04X; %d SR display(s)) -- the weaver is "
		        "not created; every later create attempt re-reads SR's displays (#567)",
		        api, (unsigned long long)dead, left, top, edid_manufacturer, edid_product, (int)display_count);
	}
	return id;
}

} // namespace

bool
leia_sr_v2_query_display(SrInstance instance,
                         void *hwnd,
                         double max_time,
                         uint64_t bind_display_id,
                         struct leia_sr_v2_display_info *out_info)
{
	SrResult cr = SR_SUCCESS;
	return query_display_impl(instance, hwnd, max_time, bind_display_id, out_info, &cr);
}

bool
leia_sr_v2_query_display_bound(SrInstance instance,
                               void *hwnd,
                               double max_time,
                               uint64_t *io_bind_display_id,
                               const struct leia_win_screen_origin *origin,
                               uint16_t *io_edid_manufacturer,
                               uint16_t *io_edid_product,
                               uint32_t *io_edid_serial,
                               const char *api,
                               struct leia_sr_v2_display_info *out_info)
{
	const uint64_t bound = *io_bind_display_id;
	SrResult cr = SR_SUCCESS;
	if (query_display_impl(instance, hwnd, max_time, bound, out_info, &cr)) {
		return true;
	}
	if (bound == 0 || cr != SR_ERROR_DISPLAY_NOT_FOUND) {
		return false;
	}
	const uint64_t id =
	    rematch_dead_display(bound, origin, io_edid_manufacturer, io_edid_product, io_edid_serial, api);
	if (id == 0) {
		return false;
	}
	*io_bind_display_id = id;
	return query_display_impl(instance, hwnd, max_time, id, out_info, &cr);
}

uint64_t
leia_sr_v2_current_display_id(uint64_t bound,
                              const struct leia_win_screen_origin *origin,
                              uint16_t *io_edid_manufacturer,
                              uint16_t *io_edid_product,
                              uint32_t *io_edid_serial,
                              const char *api)
{
	if (bound == 0) {
		return bound;
	}
	// Read SR as it is now, not up to 2 s ago: when the FPC pairs, the #468 wake can come
	// while the cache still holds the list with the old id. This runs once per create
	// attempt (a 5 s retry or a wake), so the extra read is cheap. The enumerations
	// return -1 when the SDK or the installed SR runtime lacks them.
	leia_win_sr_enumerate_refresh_next();
	struct leia_win_sr_display displays[LEIA_WIN_SR_MAX_DISPLAYS];
	const int32_t display_count = leia_win_sr_enumerate_displays(displays, LEIA_WIN_SR_MAX_DISPLAYS);
	const bool has_memo = io_edid_manufacturer != nullptr && io_edid_product != nullptr && io_edid_serial != nullptr;
	uint16_t edid_manufacturer = has_memo ? *io_edid_manufacturer : 0;
	uint16_t edid_product = has_memo ? *io_edid_product : 0;
	uint32_t edid_serial = has_memo ? *io_edid_serial : 0;
	leia_win_sr_note_display_edid(bound, displays, display_count, &edid_manufacturer, &edid_product, &edid_serial);
	if (has_memo) {
		*io_edid_manufacturer = edid_manufacturer;
		*io_edid_product = edid_product;
		*io_edid_serial = edid_serial;
	}
	struct leia_win_sr_monitor monitors[LEIA_WIN_SR_MAX_MONITORS];
	const int32_t monitor_count =
	    display_count >= 0 ? leia_win_sr_enumerate_monitors(monitors, LEIA_WIN_SR_MAX_MONITORS) : -1;
	const bool has_origin = origin != nullptr && origin->bound;
	const int32_t left = has_origin ? origin->left : 0;
	const int32_t top = has_origin ? origin->top : 0;
	const uint64_t id = leia_win_sr_rebind_display_id(bound, has_origin, left, top, edid_manufacturer, edid_product,
	                                                  edid_serial, displays, display_count, monitors, monitor_count);
	if (id != bound) {
		U_LOG_W("SR %s per-screen weaver: SR no longer lists display 0x%016llx; the panel at (%d,%d) "
		        "(edid=0x%04X/0x%04X) is now SR display 0x%016llx (SR re-keys a panel when its FPC pairs) — "
		        "binding that (#480)",
		        api, (unsigned long long)bound, left, top, edid_manufacturer, edid_product,
		        (unsigned long long)id);
	}
	return id;
}

#ifdef DXR_LEIA_HAS_SR_MULTI_WIN
/*!
 * SrDisplayUserPresenceCapabilities::displayUserPresenceEvent (SR event 20,
 * struct tag 32, LeiaSR q4 line), in a query of its OWN: whatever an older
 * runtime makes of a tag it does not know, it cannot cost the routing /
 * binding answer of the caller. A runtime that does not know the struct
 * leaves it untouched (0 = not supported). An SDK that predates it
 * (no DXR_LEIA_HAS_SR_USER_PRESENCE) answers "not supported" without asking.
 */
static bool
query_user_presence_cap(SrInstance instance)
{
#ifdef DXR_LEIA_HAS_SR_USER_PRESENCE
	SrDisplayUserPresenceCapabilities presence_caps{};
	presence_caps.sType = SR_TYPE_DISPLAY_USER_PRESENCE_CAPABILITIES;
	presence_caps.pNext = nullptr;
	presence_caps.displayUserPresenceEvent = SR_FALSE;
	SrRuntimeCapabilities caps{};
	caps.sType = SR_TYPE_RUNTIME_CAPABILITIES;
	caps.pNext = &presence_caps;
	const SrResult r = leia_sr_serialized([&] { return srGetRuntimeCapabilities(instance, &caps); });
	return SR_SUCCEEDED(r) && presence_caps.displayUserPresenceEvent == SR_TRUE;
#else
	(void)instance;
	return false;
#endif
}
#endif

void
leia_sr_v2_query_multi_caps(SrInstance instance, struct leia_win_sr_multi_caps *out)
{
	memset(out, 0, sizeof(*out));
#ifdef DXR_LEIA_HAS_SR_MULTI_WIN
	if (instance == nullptr) {
		return;
	}
	SrDisplayBindingCapabilities bind_caps{};
	bind_caps.sType = SR_TYPE_DISPLAY_BINDING_CAPABILITIES;
#ifdef DXR_LEIA_HAS_SR_LENS_BINDING
	// SR D3: lens per device (tag 27), chained after the binding caps. A
	// runtime that predates it leaves the struct untouched (lensPerDevice 0).
	SrLensBindingCapabilities lens_caps{};
	lens_caps.sType = SR_TYPE_LENS_BINDING_CAPABILITIES;
	bind_caps.pNext = &lens_caps;
#ifdef DXR_LEIA_HAS_SR_TRACKER_BINDING
	// SR D4: tracker per device (tag 28), chained after the lens caps.
	SrEyeTrackerBindingCapabilities et_caps{};
	et_caps.sType = SR_TYPE_EYE_TRACKER_BINDING_CAPABILITIES;
	lens_caps.pNext = &et_caps;
#endif
#endif
	SrWeaverRoutingCapabilities route_caps{};
	route_caps.sType = SR_TYPE_WEAVER_ROUTING_CAPABILITIES;
	route_caps.pNext = &bind_caps;
	SrRuntimeCapabilities caps{};
	caps.sType = SR_TYPE_RUNTIME_CAPABILITIES;
	caps.pNext = &route_caps;
	const SrResult r = leia_sr_serialized([&] { return srGetRuntimeCapabilities(instance, &caps); });
	if (SR_FAILED(r)) {
		U_LOG_W("SR v2: srGetRuntimeCapabilities failed: %s (%d) — per-screen weaver plan stays SDK-default",
		        leia_sr_v2_result_str(r), (int)r);
		return;
	}
	out->known = true;
	out->external_routing = route_caps.externalRouting != SR_FALSE;
	out->keep_drag_snap = (route_caps.supportedFlags & SR_WEAVER_ROUTING_KEEP_DRAG_SNAP_BIT) != 0;
	out->display_binding = bind_caps.displayBinding != SR_FALSE;
	out->max_bound_displays = bind_caps.maxBoundDisplays;
	out->display_user_presence = query_user_presence_cap(instance);
#ifdef DXR_LEIA_HAS_SR_LENS_BINDING
	out->lens_per_device = lens_caps.lensPerDevice != SR_FALSE;
#ifdef DXR_LEIA_HAS_SR_TRACKER_BINDING
	out->eye_tracker_per_device = et_caps.eyeTrackerPerDevice != SR_FALSE;
#endif
#endif
#else
	(void)instance;
#endif
}

void
leia_sr_v2_create_lens(SrInstance instance, uint64_t bind_display_id, SrLens *out_lens)
{
	*out_lens = nullptr;

	SrLensCreateInfo ci{};
	ci.sType = SR_TYPE_LENS_CREATE_INFO;
	ci.pNext = nullptr;
	ci.admin = SR_FALSE;
#ifdef DXR_LEIA_HAS_SR_MULTI_WIN
	// SR D3: a lens bound to a display drives that display's FPC. The
	// runtime refuses the bind on a non-active display unless it reports
	// lensPerDevice (the caller gates on that), and falls back to the active
	// display's lens for an active-display bind on an older service.
	SrDisplayBindingInfo binding{};
	binding.sType = SR_TYPE_DISPLAY_BINDING_INFO;
	binding.pNext = nullptr;
	binding.displayId = bind_display_id;
	if (bind_display_id != 0) {
		ci.pNext = &binding;
	}
#else
	(void)bind_display_id;
#endif

	SrLens lens = nullptr;
	const SrResult r = leia_sr_serialized([&] { return srCreateLens(instance, &ci, &lens); });
	if (SR_SUCCEEDED(r) && lens != nullptr) {
		*out_lens = lens;
		if (bind_display_id != 0) {
			U_LOG_W("SR v2 lens created, bound to display 0x%016llx", (unsigned long long)bind_display_id);
		} else {
			U_LOG_W("SR v2 lens created");
		}
		return;
	}

	// Not fatal: a display without a switchable lens is a supported
	// configuration, and the caller degrades to "cannot switch 2D/3D".
	U_LOG_W("SR v2 lens not available (%s) - 2D/3D switching disabled", leia_sr_v2_result_str(r));
}


/* ------------------------------------------------------------------ *
 * Multi-screen M0 -- SR display enumeration for probe_displays
 * (leia_display_claims_win.h). Windows twin of the Linux arm's
 * leia_lnx_sr_enumerate_displays().
 *
 * Differences from Linux, and why:
 *  - Linux reads the LIVE weaver context and never creates one just to
 *    probe. On Windows every DP owns its own SrInstance and a headless
 *    caller (displayxr-cli, the service before any session) has none, so
 *    the probe keeps ONE process-wide instance of its own. It is created
 *    lazily, NEVER srInitialize'd (rt_EnumerateDisplays needs only a valid
 *    instance; initialise would start trackers -- confirmed with the SR
 *    session 2026-10-07), in NON_BLOCKING_CLIENT mode so a stopped SR
 *    Service cannot block the registry refresh, and torn down on plug-in
 *    destroy.
 *  - A 2 s cache: the runtime re-runs probe_displays per registry refresh
 *    and at ~1 Hz while a panel is unidentified (runtime#1722).
 *  - HMONITORs and EDID_ONLY displayIds are NOT stable across display-config
 *    events (the EDID_ONLY id is a hash until the FPC pairs it), so nothing
 *    here persists beyond the cache TTL; M5/M6 must re-resolve from the
 *    claim table, not remember a displayId.
 *  - #483: when the FPC pairs, SR re-keys an EDID_ONLY panel with no OS
 *    display event, so the runtime would keep its EDID_ONLY claim. Each read
 *    compares with the last list that held an EDID_ONLY panel (g_auth_watch)
 *    and asks the runtime for a claim sweep on the change, at most once per
 *    LEIA_WIN_SR_RESCAN_MIN_INTERVAL_MS (a flapping FPC); a poll keeps
 *    reading while a panel is EDID_ONLY. The macOS arm does the same
 *    (leia_sr_macos.m).
 * ------------------------------------------------------------------ */

#ifdef DXR_LEIA_HAS_SR_DISPLAY_ENUM

#include "leia_display_claims_win.h"
#include "leia_platform_state.h"
#include "os/os_time.h"

#include <sr/sr_display.h>

#include <mutex>
#include <stdio.h>
#include <thread>

namespace {

SRWLOCK g_enum_lock = SRWLOCK_INIT;
SrInstance g_probe_instance = nullptr;
bool g_enum_unsupported = false; // installed SR runtime predates slot 106: final for this process
bool g_caps_logged = false;
bool g_probe_external_routing = false; // L4: latched by log_caps_once_locked
//! #446: -1 = not asked yet (or no instance could be made), 0 = no, 1 = yes.
//! Runtime-wide, so it survives probe-instance drops; reset on shutdown.
int g_multi_viewer_weave = -1;
uint64_t g_last_create_fail_ns = 0;

struct leia_win_sr_display g_cache[LEIA_WIN_SR_MAX_DISPLAYS];
int32_t g_cache_count = -1;
uint64_t g_cache_ns = 0;
//! #480: the next read refreshes even inside the TTL (leia_win_sr_enumerate_refresh_next).
bool g_force_refresh = false;
uint64_t g_logged_fingerprint = 0;

// --- #483: SR authenticating a panel it listed EDID_ONLY ---------------------
//! The runtime's request_display_rescan (leia_win_sr_set_rescan_listener); NULL = none.
std::atomic<void (*)(const char *)> g_rescan_fn{nullptr};
//! The last list that held an EDID_ONLY display. Unlike g_cache, a failed read
//! does not drop it, so the EDID_ONLY -> FPC_VERIFIED change is seen across one.
struct leia_win_sr_auth_watch g_auth_watch = {};
//! refresh_locked saw SR authenticate a panel; the caller serves it outside g_enum_lock.
bool g_rescan_due = false;

constexpr uint64_t CACHE_TTL_NS = 2000000000ull;        // 2 s
constexpr uint64_t CREATE_RETRY_NS = 2000000000ull;     // after a failed srCreateInstance
constexpr double CREATE_MAX_WAIT_S = 0.25;              // non-blocking mode: one or two spins at most
//! #483: the poll's period while SR lists a panel EDID_ONLY. SR retries a failed FPC
//! authentication with a 1-30 s backoff (47 s after the replug on the G16), so 1 s
//! costs at most a second; after AUTH_POLL_SLOW_AFTER_MS a panel that does not
//! authenticate (its FPC cable out) is read every AUTH_POLL_SLOW_MS instead.
constexpr DWORD AUTH_POLL_MS = 1000;
constexpr DWORD AUTH_POLL_SLOW_MS = 5000;
constexpr uint64_t AUTH_POLL_SLOW_AFTER_MS = 120000;

void
probe_instance_drop_locked()
{
	if (g_probe_instance != nullptr) {
		leia_sr_serialized([&] { return srDestroyInstance(g_probe_instance); });
		g_probe_instance = nullptr;
	}
	g_caps_logged = false;
}

bool
probe_instance_ensure_locked(uint64_t now_ns)
{
	if (g_probe_instance != nullptr) {
		return true;
	}
	if (g_last_create_fail_ns != 0 && now_ns - g_last_create_fail_ns < CREATE_RETRY_NS) {
		return false;
	}
	// Delay-loaded SR client DLLs must be bound before ANY SR call.
	if (leia_sr_client_bind() != LEIA_SR_BIND_OK) {
		g_last_create_fail_ns = now_ns;
		return false;
	}

	const double start_s = (double)GetTickCount64() / 1000.0;
	for (;;) {
		SrInstanceCreateInfo ci{};
		ci.sType = SR_TYPE_INSTANCE_CREATE_INFO;
		ci.pNext = nullptr;
		ci.apiVersion = SR_CURRENT_API_VERSION;
		ci.networkMode = SR_NETWORK_MODE_NON_BLOCKING_CLIENT;

		SrInstance inst = nullptr;
		const SrResult r = leia_sr_serialized([&] { return srCreateInstance(&ci, &inst); });
		if (SR_SUCCEEDED(r) && inst != nullptr) {
			g_probe_instance = inst;
			g_last_create_fail_ns = 0;
			U_LOG_W("leia_plugin: SR display-enumeration probe instance created (non-blocking client, "
			        "never initialised)");
			return true;
		}
		if (r != SR_ERROR_RUNTIME_UNAVAILABLE ||
		    ((double)GetTickCount64() / 1000.0 - start_s) > CREATE_MAX_WAIT_S) {
			static SrResult logged = SR_SUCCESS;
			if (logged != r) {
				logged = r;
				U_LOG_W("leia_plugin: SR display-enumeration probe instance unavailable: %s (%d) -- "
				        "claims fall back to the frozen EDID table",
				        leia_sr_v2_result_str(r), (int)r);
			}
			g_last_create_fail_ns = now_ns;
			return false;
		}
		Sleep(50);
	}
}

/*! Capability query, once per instance: the phase A/C structs M6 will chain
 *  (routing EXTERNAL, binding by displayId). Logged for bring-up. */
void
log_caps_once_locked()
{
	if (g_caps_logged) {
		return;
	}
	g_caps_logged = true;

	SrDisplayBindingCapabilities bind_caps{};
	bind_caps.sType = SR_TYPE_DISPLAY_BINDING_CAPABILITIES;
	SrWeaverRoutingCapabilities route_caps{};
	route_caps.sType = SR_TYPE_WEAVER_ROUTING_CAPABILITIES;
	route_caps.pNext = &bind_caps;
	SrRuntimeCapabilities caps{};
	caps.sType = SR_TYPE_RUNTIME_CAPABILITIES;
	caps.pNext = &route_caps;
	const SrResult r = leia_sr_serialized([&] { return srGetRuntimeCapabilities(g_probe_instance, &caps); });
	if (SR_FAILED(r)) {
		U_LOG_W("leia_plugin: srGetRuntimeCapabilities failed: %s (%d)", leia_sr_v2_result_str(r), (int)r);
		return;
	}
	g_probe_external_routing = route_caps.externalRouting != SR_FALSE;
	U_LOG_W("leia_plugin: SR multi-display caps: externalRouting=%u routingFlags=0x%llx displayBinding=%u "
	        "maxBoundDisplays=%u",
	        (unsigned)route_caps.externalRouting, (unsigned long long)route_caps.supportedFlags,
	        (unsigned)bind_caps.displayBinding, (unsigned)bind_caps.maxBoundDisplays);
}

void
from_descriptor(const SrDisplayDescriptor &d, struct leia_win_sr_display &out)
{
	memset(&out, 0, sizeof(out));
	out.display_id = d.displayId;
	out.fpc_verified = d.confidence == SR_DISPLAY_CONFIDENCE_FPC_VERIFIED;
	if (out.fpc_verified) {
		snprintf(out.serial, sizeof(out.serial), "%.*s", (int)sizeof(d.serial), d.serial);
	}
	snprintf(out.product_code, sizeof(out.product_code), "%.*s", (int)sizeof(d.productCode) - 1, d.productCode);
	out.manufacturer_id = leia_win_pnp_to_manufacturer_id(d.edidVendor);
	out.product_id = d.edidProduct;
	out.edid_serial = d.edidSerial;
	out.left = (int32_t)d.location.left;
	out.top = (int32_t)d.location.top;
	out.location_is_desktop_global = d.locationIsDesktopGlobal == SR_TRUE;
	out.native_w = d.nativeWidth > 0 ? (uint32_t)d.nativeWidth : 0;
	out.native_h = d.nativeHeight > 0 ? (uint32_t)d.nativeHeight : 0;
	out.refresh_hz = d.refreshHz;
	out.width_mm = d.physicalWidthCm > 0.0f ? (uint32_t)(d.physicalWidthCm * 10.0f + 0.5f) : 0;
	out.height_mm = d.physicalHeightCm > 0.0f ? (uint32_t)(d.physicalHeightCm * 10.0f + 0.5f) : 0;
	snprintf(out.device_name, sizeof(out.device_name), "%.*s", (int)sizeof(d.connector), d.connector);
	out.hmonitor = d.platformHandle;
}

uint64_t
fingerprint(const struct leia_win_sr_display *v, int32_t n)
{
	// FNV-1a over the fields a claim depends on, so the WARN fires once per
	// change of the answer rather than once per 2 s refresh.
	uint64_t h = 1469598103934665603ull;
	auto mix = [&h](const void *p, size_t len) {
		const uint8_t *b = (const uint8_t *)p;
		for (size_t i = 0; i < len; i++) {
			h ^= b[i];
			h *= 1099511628211ull;
		}
	};
	mix(&n, sizeof(n));
	for (int32_t i = 0; i < n; i++) {
		mix(&v[i].display_id, sizeof(v[i].display_id));
		mix(&v[i].fpc_verified, sizeof(v[i].fpc_verified));
		mix(v[i].serial, strlen(v[i].serial));
		mix(&v[i].manufacturer_id, sizeof(v[i].manufacturer_id));
		mix(&v[i].product_id, sizeof(v[i].product_id));
		mix(&v[i].left, sizeof(v[i].left));
		mix(&v[i].top, sizeof(v[i].top));
		mix(&v[i].location_is_desktop_global, sizeof(v[i].location_is_desktop_global));
	}
	return h;
}

/*! @return true when the cache now holds a fresh answer. */
bool
refresh_locked(uint64_t now_ns)
{
	uint32_t count = 0;
	SrResult r = leia_sr_serialized([&] { return srEnumerateDisplays(g_probe_instance, &count, nullptr); });
	if (SR_FAILED(r)) {
		if (r == SR_ERROR_FUNCTION_UNSUPPORTED || r == SR_ERROR_FEATURE_NOT_SUPPORTED) {
			// The installed SR runtime predates slot 106 (or cannot enumerate
			// here). Final for this process: the frozen-table path takes over.
			U_LOG_W("leia_plugin: srEnumerateDisplays not available on the installed SR runtime (%s) -- "
			        "claims use the frozen EDID table",
			        leia_sr_v2_result_str(r));
			g_enum_unsupported = true;
			probe_instance_drop_locked();
			return false;
		}
		// Anything else (service restarted under us, handle gone): drop the
		// instance so the next refresh recreates it; keep no stale answer.
		U_LOG_W("leia_plugin: srEnumerateDisplays (count) failed: %s (%d) -- probe instance dropped",
		        leia_sr_v2_result_str(r), (int)r);
		probe_instance_drop_locked();
		g_cache_count = -1;
		return false;
	}

	SrDisplayDescriptor descs[LEIA_WIN_SR_MAX_DISPLAYS];
	if (count > LEIA_WIN_SR_MAX_DISPLAYS) {
		count = LEIA_WIN_SR_MAX_DISPLAYS;
	}
	for (uint32_t i = 0; i < count; i++) {
		descs[i] = SrDisplayDescriptor{};
		descs[i].sType = SR_TYPE_DISPLAY_DESCRIPTOR;
	}
	if (count > 0) {
		r = leia_sr_serialized([&] { return srEnumerateDisplays(g_probe_instance, &count, descs); });
		if (SR_FAILED(r)) { // SR_INCOMPLETE is a success code: keep the first `count`
			U_LOG_W("leia_plugin: srEnumerateDisplays failed: %s (%d) -- probe instance dropped",
			        leia_sr_v2_result_str(r), (int)r);
			probe_instance_drop_locked();
			g_cache_count = -1;
			return false;
		}
	}

	struct leia_win_sr_display fresh[LEIA_WIN_SR_MAX_DISPLAYS];
	for (uint32_t i = 0; i < count; i++) {
		from_descriptor(descs[i], fresh[i]);
	}
	const uint64_t fp = fingerprint(fresh, (int32_t)count);
	if (fp != g_logged_fingerprint) {
		g_logged_fingerprint = fp;
		U_LOG_W("leia_plugin: SR enumerates %u display(s):", count);
		for (uint32_t i = 0; i < count; i++) {
			const struct leia_win_sr_display &s = fresh[i];
			U_LOG_W("leia_plugin:   SR display #%u id=0x%016llx %s serial='%s' product=%s edid=0x%04X/0x%04X/%u "
			        "at (%d,%d)%s %ux%u %.2f Hz device='%s' hmonitor=0x%llx",
			        i, (unsigned long long)s.display_id, s.fpc_verified ? "FPC_VERIFIED" : "EDID_ONLY",
			        s.serial, s.product_code, s.manufacturer_id, s.product_id, s.edid_serial, s.left, s.top,
			        s.location_is_desktop_global ? "" : " (not desktop-global)", s.native_w, s.native_h,
			        (double)s.refresh_hz, s.device_name, (unsigned long long)s.hmonitor);
		}
	}
	// #483: whoever reads the list sees SR authenticate a panel (the poll, a DP's
	// create attempt, a sweep); enumerate_serve tells the runtime.
	const bool was_held = g_auth_watch.held;
	if (leia_win_sr_auth_watch_feed(&g_auth_watch, fresh, (int32_t)count, now_ns / 1000000ull)) {
		g_rescan_due = true;
	}
	if (g_auth_watch.held && !was_held) {
		U_LOG_W("leia_plugin: SR authenticated a panel again within %u s of the last claim sweep request -- "
		        "asking once %u s have passed (#483)",
		        LEIA_WIN_SR_RESCAN_MIN_INTERVAL_MS / 1000u, LEIA_WIN_SR_RESCAN_MIN_INTERVAL_MS / 1000u);
	}

	memcpy(g_cache, fresh, count * sizeof(fresh[0]));
	g_cache_count = (int32_t)count;
	g_cache_ns = now_ns;
	return true;
}

/* ------------------------------------------------------------------ *
 * #483: the authentication poll. Runs while SR lists a panel EDID_ONLY (and
 * for LEIA_WIN_SR_AUTH_GRACE_MS after, or while a sweep request is held for
 * the interval) and the runtime gave a rescan listener; reads SR's list fresh
 * every AUTH_POLL_MS, so refresh_locked sees the EDID_ONLY -> FPC_VERIFIED
 * change even with no app, DP or sweep reading it. Exits once nothing is
 * pending. Detached, like the readiness watcher. The runtime does not call
 * destroy on Windows today (it releases claim-only plug-in instances on other
 * platforms only), so nothing stops a running poll before the process exits.
 * For a host that does call it, shutdown signals g_auth_poll_stop, waits on
 * g_auth_poll_done and latches until the next negotiate hands over a listener
 * again.
 * ------------------------------------------------------------------ */

std::mutex g_auth_poll_mu; // guards the three flags below and the start/exit decision
bool g_auth_poll_running = false;
bool g_auth_poll_shutdown = false;
bool g_auth_poll_start_failed_logged = false;
HANDLE g_auth_poll_stop = nullptr; // manual-reset
HANDLE g_auth_poll_done = nullptr; // manual-reset

void
auth_poll_body();

//! Caller holds g_auth_poll_mu. Logs the first failure only.
void
auth_poll_start_failed_locked(const char *what)
{
	if (!g_auth_poll_start_failed_logged) {
		g_auth_poll_start_failed_logged = true;
		U_LOG_E("leia_plugin: %s -- no SR authentication poll; a panel SR authenticates after the runtime's "
		        "follow-up sweeps is claimed only at the next display event (#483)",
		        what);
	}
}

void
auth_poll_start()
{
	std::lock_guard<std::mutex> lk(g_auth_poll_mu);
	if (g_auth_poll_running || g_auth_poll_shutdown) {
		return;
	}
	if (g_auth_poll_stop == nullptr) {
		g_auth_poll_stop = CreateEventA(nullptr, TRUE, FALSE, nullptr);
	}
	if (g_auth_poll_done == nullptr) {
		g_auth_poll_done = CreateEventA(nullptr, TRUE, FALSE, nullptr);
	}
	if (g_auth_poll_stop == nullptr || g_auth_poll_done == nullptr) {
		auth_poll_start_failed_locked("CreateEvent failed");
		return;
	}
	ResetEvent(g_auth_poll_stop);
	ResetEvent(g_auth_poll_done);
	g_auth_poll_running = true;
	try {
		std::thread([]() { auth_poll_body(); }).detach();
	} catch (...) {
		// std::system_error (no thread or memory left): leave the flag clear,
		// so the next read tries again.
		g_auth_poll_running = false;
		SetEvent(g_auth_poll_done);
		auth_poll_start_failed_locked("the poll thread could not be started");
		return;
	}
	U_LOG_W("leia_plugin: SR lists a panel EDID_ONLY (FPC not authenticated yet) -- polling srEnumerateDisplays "
	        "every %lu ms until it is, then asking the runtime for a claim sweep (#483)",
	        (unsigned long)AUTH_POLL_MS);
}

/*!
 * After a read, outside g_enum_lock: tell the runtime when refresh_locked saw
 * SR authenticate a panel, and keep the poll going while a panel is pending.
 */
void
enumerate_serve(bool due, bool pending)
{
	auto fn = g_rescan_fn.load();
	if (due) {
		// SR's monitor join is read by the sweep too; it may still name the
		// EDID_ONLY id inside the cache TTL.
		leia_win_sr_enumerate_refresh_next();
		if (fn != nullptr) {
			U_LOG_W("leia_plugin: SR authenticated a panel (EDID_ONLY -> FPC_VERIFIED) -- asking the runtime for "
			        "a claim sweep (#483)");
			fn("leia-sr: SR panel authenticated (EDID_ONLY -> FPC_VERIFIED)");
		}
	}
	if (pending && fn != nullptr) {
		auth_poll_start();
	}
}

void
auth_poll_body()
{
	const uint64_t since_ms = GetTickCount64();
	for (;;) {
		const DWORD wait_ms =
		    GetTickCount64() - since_ms < AUTH_POLL_SLOW_AFTER_MS ? AUTH_POLL_MS : AUTH_POLL_SLOW_MS;
		if (WaitForSingleObject(g_auth_poll_stop, wait_ms) == WAIT_OBJECT_0) {
			break;
		}
		AcquireSRWLockExclusive(&g_enum_lock);
		// A stop whose bounded wait ran out: do not make the probe instance
		// again after shutdown dropped it.
		if (WaitForSingleObject(g_auth_poll_stop, 0) == WAIT_OBJECT_0) {
			ReleaseSRWLockExclusive(&g_enum_lock);
			break;
		}
		const uint64_t now_ns = os_monotonic_get_ns();
		if (!g_enum_unsupported && probe_instance_ensure_locked(now_ns)) {
			(void)refresh_locked(now_ns);
		}
		const bool due = g_rescan_due;
		g_rescan_due = false;
		ReleaseSRWLockExclusive(&g_enum_lock);
		enumerate_serve(due, false);

		// Exit under g_auth_poll_mu, reading the watch under g_enum_lock inside
		// it: a read that makes a panel pending after this check starts the
		// poll again, because it finds g_auth_poll_running false.
		std::lock_guard<std::mutex> lk(g_auth_poll_mu);
		AcquireSRWLockShared(&g_enum_lock);
		const bool pending = leia_win_sr_auth_watch_pending(&g_auth_watch) && !g_enum_unsupported;
		ReleaseSRWLockShared(&g_enum_lock);
		if (!pending) {
			g_auth_poll_running = false;
			SetEvent(g_auth_poll_done);
			return;
		}
	}
	std::lock_guard<std::mutex> lk(g_auth_poll_mu);
	g_auth_poll_running = false;
	SetEvent(g_auth_poll_done);
}

//! Stop the poll for good and wait for it (bounded, as for the readiness watcher). Not under g_enum_lock.
void
auth_poll_stop()
{
	bool wait = false;
	{
		std::lock_guard<std::mutex> lk(g_auth_poll_mu);
		g_auth_poll_shutdown = true; // no restart can reset the events under the wait below
		if (g_auth_poll_running && g_auth_poll_stop != nullptr) {
			SetEvent(g_auth_poll_stop);
			wait = true;
		}
	}
	if (wait) {
		(void)WaitForSingleObject(g_auth_poll_done, 2500);
	}
}

} // namespace

extern "C" bool
leia_win_sr_probe_external_routing(void)
{
	AcquireSRWLockShared(&g_enum_lock);
	const bool r = g_probe_external_routing;
	ReleaseSRWLockShared(&g_enum_lock);
	return r;
}

#ifdef DXR_LEIA_HAS_SR_MULTI_VIEWER
namespace {

/*!
 * #446: SrMultiViewerCapabilities in a srGetRuntimeCapabilities query of its
 * OWN (same reasoning as query_user_presence_cap): whatever an older runtime
 * makes of a structure tag it does not know, it cannot cost the routing /
 * binding answers. An older runtime leaves the struct untouched, so
 * multiViewerWeave stays SR_FALSE and the MULTI_VIEWER setting is ignored.
 *
 * @return 1 / 0 for an SR answer, -1 when the query itself failed.
 */
int
query_multi_viewer_weave_locked()
{
	try {
		SrMultiViewerCapabilities mv_caps{};
		mv_caps.sType = SR_TYPE_MULTI_VIEWER_CAPABILITIES;
		mv_caps.pNext = nullptr;
		mv_caps.viewerTracker = SR_FALSE;
		mv_caps.multiViewerWeave = SR_FALSE;
		mv_caps.supportedModes = 0;
		mv_caps.configWritable = SR_FALSE;
		SrRuntimeCapabilities caps{};
		caps.sType = SR_TYPE_RUNTIME_CAPABILITIES;
		caps.pNext = &mv_caps;
		const SrResult r = leia_sr_serialized([&] { return srGetRuntimeCapabilities(g_probe_instance, &caps); });
		if (SR_FAILED(r)) {
			U_LOG_W("leia_plugin: srGetRuntimeCapabilities (multi-viewer) failed: %s (%d) -- MULTI_VIEWER "
			        "setting ignored",
			        leia_sr_v2_result_str(r), (int)r);
			return -1;
		}
		U_LOG_W("leia_plugin: SR multi-viewer caps: viewerTracker=%u multiViewerWeave=%u supportedModes=0x%x "
		        "configWritable=%u",
		        (unsigned)mv_caps.viewerTracker, (unsigned)mv_caps.multiViewerWeave,
		        (unsigned)mv_caps.supportedModes, (unsigned)mv_caps.configWritable);
		return mv_caps.multiViewerWeave == SR_TRUE ? 1 : 0;
	} catch (...) {
		U_LOG_W("leia_plugin: SR multi-viewer capability query threw -- MULTI_VIEWER setting ignored");
		return -1;
	}
}

} // namespace
#endif

extern "C" bool
leia_win_sr_multi_viewer_weave_supported(void)
{
#ifdef DXR_LEIA_HAS_SR_MULTI_VIEWER
	AcquireSRWLockExclusive(&g_enum_lock);
	// g_enum_unsupported = the SR runtime predates display enumeration, so it
	// certainly predates multi-viewer weaving: answer no without asking.
	if (g_multi_viewer_weave < 0 && !g_enum_unsupported &&
	    probe_instance_ensure_locked(os_monotonic_get_ns())) {
		g_multi_viewer_weave = query_multi_viewer_weave_locked();
	}
	const bool r = g_multi_viewer_weave == 1;
	ReleaseSRWLockExclusive(&g_enum_lock);
	return r;
#else
	return false;
#endif
}

extern "C" int32_t
leia_win_sr_enumerate_displays(struct leia_win_sr_display *out, uint32_t cap)
{
	int32_t ret = -1;
	bool due = false;
	bool pending = false;
	AcquireSRWLockExclusive(&g_enum_lock);
	if (!g_enum_unsupported) {
		const uint64_t now_ns = os_monotonic_get_ns();
		const bool fresh = !g_force_refresh && g_cache_count >= 0 && now_ns - g_cache_ns < CACHE_TTL_NS;
		if (!fresh && probe_instance_ensure_locked(now_ns)) {
			g_force_refresh = false;
			log_caps_once_locked();
			(void)refresh_locked(now_ns);
		}
		if (g_cache_count >= 0 && (fresh || now_ns - g_cache_ns < CACHE_TTL_NS)) {
			const uint32_t n = (uint32_t)g_cache_count < cap ? (uint32_t)g_cache_count : cap;
			if (out != nullptr && n > 0) {
				memcpy(out, g_cache, n * sizeof(out[0]));
			}
			ret = g_cache_count;
		}
		due = g_rescan_due;
		g_rescan_due = false;
		pending = leia_win_sr_auth_watch_pending(&g_auth_watch);
	}
	ReleaseSRWLockExclusive(&g_enum_lock);
	enumerate_serve(due, pending);
	return ret;
}

#ifdef DXR_LEIA_HAS_SR_MONITOR_ENUM
/* ------------------------------------------------------------------ *
 * SR's monitor list (srEnumerateMonitors, Windows slot 108, LeiaSR
 * 1.38.0+2192): every active OS monitor with the SR display it is. SR joins
 * its displays to monitors by HMONITOR itself, so probe_displays binds a
 * monitor SR lists without the EDID/origin heuristic. Same probe instance,
 * lock and TTL as the display list; its own cache and its own "unsupported"
 * latch (an older SR runtime answers SR_ERROR_FUNCTION_UNSUPPORTED here
 * while srEnumerateDisplays still works, so the instance is kept).
 * ------------------------------------------------------------------ */

namespace {

bool g_mon_unsupported = false; // installed SR runtime predates slot 108: final for this process
struct leia_win_sr_monitor g_mon_cache[LEIA_WIN_SR_MAX_MONITORS];
int32_t g_mon_cache_count = -1;
uint64_t g_mon_cache_ns = 0;
//! #480: as g_force_refresh, for the monitor list.
bool g_mon_force_refresh = false;
uint64_t g_mon_logged_fingerprint = 0;

void
from_monitor(const SrMonitorDescriptor &m, struct leia_win_sr_monitor &out)
{
	memset(&out, 0, sizeof(out));
	out.sr_display_id = m.srDisplayId;
	out.hmonitor = m.platformHandle;
	snprintf(out.device_name, sizeof(out.device_name), "%.*s", (int)sizeof(m.connector), m.connector);
	out.x = m.x;
	out.y = m.y;
	out.width = m.width;
	out.height = m.height;
	out.native_w = m.nativeWidth;
	out.native_h = m.nativeHeight;
	out.is_primary = m.isPrimary == SR_TRUE;
	out.edid_manufacturer = m.edidVendor;
	out.edid_product = m.edidProduct;
	out.edid_serial = m.edidSerial;
}

bool
refresh_monitors_locked(uint64_t now_ns)
{
	uint32_t count = 0;
	SrResult r = leia_sr_serialized([&] { return srEnumerateMonitors(g_probe_instance, &count, nullptr); });
	if (SR_FAILED(r)) {
		if (r == SR_ERROR_FUNCTION_UNSUPPORTED || r == SR_ERROR_FEATURE_NOT_SUPPORTED) {
			U_LOG_W(
			    "leia_plugin: srEnumerateMonitors not available on the installed SR runtime (%s) -- "
			    "claims join monitors to SR displays by EDID ids + desktop origin",
			    leia_sr_v2_result_str(r));
			g_mon_unsupported = true;
			g_mon_cache_count = -1;
			return false;
		}
		U_LOG_W("leia_plugin: srEnumerateMonitors (count) failed: %s (%d) -- probe instance dropped",
		        leia_sr_v2_result_str(r), (int)r);
		probe_instance_drop_locked();
		g_mon_cache_count = -1;
		return false;
	}

	SrMonitorDescriptor descs[LEIA_WIN_SR_MAX_MONITORS];
	if (count > LEIA_WIN_SR_MAX_MONITORS) {
		count = LEIA_WIN_SR_MAX_MONITORS;
	}
	for (uint32_t i = 0; i < count; i++) {
		descs[i] = SrMonitorDescriptor{};
		descs[i].sType = SR_TYPE_MONITOR_DESCRIPTOR;
	}
	if (count > 0) {
		r = leia_sr_serialized([&] { return srEnumerateMonitors(g_probe_instance, &count, descs); });
		if (SR_FAILED(r)) { // SR_INCOMPLETE is a success code: keep the first `count`
			U_LOG_W("leia_plugin: srEnumerateMonitors failed: %s (%d) -- probe instance dropped",
			        leia_sr_v2_result_str(r), (int)r);
			probe_instance_drop_locked();
			g_mon_cache_count = -1;
			return false;
		}
	}

	struct leia_win_sr_monitor fresh[LEIA_WIN_SR_MAX_MONITORS];
	uint64_t fp = 1469598103934665603ull ^ count;
	for (uint32_t i = 0; i < count; i++) {
		from_monitor(descs[i], fresh[i]);
		const uint64_t parts[] = {fresh[i].sr_display_id,         fresh[i].hmonitor,
		                          (uint64_t)(uint32_t)fresh[i].x, (uint64_t)(uint32_t)fresh[i].y,
		                          fresh[i].edid_manufacturer,     fresh[i].edid_product};
		for (uint64_t p : parts) {
			fp = (fp ^ p) * 1099511628211ull;
		}
	}
	if (fp != g_mon_logged_fingerprint) {
		g_mon_logged_fingerprint = fp;
		U_LOG_W("leia_plugin: SR enumerates %u monitor(s):", count);
		for (uint32_t i = 0; i < count; i++) {
			const struct leia_win_sr_monitor &m = fresh[i];
			U_LOG_W(
			    "leia_plugin:   SR monitor #%u device='%s' hmonitor=0x%llx at (%d,%d) %dx%d%s "
			    "edid=0x%04X/0x%04X sr_display=0x%016llx",
			    i, m.device_name, (unsigned long long)m.hmonitor, m.x, m.y, m.width, m.height,
			    m.is_primary ? " primary" : "", m.edid_manufacturer, m.edid_product,
			    (unsigned long long)m.sr_display_id);
		}
	}
	memcpy(g_mon_cache, fresh, count * sizeof(fresh[0]));
	g_mon_cache_count = (int32_t)count;
	g_mon_cache_ns = now_ns;
	return true;
}

} // namespace

extern "C" int32_t
leia_win_sr_enumerate_monitors(struct leia_win_sr_monitor *out, uint32_t cap)
{
	int32_t ret = -1;
	AcquireSRWLockExclusive(&g_enum_lock);
	if (!g_enum_unsupported && !g_mon_unsupported) {
		const uint64_t now_ns = os_monotonic_get_ns();
		const bool fresh =
		    !g_mon_force_refresh && g_mon_cache_count >= 0 && now_ns - g_mon_cache_ns < CACHE_TTL_NS;
		if (!fresh && probe_instance_ensure_locked(now_ns)) {
			g_mon_force_refresh = false;
			(void)refresh_monitors_locked(now_ns);
		}
		if (g_mon_cache_count >= 0 && now_ns - g_mon_cache_ns < CACHE_TTL_NS) {
			const uint32_t n = (uint32_t)g_mon_cache_count < cap ? (uint32_t)g_mon_cache_count : cap;
			if (out != nullptr && n > 0) {
				memcpy(out, g_mon_cache, n * sizeof(out[0]));
			}
			ret = g_mon_cache_count;
		}
	}
	ReleaseSRWLockExclusive(&g_enum_lock);
	return ret;
}
#endif // DXR_LEIA_HAS_SR_MONITOR_ENUM

extern "C" void
leia_win_sr_enumerate_shutdown(void)
{
	auth_poll_stop(); // #483: it reads through the probe instance
	AcquireSRWLockExclusive(&g_enum_lock);
	probe_instance_drop_locked();
	g_cache_count = -1;
	g_multi_viewer_weave = -1;
#ifdef DXR_LEIA_HAS_SR_MONITOR_ENUM
	g_mon_cache_count = -1;
#endif
	ReleaseSRWLockExclusive(&g_enum_lock);
}

extern "C" void
leia_win_sr_enumerate_refresh_next(void)
{
	AcquireSRWLockExclusive(&g_enum_lock);
	g_force_refresh = true;
#ifdef DXR_LEIA_HAS_SR_MONITOR_ENUM
	g_mon_force_refresh = true;
#endif
	ReleaseSRWLockExclusive(&g_enum_lock);
}

extern "C" void
leia_win_sr_enumerate_reset(void)
{
	AcquireSRWLockExclusive(&g_enum_lock);
	// The caps were answered by the SR runtime, not by this instance: keep them logged once.
	const bool caps_logged = g_caps_logged;
	probe_instance_drop_locked();
	g_caps_logged = caps_logged;
	g_last_create_fail_ns = 0; // make the new instance now, not after a create backoff
	g_force_refresh = true;
#ifdef DXR_LEIA_HAS_SR_MONITOR_ENUM
	g_mon_force_refresh = true;
#endif
	ReleaseSRWLockExclusive(&g_enum_lock);
}

extern "C" void
leia_win_sr_set_rescan_listener(void (*fn)(const char *reason))
{
	g_rescan_fn.store(fn);
	// A negotiate after a destroy: the poll may run again.
	std::lock_guard<std::mutex> lk(g_auth_poll_mu);
	g_auth_poll_shutdown = false;
}

#endif // DXR_LEIA_HAS_SR_DISPLAY_ENUM

#ifdef DXR_LEIA_HAS_SR_PREDICTION_INFO
void
leia_sr_v2_log_prediction_info(SrWeaver weaver)
{
	// -1 unprobed, 0 off, 1 on. One writer per process is enough for a
	// diagnostic: weaves of one session come from one thread at a time.
	static std::atomic<int> state{-1};
	static FILE *f = nullptr;
	static LARGE_INTEGER freq = {};
	const int st = state.load(std::memory_order_relaxed);
	if (st == 0) {
		return;
	}
	if (st < 0) {
		const char *prefix = std::getenv("DXR_WEAVE_LATENCY_CSV");
		if (prefix == nullptr || prefix[0] == 0) {
			state.store(0, std::memory_order_relaxed);
			return;
		}
		char path[1024];
		std::snprintf(path, sizeof(path), "%s.pred.csv", prefix);
		f = std::fopen(path, "w");
		QueryPerformanceFrequency(&freq);
		if (f == nullptr || freq.QuadPart == 0) {
			state.store(0, std::memory_order_relaxed);
			return;
		}
		std::fputs("H,us\n", f);
		state.store(1, std::memory_order_relaxed);
		U_LOG_W("Leia SR: per-weave prediction info -> %s (srWeaverGetPredictionInfo)", path);
	}
	SrPredictionInfo pi{};
	const SrResult r = srWeaverGetPredictionInfo(weaver, &pi);
	if (!SR_SUCCEEDED(r)) {
		U_LOG_W("Leia SR: srWeaverGetPredictionInfo failed (%d): the installed SR runtime predates it; "
		        "prediction info off for this process",
		        (int)r);
		std::fclose(f);
		f = nullptr;
		state.store(0, std::memory_order_relaxed);
		return;
	}
	// The srGetTimeUs clock is QPC since boot in microseconds.
	LARGE_INTEGER q = {};
	QueryPerformanceCounter(&q);
	const unsigned long long now_us =
	    (unsigned long long)(q.QuadPart / freq.QuadPart) * 1000000ull +
	    (unsigned long long)(q.QuadPart % freq.QuadPart) * 1000000ull / (unsigned long long)freq.QuadPart;
	std::fprintf(f, "I,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n", now_us, (unsigned long long)pi.weaveSampleTimeUs,
	             (unsigned long long)pi.weavePredictedAtUs, (unsigned long long)pi.weaveTargetTimeUs,
	             (unsigned long long)pi.predictAtSampleTimeUs, (unsigned long long)pi.predictAtPredictedAtUs,
	             (unsigned long long)pi.predictAtTargetTimeUs);
}
#endif

#endif // DXR_LEIA_HAS_SR_V2
