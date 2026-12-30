// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  SR v2 objects shared by every graphics arm: instance, display, lens.
 * @ingroup drv_leia
 *
 * The per-arm files (`leia_sr_d3d11.cpp`, `..._d3d12.cpp`, `..._gl.cpp`,
 * `leia_sr.cpp`) differ only in how the *weaver* is created and how the input
 * texture is bound. Everything else — waiting for the server, finding the SR
 * display, reading its geometry, the 2D/3D lens hint — is identical.
 *
 * Under v1 that commonality is duplicated four times, and the copies have
 * already drifted (the arms disagree on how long they wait and on what they log
 * when the display never arrives). Rather than carry that duplication forward
 * into a second API family, the v2 path shares one implementation.
 *
 * Nothing here is declared unless the plug-in was built with the v2 SDK; see
 * `leia_sr_api_select.h` for how the path is chosen at runtime.
 */

#pragma once

#ifdef DXR_LEIA_HAS_SR_V2

#include <sr/sr_display.h>
#include <sr/sr_instance.h>
#include <sr/sr_lens.h>
#include <sr/sr_result.h>

#include <stdbool.h>
#include <stdint.h>

#include "leia_multi_viewer.h" // enum leia_multi_viewer (#446, plain C)

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Display geometry, in the units the runtime wants rather than the units SR
 * reports (SR gives centimetres; Kooima wants metres).
 */
struct leia_sr_v2_display_info
{
	//! Physical panel size in metres, for the Kooima FOV calculation.
	float width_m;
	float height_m;

	//! Panel resolution and its origin in virtual-desktop coordinates.
	uint32_t pixel_width;
	uint32_t pixel_height;
	int32_t screen_left;
	int32_t screen_top;

	//! Multi-screen M6: the display's SR identifier (srDisplayGetIdentifier),
	//! 0 if the runtime did not answer. For an unbound query this is the
	//! runtime's ACTIVE display — the one its tracker follows.
	uint64_t display_id;

	/*!
	 * Recommended render size, **per view**: srDisplayGetRecommendedViewScale x the
	 * panel when the SDK and runtime have it (LeiaSR q4, 2026-11-28); else
	 * srDisplayGetRecommendedTextureSize, which since LeiaSR #429 (SR 1.38) is BOTH
	 * views side by side and is halved here (a pre-#429 one-view answer, with the
	 * panel's aspect, is kept). Either way the value is the display config's
	 * `getRecommendedViewsTextureWidth/Height()`, the one the v1 path reads.
	 *
	 * Two properties that are easy to get wrong:
	 *
	 * - **Never derive it.** `physicalResolutionWidth / 2` is the SDK's fallback
	 *   when the display config leaves it unset, *not* a derivation — the value
	 *   is overridable per display (`ScreenParameters/recommendedViewsTextureWidth`).
	 *   Computing it ourselves as a cross-check or fallback would override an
	 *   explicit per-panel recommendation with our own arithmetic. Read it.
	 * - **It is orientation-aware**: width and height swap on a portrait panel.
	 *   Consistent across v1/v2, so not a migration hazard, but a transposed
	 *   view texture partway through a rotation test is a thing to expect rather
	 *   than to debug.
	 */
	uint32_t recommended_view_width;
	uint32_t recommended_view_height;
	bool recommended_valid;
};

/*!
 * Create an SR instance, waiting up to @p max_time seconds for the SR server.
 *
 * The server may still be starting when a session is created, so this retries
 * rather than failing on the first refusal — same contract as the v1
 * `SRContext::create()` loop it replaces.
 *
 * @note Does NOT call `srInitialize`. Initialisation starts the trackers, and
 *       the arms must not do that until their weaver is registered — the v1
 *       ordering comment (`initialize()` *after* the weaver exists) applies
 *       identically here. Call @ref leia_sr_v2_initialize once the weaver is up.
 *
 * @return true on success, with `*out_instance` owned by the caller.
 */
bool
leia_sr_v2_create_instance(double max_time, SrInstance *out_instance);

/*!
 * Start the senses. Call once, after the weaver has been created.
 */
bool
leia_sr_v2_initialize(SrInstance instance);

/*!
 * Wait for an SR display to become present and valid, then read its geometry.
 *
 * @param hwnd Window used to pick the display, or NULL for the primary SR
 *             display. Passing the real window matters on a multi-display box:
 *             the weaver is bound to the display the window is on, so the
 *             geometry must come from that same display or the two disagree.
 * @param bind_display_id Multi-screen M6: chain SrDisplayBindingInfo with
 *             this id on the display create-info (0 = none; the SDK then
 *             picks by window / the active display). Ignored when the SDK
 *             headers predate the struct.
 */
bool
leia_sr_v2_query_display(SrInstance instance,
                         void *hwnd,
                         double max_time,
                         uint64_t bind_display_id,
                         struct leia_sr_v2_display_info *out_info);

/*!
 * #480: the SR display id a screen-bound weaver should bind on this create
 * attempt: @p bound, unless SR has re-keyed the panel at @p origin since (an
 * EDID_ONLY id is replaced when the FPC pairs). Logs a change. Re-reads SR's
 * display and monitor lists (past their 2 s cache) on every call, which is once
 * per create attempt; returns @p bound when it cannot tell. See
 * @ref leia_win_sr_rebind_display_id.
 *
 * @param io_edid_manufacturer, io_edid_product, io_edid_serial The weaver's
 *        memo of its panel's EDID: updated while SR lists @p bound, and required
 *        to match when re-keying (0 = not seen yet: the origin alone decides).
 *        It lasts as long as the weaver object: the D3D11 async create retries
 *        on one object; the one-shot creates (D3D12, GL, Vulkan, D3D11 sync)
 *        start from 0, so they go by the origin.
 * @param api "D3D11" / "D3D12" / "GL" / "Vulkan", for the log line.
 */
struct leia_win_screen_origin;
uint64_t
leia_sr_v2_current_display_id(uint64_t bound,
                              const struct leia_win_screen_origin *origin,
                              uint16_t *io_edid_manufacturer,
                              uint16_t *io_edid_product,
                              uint32_t *io_edid_serial,
                              const char *api);

/*!
 * #567: @ref leia_sr_v2_query_display for a screen-bound weaver, binding
 * @p *io_bind_display_id. When srCreateDisplay answers
 * SR_ERROR_DISPLAY_NOT_FOUND for it (seen after an SR Service restart that
 * identified the panel late, then a suspend/resume — the id can stay in SR's
 * list while no longer creatable), SR's displays are read fresh, the panel is
 * re-matched by origin and EDID (@ref leia_win_sr_rematch_display_id), and
 * the query is retried ONCE with the new id, which is written back so the
 * weaver binds it too. No wait is added; the caller's retry cadence throttles
 * the re-read. Other failures return false as before.
 *
 * @param origin, io_edid_manufacturer, io_edid_product, io_edid_serial As for
 *        @ref leia_sr_v2_current_display_id.
 */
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
                               struct leia_sr_v2_display_info *out_info);

/*!
 * Multi-screen M6: srGetRuntimeCapabilities with the routing + binding
 * capability structs chained. `out->known` is false when the SDK headers
 * predate the structs or the query failed.
 */
struct leia_win_sr_multi_caps;
void
leia_sr_v2_query_multi_caps(SrInstance instance, struct leia_win_sr_multi_caps *out);

/*!
 * Create the lens handle used for 2D/3D switching.
 *
 * A display with no switchable lens is not an error: `*out_lens` is set to NULL
 * and the caller degrades to "cannot switch", exactly as the v1 path does when
 * `SwitchableLensHint::create` throws.
 *
 * @param bind_display_id SR D3 (lens per device): chain SrDisplayBindingInfo
 *             with this id so the lens drives THAT display's FPC (0 = the
 *             active display, today's behaviour). Ignored when the SDK headers
 *             predate the struct.
 */
void
leia_sr_v2_create_lens(SrInstance instance, uint64_t bind_display_id, SrLens *out_lens);

/*!
 * Human-readable name for an `SrResult`, for log lines. Never NULL.
 *
 * v1 failures surfaced as exceptions carrying a message; v2 returns a bare
 * integer, and a log line reading "failed: -7" is the kind of thing that turns
 * a five-minute diagnosis into an afternoon.
 */
const char *
leia_sr_v2_result_str(SrResult r);

/*!
 * The windowless drag phase-snap (#625 / runtime#2405): srWeaverSnapToPhase
 * on @p weaver, shared by every Windows backend's snap_window_rect slot. The
 * query reads the weaver's bound lens and current orientation, so one body is
 * right for D3D11, D3D12 and GL alike. @p arm names the backend in log lines.
 *
 * Returns true with the snapped top-left in @p out_x / @p out_y; false (the
 * caller keeps its target) when the runtime has no srWeaverSnapToPhase, when
 * SR declines (nothing to correct, e.g. no viewing distance yet), or on error.
 * @p weaver must be a live handle: a NULL one is refused before the dispatch
 * slot is reached, so it is not a capability probe.
 */
bool
leia_sr_v2_snap_to_phase(SrWeaver weaver,
                         const char *arm,
                         int32_t origin_x,
                         int32_t origin_y,
                         int32_t target_x,
                         int32_t target_y,
                         int32_t *out_x,
                         int32_t *out_y);

/* ------------------------------------------------------------------ *
 * Absolute target time (SR SDK 1584: srGetTimeUs + srWeaverSetTargetTime)
 *
 * The runtime hands the plug-in a per-weave FORWARD HORIZON (a duration)
 * through the `set_predicted_scanout` DP slot. `srWeaverSetLatency` takes a
 * duration too, so the horizon has to be re-anchored to the SDK's idea of
 * "now", which it samples further down inside the weave -- the difference
 * lands straight on the predicted eye position. The absolute API removes that
 * conversion: we hand over the instant itself.
 *
 * DEFAULT where the installed SR runtime answers `srWeaverGetPanelTiming`
 * (see @ref leia_sr_v2_target_time_wanted); the adaptive `setLatency` path
 * stays for every other runtime and is NOT going away. `DXR_LEIA_SR_TARGET_TIME`
 * or the plug-in setting `TARGET_TIME` (`displayxr-cli dp set leia-sr
 * TARGET_TIME auto|on|off`) override in both directions; `off` is the kill
 * switch. Rules and precedence: leia_sr_target_time_setting.h.
 *
 * ## Why the shape is "engage once, then never stop"
 *
 * SDK 1584 ships three state-machine defects (fixed upstream, not in 1584;
 * the runtimes the default engages on all have the fix, the rules below stay
 * because they are also what a sticky target needs):
 *
 *  1. `srWeaverSetTargetTime(w, 0)` -- the documented "clear" -- does NOT
 *     restore the previously configured latency mode. The weaver keeps the
 *     last target's horizon forever.
 *  2. Target mode starves the SDK's cadence sampler, so a clear yields ~10
 *     frames pinned at the 150 ms ceiling, and toggling per frame silently
 *     inflates the fallback horizon.
 *  3. The target is a non-atomic field read twice; a concurrent clear can make
 *     it predict from minus the machine uptime.
 *
 * So the design never clears and never toggles. Target mode is a property of
 * the WEAVER'S LIFE, not of the frame:
 *
 *  - probe ONCE per weaver, before any real target is ever set;
 *  - once engaged, EVERY weave sets a fresh target;
 *  - if the runtime's forward horizon goes stale we do NOT clear and do NOT
 *    drop back to `setLatency` (a sticky target would override it anyway) --
 *    whatever horizon the fallback logic computed is expressed as
 *    `now + horizon` instead;
 *  - the setter is only ever called from the weave thread.
 *
 * The helpers below are the parts that do not depend on how an arm reaches its
 * weaver: the per-weaver decision, the probe-result classification, the clock gate,
 * the clock read and the acceptance log. Each arm keeps its own three-line
 * dispatch helper (see the `w_*` blocks) because the three structs reach the
 * weaver differently -- a typed `SrWeaver` member on D3D11/D3D12, an opaque
 * `void *` behind the `leia_vk_weaver_ops` vtable on Vulkan.
 * ------------------------------------------------------------------ */

//! Per-weaver latch for "can this weaver take an absolute target?".
/*!
 * One-shot WARN latches, owned by the CALLER (one set per weaver).
 *
 * These used to be function-local `static bool` inside the shared helpers,
 * which made them once per PROCESS per branch rather than once per arm: if
 * D3D11 hit a failure and VK later hit the same one, only D3D11 logged and the
 * record read as though VK had been fine. Same class of lying diagnostic as the
 * getLatency readback that disagreed with the weave. Keyed per weaver now, so
 * every arm that refuses target mode says so in its own voice.
 */
struct leia_sr_v2_warn_latches
{
	bool no_slot;      //!< SR_ERROR_FUNCTION_UNSUPPORTED reported
	bool no_interface; //!< SR_ERROR_FEATURE_NOT_SUPPORTED reported
	bool probe_failed; //!< any other probe failure reported
	bool now_failed;   //!< srGetTimeUs failed mid-run
};

enum leia_sr_target_state
{
	LEIA_SR_TARGET_UNKNOWN = 0,   //!< Not probed yet.
	LEIA_SR_TARGET_AVAILABLE = 1, //!< Probed and engaged; every weave sets one.
	LEIA_SR_TARGET_UNAVAILABLE = 2, //!< Not wanted, no interface, or clock mismatch.
};

/*!
 * Ceiling we clamp the horizon to ourselves before building a target.
 *
 * The SDK documents the same 150 ms clamp, but its bounds handling is the
 * subject of defect 2 above, so we do not rely on it.
 */
#define LEIA_SR_TARGET_MAX_HORIZON_US 150000

/*!
 * The TARGET_TIME value in effect now: `DXR_LEIA_SR_TARGET_TIME`, else the
 * plug-in setting `TARGET_TIME` through the host (environment
 * `DXR_DP_LEIA_SR_TARGET_TIME`, per-user store, machine store), else `auto`
 * (leia_sr_target_time_setting.h). Read on every call, so a changed setting
 * applies to the next weaver; call it at weaver creation or decision time,
 * never per frame. An unknown value is skipped with one WARN per process.
 *
 * @param out_source Where the value came from (may be NULL).
 * @return enum leia_target_time, as int so this header stays SR-only.
 */
int
leia_sr_target_time_mode(int *out_source);

/*!
 * Should THIS weaver use the absolute target? The per-weaver decision the
 * arms gate on (the probe and the clock gate still follow it). The value
 * comes from @ref leia_sr_target_time_mode:
 *
 *  - `on` (`1` / `true` / `yes`): yes, an attempt is forced.
 *  - `off` (`0` / `false` / `no`): no, the adaptive `setLatency` path.
 *  - `auto` (the default): yes only when the installed SR runtime answers
 *    `srWeaverGetPanelTiming` for this weaver. That call arrived with the
 *    runtime generation that takes the bare scan-out instant as the target
 *    and accounts for the panel itself, and that no longer has the 1584
 *    state-machine defects described above; an older runtime answers
 *    SR_ERROR_FUNCTION_UNSUPPORTED and stays on the adaptive `setLatency`
 *    path, exactly as before this default existed.
 *
 * Logs the decision once per arm, and again when it changes for that arm.
 * @p weaver must be a live v2 weaver.
 */
bool
leia_sr_v2_target_time_wanted(SrWeaver weaver, const char *arm);

/*!
 * Per-weaver state for @ref leia_sr_v2_panel_timing_poll. Zero-initialise it
 * next to the weaver handle and zero it again when the weaver is recreated.
 */
struct leia_sr_v2_panel_timing_log
{
	uint32_t weaves;     //!< weaves seen since the weaver was created
	uint32_t lines;      //!< WARN lines written for this weaver
	bool logged_any;       //!< a value line was written (last_* below are valid)
	int32_t last_result;   //!< SrStampToLightResult last logged
	int64_t last_added_us; //!< stampToLightAddedUs last logged
	bool absent;         //!< no panel timing to read: logged once, polling stopped
};

/*!
 * What the weaver adds to our target for the panel: read
 * `SrPanelTiming.stampToLightAddedUs` (signed, microseconds) after a weave on
 * a weaver whose target mode is ENGAGED, and log it, lifecycle-rare:
 *
 *  - one WARN on the first read, and one when the result or the value changes
 *    (at most 8 per weaver, then one line saying further changes are not
 *    logged);
 *  - one WARN, once per weaver, when there is nothing to read (an SR runtime
 *    without `srWeaverGetPanelTiming`, or a plug-in built against an SR SDK
 *    without it).
 *
 * Polls on the first weave and then every 300th weave: the SDK calls the
 * getter "cheap enough to poll, not meant for every frame". Weave thread only.
 * @p weaver must be a live v2 weaver.
 */
void
leia_sr_v2_panel_timing_poll(SrWeaver weaver, const char *arm, struct leia_sr_v2_panel_timing_log *st);

#ifdef DXR_LEIA_HAS_SR_PREDICTION_INFO
/*!
 * Diagnostics: after a weave, append one row to `<DXR_WEAVE_LATENCY_CSV>.pred.csv`
 * with what srWeaverGetPredictionInfo reports (LeiaSR ST-6036). No-op unless
 * that variable is set (the same prefix the runtime's own CSVs use), and off
 * for the session after the first failed call (an older SR runtime).
 *
 * Row: `I,now_us,weave_sample_us,weave_predicted_at_us,weave_target_us,
 * at_sample_us,at_predicted_at_us,at_target_us`, all microseconds on the
 * srGetTimeUs clock (QPC since boot), so they join the runtime's QPC columns.
 * Eye-sample age at a weave = weave_predicted_at - weave_sample; a sample of 0
 * means none yet.
 */
void
leia_sr_v2_log_prediction_info(SrWeaver weaver);
#endif

/*!
 * DIAGNOSTIC ONLY: `DXR_LEIA_SR_TARGET_HORIZON_OVERRIDE_US` replaces the
 * horizon the converged push block would have handed to the TARGET branch,
 * so a run can ask for a far-forward target (e.g. 140000) and the predict-trace
 * recorder can see whether the app-facing eye output moves toward it at all.
 * Read once per process, cached; 0 = unset = shipping behaviour. Applied only
 * inside the target branch, after `w_target_time_available`; the setLatency
 * branch never sees it. The plug-in's own 150 ms clamp still applies on top.
 */
uint64_t
leia_sr_target_horizon_override_us(void);

/*!
 * Classify the one-shot probe's result, warning once per arm on each way of
 * saying "no".
 *
 * Two distinct codes mean no, and they mean different things:
 *   - `SR_ERROR_FUNCTION_UNSUPPORTED` -- older SR runtime; slots 89/90 are
 *     NULL and the loader trampoline returned without reaching a backend.
 *   - `SR_ERROR_FEATURE_NOT_SUPPORTED` -- current runtime, but this weaver's
 *     backend has no target-time interface.
 * Both are "no", neither is a fault, and they are logged separately because
 * the fix is different.
 *
 * @param r   Result of `srWeaverSetTargetTime(weaver, 0)` on a REAL weaver.
 * @param arm "D3D11" / "D3D12" / "VK", for the log line.
 * @return true when the weaver accepted the call and target mode may engage.
 */
bool
leia_sr_v2_target_time_probe_ok(SrResult r, const char *arm, struct leia_sr_v2_warn_latches *w);

/*!
 * Verify `srGetTimeUs` really is the clock it documents before we build any
 * target on top of it.
 *
 * `srGetTimeUs` is documented as QPC-since-boot microseconds. Rather than
 * trust the doc, this compares it against this process's own QPC-since-boot,
 * computed from `QueryPerformanceCounter`/`QueryPerformanceFrequency`. The two
 * are derived from the same counter divided by the same frequency, so the
 * honest expected agreement is TENS OF MICROSECONDS -- call latency, nothing
 * more. The gate fails closed at 250 ms (target mode is simply not used for
 * this weaver); a delta above 1 ms still engages but earns its own WARN,
 * because at that size something real is wrong (a different frequency read, a
 * wall-clock leak) even though it passes.
 *
 * Runs BEFORE the probe deliberately: if the clock is not the clock, we never
 * call `srWeaverSetTargetTime` at all, not even with the probe's 0.
 *
 * @return true when the two clocks agree well enough to build targets.
 */
bool
leia_sr_v2_clock_gate(SrInstance instance, const char *arm);

/*!
 * The signed delta the last @ref leia_sr_v2_clock_gate computed, in
 * microseconds (`srGetTimeUs - our QPC-since-boot`).
 *
 * Exposed so a diagnostic can RECORD the number the gate already measured
 * rather than measure its own. A second measurement would be a second
 * measurement: taken at a different instant, through a different call, and
 * therefore able to disagree with the one that actually decided whether target
 * mode engaged. This returns that decision's evidence or nothing at all.
 *
 * @return false when the gate has never run in this process -- which is the
 *         NORMAL state on the adaptive-setLatency arm, where it is never
 *         reached. `*out_delta_us` is left untouched.
 */
bool
leia_sr_v2_clock_gate_last_delta(int64_t *out_delta_us);

/*!
 * `srGetTimeUs` with the failure logged once per arm. False leaves `*out_now_us`
 * untouched and the caller must not push a target this weave.
 */
bool
leia_sr_v2_now_us(SrInstance instance, uint64_t *out_now_us, const char *arm, struct leia_sr_v2_warn_latches *w);

/*!
 * This process's QPC in microseconds since boot: the clock `srGetTimeUs`
 * documents and the clock gate verifies (delta 0 us), read without an SDK call.
 *
 * Used to stamp the moment the runtime's forward horizon ARRIVES
 * (`set_predicted_scanout`), so the absolute target is `stamp + horizon` -- the
 * vblank the runtime computed -- rather than `clock-at-push + horizon`, which
 * moves the instant later by however long the plug-in took to reach the push.
 */
bool
leia_sr_v2_qpc_now_us(uint64_t *out_us);

/*!
 * One-shot acceptance log for the first target a weaver accepts.
 *
 * Without this there is no way to tell "target mode ran" from "target mode was
 * never called and the image happened to look fine" -- a weaver that ignored
 * the target just falls back to the configured latency and still looks
 * plausible. Same reasoning as the `#625 snap ... LIVE` line.
 *
 * @param resolved_us `srWeaverGetLatency` read back AFTER the weave returned.
 */
void
leia_sr_v2_log_target_accepted(const char *arm,
                               uint64_t target_us,
                               uint64_t horizon_us,
                               uint64_t resolved_us);

#ifdef DXR_LEIA_HAS_SR_MULTI_VIEWER
/* ------------------------------------------------------------------ *
 * Multi-viewer weaving (#446) -- ONE body for every backend.
 *
 * What a weaver applies is the value of the 3D entry it draws
 * (leia_multi_viewer.h, leia_multi_viewer_wanted()): "Multi-viewer" sets the
 * weaver's override to SR_MULTI_VIEWER_MODE_ON; "Default (primary viewer)"
 * follows the MULTI_VIEWER setting, `off` = SR_MULTI_VIEWER_MODE_OFF and `system` = the
 * SDK default (SR_MULTI_VIEWER_MODE_FOLLOW_CONFIG, which costs no call on a
 * fresh weaver). Where the list has no multi-viewer entry the setting alone
 * decides (`on` = ON). The override is sticky per weaver, so it is applied on
 * a weaver's first weave and on CHANGE only after that. A change is a live
 * switch of the screen's 3D mode: srWeaverSetMultiViewerMode only stores the
 * override, and FOLLOW_CONFIG removes it, so going back from "Multi-viewer"
 * to "Default (primary viewer)" needs no weaver recreate.
 *
 * The SR runtime decides what a backend can do: the D3D11 and Vulkan weavers
 * weave several viewers; D3D12 and GL refuse ON (SR_ERROR_FEATURE_NOT_SUPPORTED)
 * and weave the primary viewer, and a runtime that predates the function
 * answers SR_ERROR_FUNCTION_UNSUPPORTED. Either refusal is logged ONCE per
 * weaver and never retried per frame.
 * ------------------------------------------------------------------ */

/*!
 * Per-weaver multi-viewer bookkeeping. Zero-initialise it next to the weaver
 * handle; it re-arms itself when it sees a different handle (a recreated
 * weaver starts from the SDK default, FOLLOW_CONFIG, and gets the setting on
 * its first weave).
 */
struct leia_sr_v2_mv_state
{
	SrWeaver weaver;   //!< the weaver the fields below describe; NULL = none yet
	int32_t applied;   //!< SrMultiViewerMode in effect on `weaver`
	int32_t failed;    //!< mode whose set failed for another reason; not retried until the value changes
	bool on_refused;   //!< ON refused (backend weaves one viewer): never asked again on this weaver
	bool unsupported;  //!< SR runtime predates the function: never called again on this weaver
};

/*!
 * Apply the multi-viewer override to @p w if it is not in effect yet. Call
 * right before the weave, on the weave thread, with leia_multi_viewer_wanted()
 * of the weaver's entry.
 * Never throws; never logs per frame (one WARN per actual change, one per
 * refusal).
 *
 * @param w        The v2 weaver about to weave; NULL = no-op.
 * @param setting  The value wanted now (leia_multi_viewer_wanted()).
 * @param st       This weaver's state.
 * @param backend  "D3D11" / "D3D12" / "GL" / "Vulkan", for the log.
 */
void
leia_sr_v2_apply_multiviewer(SrWeaver w,
                             enum leia_multi_viewer setting,
                             struct leia_sr_v2_mv_state *st,
                             const char *backend);
#endif // DXR_LEIA_HAS_SR_MULTI_VIEWER

#ifdef __cplusplus
}
#endif

#endif // DXR_LEIA_HAS_SR_V2
