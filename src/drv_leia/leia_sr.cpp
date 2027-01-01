// Copyright 2024, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Leia SR (Simulated Reality) SDK integration for weaving.
 * @ingroup drv_leia
 */

#include "leia_sr.h"
#include "util/u_misc.h"
#include "util/u_logging.h"
#include "os/os_time.h"

// NOTE: <sr/weaver/vkweaver.h> is deliberately NOT included here. That interface
// is not binary-stable across LeiaSR versions, so every weaver call goes through
// the ABI-neutral shim, whose backing DLL and vtable are chosen at runtime.
// See leia_vk_weaver.h for the full explanation.
#include "leia_vk_weaver.h"
#include "leia_sr_api_select.h"
#include "leia_sr_v2_common.h"
#include "leia_multi_viewer.h" // leia_multi_viewer_wanted (#446)
#include "leia_sr_liveness.h"
#include "leia_sr_serialize.h"
#include "leia_sr_multi_win.h" // multi-screen M6 per-screen weaver plan (plain C)
#include "leia_sr_presence_win.h" // per-display user presence (SR event 20)

#ifdef DXR_LEIA_HAS_SR_V2
#include <sr/sr_vk.h>
#include <sr/sr_weaver.h>
#ifdef DXR_LEIA_HAS_SR_MULTI_WIN
#include <sr/sr_display.h> // SrDisplayBindingInfo (multi-screen M6)
#endif
#endif

#include <sr/world/display/display.h>
#include <sr/sense/display/switchablehint.h>
#include <sr/utility/exception.h>

#include <windows.h>
#include <sysinfoapi.h>

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <iostream>

/*!
 * Main structure holding SR context and weaver state.
 */
struct leiasr
{
	// Vulkan resources
	VkDevice device = nullptr;
	VkPhysicalDevice physicalDevice = nullptr;
	VkQueue graphicsQueue = nullptr;
	VkCommandPool commandPool = nullptr;
	VkCommandBuffer commandBuffer = nullptr;

	// SR SDK objects
	SR::SRContext *context = nullptr;
	//! Opaque SR::IVulkanWeaver1*, only ever dereferenced through `weaver_ops`
	//! (its vtable layout depends on which weaver DLL was loaded).
	void *weaver = nullptr;
	//! Dispatch table matching the loaded weaver's ABI; null iff `weaver` is null.
	//! On the v2 path this is `leia_vk_weaver_ops_v2()` and `weaver` is an
	//! `SrWeaver` — every per-frame call site is unchanged either way.
	const struct leia_vk_weaver_ops *weaver_ops = nullptr;
	SR::SwitchableLensHint *lens_hint = nullptr;

#ifdef DXR_LEIA_HAS_SR_V2
	//! v2 objects. `instance_v2 != nullptr` is this arm's v1/v2 discriminant
	//! (unlike the other arms, `weaver` is non-null on BOTH paths).
	SrInstance instance_v2 = nullptr;
	SrLens lens_v2 = nullptr;
	//! Per-display user presence (SR event 20): the monitor on instance_v2,
	//! and its published leia_sr_presence. The state lives HERE, not in the
	//! monitor, so a frame-thread read never races the monitor's destroy.
	struct leia_sr_presence_monitor *presence = nullptr;
	std::atomic<int32_t> presence_state{0};
	//! MANAGED/MANUAL tracking-loss mode (the runtime's set_eye_tracking_mode),
	//! reconciled onto whichever weaver is current at each presence read.
	struct leia_sr_v2_loss_mode_sync loss_mode;
	//! The weaver waits at tracking policy OFF for its first 3D enable
	//! (leia_sr_v2_weaver_apply_tracking_policy, 2D start).
	std::atomic<bool> tracking_held_off{false};
#endif

	// Display dimensions in meters (for Kooima FOV calculation)
	float display_width_m = 0.0f;
	float display_height_m = 0.0f;
	bool display_dims_valid = false;

	// Display pixel resolution (for window metrics computation)
	uint32_t display_pixel_width = 0;
	uint32_t display_pixel_height = 0;
	bool display_pixel_dims_valid = false;

	// Display screen position (for diagnostic logging and window metrics)
	int32_t display_screen_left = 0;
	int32_t display_screen_top = 0;
	int32_t display_screen_right = 0;
	int32_t display_screen_bottom = 0;

	// Recommended view texture dimensions from SR display
	uint32_t recommended_view_width = 0;
	uint32_t recommended_view_height = 0;
	bool recommended_dims_valid = false;

	// Window handle (stored for window metrics queries)
	HWND windowHandle = nullptr;

	// Thread-safe eye position storage (for getPredictedEyePositions)
	std::mutex eyeMutex;

	// --- Adaptive weave-latency estimation (VK), microseconds ---------------
	// Verified against the LeiaSR source at v1.37.1 (2026-08-08). Both setters
	// write the SAME `latency` member on WeaverBaseImpl, and BOTH consumers
	// below read it:
	//
	//   setLatency(L)        -> latency = L, useLatencyInFrames = false  [raw]
	//   setLatencyInFrames(N)-> per weave: latency = min(1e6 * (N * avgWeaveInterval_s
	//                                     + 1/monitorRefreshRate), 150000)
	//
	//   weave  : predictingWeaverTracker->predict(latency, weaverPosition)
	//            -> WeaverPositionPredictor: predictionTime = 1e-6 * latency  [RAW]
	//   app-facing getPredictedEyePositions()
	//            -> EyePairPredictor: predictionTime = 1e-6 * latency + (1/60/2)
	//               (a HARDCODED 60 Hz half-frame — see the upstream report;
	//                it does NOT affect the weave, only the eye positions we
	//                hand the runtime for the app's camera.)
	//
	// WHY WE STILL SYNTHESIZE THE HORIZON rather than use setLatencyInFrames:
	// we push the runtime's MEASURED weave->scanout residual, which is exact
	// per-path and per-panel; the frames path can only ever be a heuristic
	// (N pinned by us, times the weaver's own cadence average). Measured beats
	// estimated, so this is a deliberate choice, not a workaround for a broken
	// API. Because setLatency() clears useLatencyInFrames, it is honored by
	// EVERY SR version — so no version gate is needed or wanted here (and one
	// would be unreliable: the VK frames-path fix landed in some v1.37.1-*
	// lineages but NOT the plain v1.37.1 tag).
	//
	// STALE CLAIM CORRECTED: this block used to say setLatencyInFrames() is a
	// no-op in VK with the conversion commented out ("todo:????"). That was
	// fixed upstream — VulkanWeaverBase now derives from WeaverBaseImpl and the
	// VK weave path calls updateLatencyState() (LeiaSR commit e0a523065,
	// 2026-05-08, "Simplify Vulkan weaver"). Do not remove this block on that
	// premise.
	//
	// LATE LATCHING STATUS (verified against the pinned SDK's exact source,
	// 2026-08-28): VK late latching IS implemented in the tree our v2 pin
	// (LeiaSR-SDK-1.37.0+1502.1b85d46d17) was built from — vkweaver's weave()
	// back-patches in-flight frames' geometry, and it defaults ON
	// (WeaverBaseImpl: lateLatchingEnabled = !GetLateLatchingForceOff()),
	// contradicting sr_weaver.h's "disabled by default" doc. It requires
	// weaveSubmitted() after every weave — which this plug-in wires and the
	// runtime calls — but it only engages with >=2 frames in flight, and the
	// runtime's vk_native compositor host-waits this DP's weave fence right
	// after the submit (depth 1: this DP is not self-submitting, so the
	// ADR-055 no-host-wait chain never applies; runtime #837 deferred present
	// was measured null and removed). The latch is therefore armed but inert,
	// and the horizon estimate below carries the whole prediction.
	//
	// Motion-to-photon is structurally ADDITIVE, not a single multiplier:
	//     horizon = N_buffered * frame_interval  +  T_display
	// The first term scales with the app's frame period (1/fps) — N_buffered
	// frames sit in the swapchain, each ~one frame "old". The second term is a
	// CONSTANT tied to the PANEL refresh (scanout/raster), independent of app
	// fps — ~one 60 Hz refresh = 16667 us. A pure multiplicative factor would
	// wrongly scale the display term with fps; keep it separate.
	bool     adaptive_latency_enabled = true;
	float    latency_frames_factor = 1.0f;   // N_buffered (frames in flight)
	uint64_t display_term_us = 16667;        // T_display, constant (~1 panel refresh @60Hz)
	uint64_t latency_min_us = 5000;          // clamp floor
	uint64_t latency_max_us = 60000;         // clamp ceiling
	uint64_t latency_fixed_us = 0;           // >0 => bypass adaptive, set once
	double   latency_ema_alpha = 0.15;       // EMA smoothing for frame interval
	uint64_t prev_weave_ns = 0;              // timestamp of previous weave()
	double   ema_interval_ns = 0.0;          // smoothed weave interval (ns)
	uint64_t last_set_latency_us = 0;        // last value pushed to setLatency()

	// Measured weave→scanout residual from the runtime's timing feedback
	// loop (xrt_display_processor_vk set_frame_timing). When fresh, it
	// REPLACES the heuristic: exact per-path, per-panel-Hz horizon.
	uint64_t measured_r_us = 0;
	uint64_t measured_seen_ns = 0;

	// #206: per-weave FORWARD horizon from the runtime's vsync-locked vblank
	// grid (xrt_display_processor_vk set_predicted_scanout). When fresh it
	// outranks BOTH paths below and is fed RAW — no EMA (a smoothed estimate
	// of a non-constant quantity is the failure mode it replaces) and no
	// deadband (setLatency is a plain store in the SDK; a deadband would
	// quantise the very signal).
	uint64_t forward_horizon_us = 0;
	uint64_t forward_seen_ns = 0;
	uint64_t forward_stamp_us = 0;       //!< QPC us (srGetTimeUs clock) when the horizon arrived; 0 = unknown
	bool     forward_logged = false;
	bool     target_fallback_logged = false; //!< one WARN: heuristic ran in target mode
	// DXR_LEIA_SR_TARGET_STATS=1: per-5-s summary of the horizon pushed as the
	// target (this arm has no predict trace). Diagnostic only.
	int tstats_on = -1;
	uint32_t tstats_n = 0, tstats_forward = 0;
	double tstats_sum_us = 0.0, tstats_min_us = 0.0, tstats_max_us = 0.0;
	uint64_t tstats_last_us = 0;
	double   measured_ema_us = 0.0;

	// --- Absolute weave target time (default where SR reports panel timing) -
	// Lets this weaver express the horizon as the INSTANT the frame's scan-out
	// starts instead of a duration. TARGET_TIME (auto by default;
	// DXR_LEIA_SR_TARGET_TIME or the setting override) decides per weaver.
	// Engages once per weaver and is then never cleared and never toggled --
	// a sticky target must not be mixed with setLatency, and the SDK 1584
	// clear/toggle paths were broken. See leia_sr_v2_common.h.
	int      target_state = 0;              //!< enum leia_sr_target_state
	bool     target_pending = false;        //!< a target was set for the weave now running
	bool     target_logged = false;         //!< one-shot acceptance log already fired
	uint64_t target_pending_us = 0;         //!< the absolute target we set
	uint64_t target_pending_horizon_us = 0; //!< the horizon it was built from
	struct leia_sr_v2_warn_latches target_warn = {}; //!< per-weaver one-shot WARN latches
	struct leia_sr_v2_panel_timing_log panel_timing = {}; //!< stamp-to-light log (engaged weavers)
	//! srWeaverPredictEyePositionsAt: 0 not yet asked, 1 usable, 2 not.
	std::atomic<int> predict_at_state{0};
	std::atomic<bool> predict_at_past_logged{false};
	std::atomic<bool> predict_at_far_logged{false};

	// --- #158 SR platform restart detection -------------------------------
	// Reporting only on this arm. Unlike D3D11 — which rebuilds its SDK
	// objects IN PLACE off a detached worker, behind the async_state gate every
	// entry point already honours — there is no async create/publish machinery
	// here, so there is no safe point at which to swap the weaver out from
	// under the render thread. A generation change is therefore reported as
	// STALE, and the remedy is the caller recreating the display processor.
	// TODO(#158 follow-up): port the D3D11 in-place reconnect.
	uint64_t platform_generation = 0;  //!< Incarnation at create (0 = unknown).
	bool warned_platform_down = false; //!< One-shot WARN edges: the poll runs at
	bool warned_client_skew = false;   //!< ~1 Hz forever, so a plain log would be
	bool warned_stale = false;         //!< per-frame-class bloat.

	// --- Multi-screen M6: per-screen weaver (create_dp_vk_for_screen) -----
	// The Vulkan twin of the D3D11 arm's block (leia_sr_d3d11.cpp). An
	// unbound instance (every leiasr_create caller) keeps SDK routing and
	// none of this is read: single-screen behaviour is byte-identical.
	//! Created for ONE screen: plan EXTERNAL routing + display binding.
	bool screen_bound = false;
	//! The SR display to bind (0 = unknown ⟹ routing only).
	uint64_t bind_display_id = 0;
	//! The binding's desktop origin: what get_display_pixel_info and the
	//! window metrics use instead of the SR location (runtime #2311). Set
	//! before the create.
	struct leia_win_screen_origin bind_origin = {false, 0, 0};
	//! #480: the bound panel's EDID while SR listed its id (0 = not seen), for a re-key.
	uint16_t bind_edid_manufacturer = 0;
	uint16_t bind_edid_product = 0;
	uint32_t bind_edid_serial = 0;
	std::atomic<bool> bind_origin_logged{false};
	//! What the create ended up with (for logs and the per-frame paths).
	bool external_routed = false;
	//! The SDK's WndProc drag phase-snap is live on our window, so
	//! snap_window_rect declines (one owner per window, runtime#2593).
	bool sdk_drag_snap = false;
	bool display_bound = false;
	bool binding_refused = false;
	//! The weaver reads its phase from the present origin + viewport only
	//! (EXTERNAL without a window). Applied before every weave.
	bool needs_present_origin = false;
	std::atomic<int32_t> present_origin_x{0};
	std::atomic<int32_t> present_origin_y{0};
	//! The runtime's active (tracked) display id, 0 = unknown.
	uint64_t active_display_id = 0;
	//! The bound display has no tracker of its own: a fixed nominal viewer is
	//! pinned, re-applied before every weave (David 2026-10-07).
	bool viewer_pinned = false;
	//! SR_SIMULATED_VIEWER is in effect on this weaver (never with
	//! @ref viewer_pinned): its TRACKING is the viewer. Set at weaver create.
	bool env_viewer = false;
#ifdef DXR_LEIA_HAS_SR_MULTI_VIEWER
	//! #446: the MULTI_VIEWER setting's override as applied to this weaver
	//! (leia_sr_v2_apply_multiviewer). Re-arms on a new weaver handle.
	struct leia_sr_v2_mv_state mv = {};
	//! The declared 3D entry this weaver's DP was told to draw
	//! (set_output_entry); 0 = never told: the head device's entry.
	std::atomic<uint32_t> mv_entry{0};
#endif
	//! lens_v2 is bound to bind_display_id (SR D3): disabled before destroy.
	bool lens_bound = false;
	//! This segment has a tracker of its own (the active display, or SR D4).
	bool segment_tracked = true;
	float pin_left_mm[3] = {0.0f, 0.0f, 0.0f};
	float pin_right_mm[3] = {0.0f, 0.0f, 0.0f};
	bool pin_eyes_logged = false;
	//! Last 2D/3D state logged for a screen-bound lens (-1 = none).
	int lens_logged = -1;
};

namespace {

/*!
 * Create and wait for the SR context to become ready.
 */
bool
CreateSRContext(double maxTime, leiasr &sr)
{
	const double startTime = (double)GetTickCount64() / 1000.0;

	// Create SR context.
	while (sr.context == nullptr) {
		try {
			sr.context = leia_sr_serialized([&] { return SR::SRContext::create(); });
			break;
		} catch (SR::ServerNotAvailableException e) {
			// Ignore errors because SR may be starting-up.
		}

		std::cout << "Waiting for context" << std::endl;

		// Wait a bit.
		Sleep(100);

		// Abort if we exceed the maximum allowed time.
		double curTime = (double)GetTickCount64() / 1000.0;
		if ((curTime - startTime) > maxTime)
			break;
	}

	// Get display manager (modern API) and wait for display to be ready.
	SR::IDisplayManager *displayManager = nullptr;
	SR::IDisplay *display = nullptr;
	bool displayReady = false;

	try {
		displayManager = SR::GetDisplayManagerInstance(*sr.context);
		if (displayManager == nullptr) {
			U_LOG_E("Failed to get SR DisplayManager instance");
			return false;
		}
	} catch (...) {
		U_LOG_E("Exception getting SR DisplayManager - requires runtime version 1.34.8-RC1 or later");
		return false;
	}

	while (sr.context && !displayReady) {
		display = displayManager->getPrimaryActiveSRDisplay();
		if (display != nullptr && display->isValid()) {
			// Get the display location, and when it is valid, the device is ready.
			SR_recti displayLocation = display->getLocation();
			int64_t width = displayLocation.right - displayLocation.left;
			int64_t height = displayLocation.bottom - displayLocation.top;
			if ((width != 0) && (height != 0)) {
				displayReady = true;

				// Cache display dimensions in meters for Kooima FOV calculation
				// Use SR SDK's physical size API (returns cm, convert to meters)
				float raw_width_cm = display->getPhysicalSizeWidth();
				float raw_height_cm = display->getPhysicalSizeHeight();
				sr.display_width_m = raw_width_cm / 100.0f;
				sr.display_height_m = raw_height_cm / 100.0f;
				sr.display_dims_valid = true;

				// Cache display screen position for diagnostic logging
				sr.display_screen_left = (int32_t)displayLocation.left;
				sr.display_screen_top = (int32_t)displayLocation.top;
				sr.display_screen_right = (int32_t)displayLocation.right;
				sr.display_screen_bottom = (int32_t)displayLocation.bottom;

				// Cache display pixel resolution
				sr.display_pixel_width = static_cast<uint32_t>(width);
				sr.display_pixel_height = static_cast<uint32_t>(height);
				sr.display_pixel_dims_valid = true;

				// Cache recommended view texture dimensions
				sr.recommended_view_width = display->getRecommendedViewsTextureWidth();
				sr.recommended_view_height = display->getRecommendedViewsTextureHeight();
				sr.recommended_dims_valid = (sr.recommended_view_width > 0 && sr.recommended_view_height > 0);

				U_LOG_W("SR display (modern API): %ldx%ld px, physical %.2fcm x %.2fcm = %.4fm x %.4fm",
				        (long)width, (long)height,
				        raw_width_cm, raw_height_cm,
				        sr.display_width_m, sr.display_height_m);
				U_LOG_W("SR display screen position: left=%d top=%d right=%d bottom=%d",
				        sr.display_screen_left, sr.display_screen_top,
				        sr.display_screen_right, sr.display_screen_bottom);
				U_LOG_W("SR recommended view texture: %ux%u per eye",
				        sr.recommended_view_width, sr.recommended_view_height);

				break;
			}
		}

		std::cout << "Waiting for display" << std::endl;

		// Wait a bit.
		Sleep(100);

		// Abort if we exceed the maximum allowed time.
		double curTime = (double)GetTickCount64() / 1000.0;
		if ((curTime - startTime) > maxTime)
			break;
	}

	// Create SwitchableLensHint for 2D/3D mode switching
	if (sr.context != nullptr && displayReady) {
		try {
			sr.lens_hint = SR::SwitchableLensHint::create(*sr.context);
			U_LOG_W("SR SwitchableLensHint created successfully");
		} catch (...) {
			sr.lens_hint = nullptr;
			U_LOG_W("SR SwitchableLensHint not available on this display");
		}
	}

	// Return if we have a valid context and device is ready.
	return (sr.context != nullptr) && displayReady;
}

#ifdef DXR_LEIA_HAS_SR_V2
/*!
 * The v2 creation sequence for the Vulkan arm.
 *
 * Creation is the one operation NOT routed through `leia_vk_weaver_ops`: it
 * needs the `SrInstance`, which the shared vtable signature has no room for.
 * Every per-frame call still goes through the table, so no call site changes.
 *
 * @warning `srCreateWeaverVulkan` SUBMITS to `graphics_queue` and then waits for it
 * to go idle (transient uploads for the correction texture and vertex buffers).
 * That stalls the queue we hand it — which is the application's main graphics
 * queue, not a private one. Acceptable only because this runs once at
 * display-processor creation; do not move it onto a per-frame or resize path.
 */
bool
create_v2(double max_time,
          HWND hwnd,
          VkDevice device,
          VkPhysicalDevice physical_device,
          VkQueue graphics_queue,
          VkCommandPool command_pool,
          leiasr &sr,
          bool *out_unsupported)
{
	if (out_unsupported != nullptr) {
		*out_unsupported = false;
	}
	if (!leia_sr_v2_create_instance(max_time, &sr.instance_v2)) {
		return false;
	}

	// #480: SR re-keys a panel when its FPC pairs (an EDID_ONLY id is a hash until
	// then), so a bound weaver binds the id SR lists now, not the one it was made for.
	if (sr.screen_bound) {
		sr.bind_display_id = leia_sr_v2_current_display_id(sr.bind_display_id, &sr.bind_origin,
		                                                   &sr.bind_edid_manufacturer, &sr.bind_edid_product,
		                                                   &sr.bind_edid_serial, "Vulkan");
	}

	// Multi-screen M6: what the runtime can do, and what this DP will ask for.
	// An unbound DP gets an empty plan (SDK routing, no binding) — today's
	// single-screen behaviour, byte-identical.
	struct leia_win_sr_multi_caps mcaps = {};
	struct leia_win_sr_weaver_plan plan = {};
	if (sr.screen_bound) {
		leia_sr_v2_query_multi_caps(sr.instance_v2, &mcaps);
		plan = leia_win_sr_plan_weaver(&mcaps, true, hwnd != nullptr, sr.bind_display_id);
		U_LOG_W(
		    "SR Vulkan per-screen weaver: display 0x%016llx, window %p, caps{known=%d external=%d snap=%d "
		    "binding=%d maxBound=%u} -> plan{external=%d keep_drag_snap=%d bind=%d}",
		    (unsigned long long)sr.bind_display_id, (void *)hwnd, (int)mcaps.known, (int)mcaps.external_routing,
		    (int)mcaps.keep_drag_snap, (int)mcaps.display_binding, mcaps.max_bound_displays,
		    (int)plan.routing_external, (int)plan.keep_drag_snap, (int)plan.bind_display);
	}

	leia_sr_v2_display_info info{};
	// #567: a bound query whose id srCreateDisplay cannot find re-matches the panel and
	// retries once; the plan (and so the weaver's binding below) takes the id it found.
	const bool queried =
	    plan.bind_display
	        ? leia_sr_v2_query_display_bound(sr.instance_v2, hwnd, max_time, &plan.display_id, &sr.bind_origin,
	                                         &sr.bind_edid_manufacturer, &sr.bind_edid_product,
	                                         &sr.bind_edid_serial, "Vulkan", &info)
	        : leia_sr_v2_query_display(sr.instance_v2, hwnd, max_time, 0, &info);
	if (plan.bind_display) {
		sr.bind_display_id = plan.display_id;
	}
	if (!queried) {
		leia_sr_serialized([&] { return srDestroyInstance(sr.instance_v2); });
		sr.instance_v2 = nullptr;
		return false;
	}
	// The runtime's ACTIVE display — the one its tracker follows — so a weaver
	// bound to any other display knows it must pin a viewer. An unbound query
	// answers it (0 = the runtime did not say; then nothing is ever pinned).
	if (plan.bind_display) {
		leia_sr_v2_display_info active{};
		if (leia_sr_v2_query_display(sr.instance_v2, nullptr, max_time, 0, &active)) {
			sr.active_display_id = active.display_id;
		}
	}

	sr.display_width_m = info.width_m;
	sr.display_height_m = info.height_m;
	sr.display_dims_valid = true;
	sr.display_pixel_width = info.pixel_width;
	sr.display_pixel_height = info.pixel_height;
	sr.display_pixel_dims_valid = true;
	sr.display_screen_left = info.screen_left;
	sr.display_screen_top = info.screen_top;
	sr.display_screen_right = info.screen_left + (int32_t)info.pixel_width;
	sr.display_screen_bottom = info.screen_top + (int32_t)info.pixel_height;
	sr.recommended_view_width = info.recommended_view_width;
	sr.recommended_view_height = info.recommended_view_height;
	sr.recommended_dims_valid = info.recommended_valid;

	// The create-info is field-for-field what this arm already passes; only the
	// typenames differ. ST-5530's Sr* typedefs are 32-bit-correct by
	// construction — void* for dispatchable handles, uint64_t for
	// non-dispatchable — so these casts are widening on 64-bit and exact on 32.
	SrWeaverCreateInfoVulkan ci{};
	ci.sType = SR_TYPE_WEAVER_CREATE_INFO_VULKAN;
	ci.pNext = nullptr;
	ci.device = (SrVkDevice)device;
	ci.physicalDevice = (SrVkPhysicalDevice)physical_device;
	ci.graphicsQueue = (SrVkQueue)graphics_queue;
	ci.commandPool = (SrVkCommandPool)command_pool;
	ci.window = (SrNativeWindowHandle)hwnd;

	SrWeaver weaver = nullptr;
	SrResult wr = SR_ERROR_RUNTIME_FAILURE;
#ifdef DXR_LEIA_HAS_SR_MULTI_WIN
	// Multi-screen M6: chain routing + binding per the plan; on a refusal
	// drop the binding first, then routing (leia_win_sr_plan_weaver_fallback),
	// so a runtime that refuses an id still yields a weaver. An empty plan is
	// the plain create, exactly as before.
	for (;;) {
		SrDisplayBindingInfo binding{};
		binding.sType = SR_TYPE_DISPLAY_BINDING_INFO;
		binding.pNext = nullptr;
		binding.displayId = plan.display_id;
		SrWeaverRoutingInfo routing{};
		routing.sType = SR_TYPE_WEAVER_ROUTING_INFO;
		routing.pNext = nullptr;
		routing.mode = SR_WEAVER_ROUTING_EXTERNAL;
		routing.flags = plan.keep_drag_snap ? SR_WEAVER_ROUTING_KEEP_DRAG_SNAP_BIT : 0;
		const void *head = nullptr;
		if (plan.bind_display) {
			binding.pNext = head;
			head = &binding;
		}
		if (plan.routing_external) {
			routing.pNext = head;
			head = &routing;
		}
		ci.pNext = head;
		wr = leia_sr_serialized([&] { return srCreateWeaverVulkan(sr.instance_v2, &ci, &weaver); });
		if (SR_SUCCEEDED(wr) && weaver != nullptr) {
			break;
		}
		if ((!plan.bind_display && !plan.routing_external) || wr == SR_ERROR_FUNCTION_UNSUPPORTED) {
			break; // the plain create failed (or no Vulkan surface): reported below
		}
		U_LOG_W("srCreateWeaverVulkan refused plan{external=%d bind=%d id=0x%016llx}: %s (%d) — falling back",
		        (int)plan.routing_external, (int)plan.bind_display, (unsigned long long)plan.display_id,
		        leia_sr_v2_result_str(wr), (int)wr);
		if (plan.bind_display) {
			sr.binding_refused = true;
		}
		weaver = nullptr;
		if (!leia_win_sr_plan_weaver_fallback(&plan)) {
			break;
		}
	}
#else
	wr = leia_sr_serialized([&] { return srCreateWeaverVulkan(sr.instance_v2, &ci, &weaver); });
#endif
	sr.external_routed = plan.routing_external;
	// The SDK can only subclass a window of THIS process. A window owned by
	// another process (the DisplayXR Browser's Chrome window under the
	// service's XR_DXR_weave route) gets no SDK hook, and the caller's
	// explicit snap is its only snapper, so it must not be declined.
	sr.sdk_drag_snap = leia_win_sr_plan_sdk_owns_drag_snap(&plan, leia_win_hwnd_in_this_process(hwnd));
	sr.display_bound = plan.bind_display;
	sr.needs_present_origin = leia_win_sr_plan_needs_present_origin(&plan, hwnd != nullptr);
	if (!SR_SUCCEEDED(wr) || weaver == nullptr) {
		// SR_ERROR_FUNCTION_UNSUPPORTED is NOT a fault — it is the loader
		// reporting that this runtime has no Vulkan dispatch slots at all
		// (an SR Platform predating the C99 Vulkan surface, or a 32-bit build,
		// where Vulkan is not built). Vulkan is the only arm that can hit this:
		// D3D11/D3D12/GL slots have existed since the first v2 runtime, so for
		// them any creation failure really is a fault v1 would share.
		//
		// This is exactly the case v1 CAN serve, so it is the one place where
		// falling back is right rather than the silent-divergence hazard the
		// other arms guard against. `*out_unsupported` tells the caller to
		// take the v1 path instead of failing the session.
		if (wr == SR_ERROR_FUNCTION_UNSUPPORTED) {
			U_LOG_W("SR v2 has no Vulkan surface on this runtime (%s) - using the v1 weaver. "
			        "Install an SR Platform carrying the C99 Vulkan surface to use v2 here.",
			        leia_sr_v2_result_str(wr));
		} else {
			U_LOG_E("srCreateWeaverVulkan failed: %s (%d)", leia_sr_v2_result_str(wr), (int)wr);
		}
		leia_sr_serialized([&] { return srDestroyInstance(sr.instance_v2); });
		sr.instance_v2 = nullptr;
		if (out_unsupported != nullptr) {
			*out_unsupported = (wr == SR_ERROR_FUNCTION_UNSUPPORTED);
		}
		return false;
	}

	/*
	 * Multi-screen M6: a weaver bound to a display that is NOT the runtime's
	 * active one has no tracker of its own until SR D4 (eyeTrackerPerDevice):
	 * it pins the nominal viewer below and never initialises its instance — a
	 * running tracker feed of "no face" is exactly what would drive it back to
	 * 2D. Once the runtime reports a tracker per device, it is tracked like
	 * the active one. The same rule as the D3D11 arm (leia_win_sr_plan_*).
	 */
	const bool segment_tracked =
	    leia_win_sr_plan_segment_tracked(&mcaps, sr.display_bound ? sr.bind_display_id : 0, sr.active_display_id);
	const bool pin_viewer =
	    !segment_tracked &&
	    leia_win_sr_plan_pin_simulated_viewer(sr.display_bound ? sr.bind_display_id : 0, sr.active_display_id);
	sr.segment_tracked = segment_tracked;
	/*
	 * Per-display user presence (SR event 20): HERE, between the weaver
	 * create and srInitialize, because senses and their callbacks must exist
	 * before initialize starts them. Only when this instance WILL initialise:
	 * a pinned (untracked) segment has no camera of its own to report.
	 */
	if (!pin_viewer) {
		sr.presence = leia_sr_presence_monitor_create(sr.instance_v2, mcaps.display_user_presence, info.display_id,
		                                               "VK", &sr.presence_state);
		leia_sr_v2_weaver_apply_tracking_policy(weaver, &sr.tracking_held_off, "VK");
	}
	sr.env_viewer = leia_sr_v2_env_simulated_viewer(pin_viewer, "VK");
	if (!pin_viewer && !leia_sr_v2_initialize(sr.instance_v2)) {
		leia_sr_presence_monitor_destroy(&sr.presence);
		leia_sr_serialized([&] { return srDestroyWeaver(weaver); });
		leia_sr_serialized([&] { return srDestroyInstance(sr.instance_v2); });
		sr.instance_v2 = nullptr;
		return false;
	}

	// (sr.weaver / sr.weaver_ops assigned above, before enabling late latching.)

	srWeaverSetLatencyInFrames(weaver, 1);

	// Late latching on Vulkan REQUIRES the submit hook, because the compositor
	// owns the vkQueueSubmit and the weaver cannot mark the frame in flight
	// itself. leiasr_enable_late_latching refuses to enable without it.
	//
	// The hook is necessary, not sufficient: the latch patches frames that are
	// queued but not yet executed, so it only engages with >=2 frames in
	// flight. The runtime's vk_native compositor waits on the weave fence
	// immediately after submitting (depth 1), so on today's hosts the latch is
	// ARMED BUT INERT. We keep it enabled anyway — it is harmless, and correct
	// the moment a host queues deeper — but must not log it as effective: the
	// SDK's own header (sr_vk.h / sr_weaver.h) warns that an "enabled" latch
	// that never runs is the state that lets a latency predictor stand down.
	// The plug-in has no way to learn the host's queue depth (no DP slot
	// carries it), so the log states the condition instead of asserting it.
	// DisplayXR's late weave already gives the latency win this latch targets
	// (docs/late-latching.md).
	sr.weaver = (void *)weaver;
	sr.weaver_ops = leia_vk_weaver_ops_v2();
	if (pin_viewer) {
		// Multi-screen M6: a pinned (untracked) weaver has no predictor to
		// latch from — late latching pulls eyes from the tracker at weave
		// time, which on a non-active display is "no face" = the 2D pair.
		(void)leiasr_enable_late_latching(&sr, false);
	} else if (leiasr_enable_late_latching(&sr, true)) {
		U_LOG_W("SR Vulkan late latching: armed (submit hook wired; engages only with >=2 frames in "
		        "flight - DisplayXR hosts run depth 1, so it is inert)");
	} else {
		U_LOG_W("SR Vulkan late latching: not enabled (unsupported, or the enable did not take)");
	}

	/*
	 * The lens. An unbound DP (every pre-M6 caller) and a screen-bound DP on
	 * the active display take the plain (active-display) lens, as always. A
	 * DP bound to another display must NOT: that handle would switch the
	 * active panel. With SR D3 (lens per device) it binds a lens to ITS
	 * display and drives it from the runtime's 2D/3D requests — its EXTERNAL
	 * weaver never votes; before D3 that screen's lens is left alone.
	 */
	const bool non_active =
	    sr.display_bound && sr.active_display_id != 0 && sr.bind_display_id != sr.active_display_id;
	const bool bind_lens = non_active && leia_win_sr_plan_bind_lens(&mcaps, &plan);
	if (!non_active) {
		leia_sr_v2_create_lens(sr.instance_v2, 0, &sr.lens_v2);
	} else if (bind_lens) {
		leia_sr_v2_create_lens(sr.instance_v2, plan.display_id, &sr.lens_v2);
		sr.lens_bound = sr.lens_v2 != nullptr;
	}
	// The lens leiasr_request_display_mode will drive: the v2 handle for a
	// screen-bound DP; for an unbound DP the lens hint, or on the v2 path
	// (no v1 SRContext, so no hint) the active-display v2 handle (#589). None =
	// nothing will ever ask this weaver for 3D, so it must not wait at OFF for it.
	if (!(sr.screen_bound ? sr.lens_v2 != nullptr : (sr.lens_hint != nullptr || sr.lens_v2 != nullptr))) {
		leia_sr_v2_weaver_tracking_no_lens(weaver, &sr.tracking_held_off, "VK");
	}
	if (non_active && segment_tracked) {
		U_LOG_W(
		    "SR Vulkan per-screen weaver: display 0x%016llx is not the active 0x%016llx but the runtime "
		    "reports a tracker per device (D4) — tracked by its own camera, no simulated viewer, lens %s",
		    (unsigned long long)sr.bind_display_id, (unsigned long long)sr.active_display_id,
		    sr.lens_bound ? "BOUND to this display" : "left to the active panel");
	}
#ifdef DXR_LEIA_HAS_SR_MULTI_WIN
	if (pin_viewer) {
		// The SDK's own no-face viewer (0, 100, 600) mm, split by a 63 mm IPD
		// — the same pair the runtime's predicted eyes collapse onto.
		sr.pin_left_mm[0] = -31.5f;
		sr.pin_left_mm[1] = 100.0f;
		sr.pin_left_mm[2] = 600.0f;
		sr.pin_right_mm[0] = 31.5f;
		sr.pin_right_mm[1] = 100.0f;
		sr.pin_right_mm[2] = 600.0f;
		SrSimulatedViewer viewer{};
		viewer.sType = SR_TYPE_SIMULATED_VIEWER;
		viewer.pNext = nullptr;
		viewer.leftEye.x = sr.pin_left_mm[0];
		viewer.leftEye.y = sr.pin_left_mm[1];
		viewer.leftEye.z = sr.pin_left_mm[2];
		viewer.rightEye.x = sr.pin_right_mm[0];
		viewer.rightEye.y = sr.pin_right_mm[1];
		viewer.rightEye.z = sr.pin_right_mm[2];
		const SrResult vr = srWeaverSetSimulatedViewer(weaver, &viewer);
		sr.viewer_pinned = SR_SUCCEEDED(vr);
		U_LOG_W(
		    "SR Vulkan per-screen weaver: display 0x%016llx is not the active 0x%016llx — simulated "
		    "nominal viewer %s, lens %s",
		    (unsigned long long)sr.bind_display_id, (unsigned long long)sr.active_display_id,
		    sr.viewer_pinned ? "PINNED" : "REFUSED (will fall back to 2D)",
		    sr.lens_bound ? "BOUND to this display (D3)"
		                  : (bind_lens ? "bind REFUSED — left to the active panel"
		                               : "left to the active panel (runtime predates D3)"));
	}
#endif

	U_LOG_W("SR Vulkan weaver created via the v2 C API%s%s%s", sr.external_routed ? " (EXTERNAL routing" : "",
	        sr.external_routed ? (sr.display_bound ? ", display bound)" : ")") : "",
	        sr.needs_present_origin ? " [windowless: phase from the present origin]" : "");
	return true;
}
#endif // DXR_LEIA_HAS_SR_V2

/*!
 * Create the SR Vulkan weaver (v1 path).
 */
bool
CreateSRWeaver(SR::SRContext *context,
               VkDevice device,
               VkPhysicalDevice physicalDevice,
               VkQueue graphicsQueue,
               VkCommandPool commandPool,
               HWND hWnd,
               leiasr *out)
{
	// Resolve which weaver DLL this machine needs (SR >= 1.37 machine weaver,
	// bundled stamp-aware weaver for 1.36.x, or the bundled legacy weaver for a
	// pre-stamp core) and bind the matching vtable. Cached after the first call.
	const struct leia_vk_weaver_backend *backend = leia_vk_weaver_select_backend();
	if (backend == nullptr) {
		U_LOG_E("Failed to create SR Vulkan weaver: no usable weaver DLL on this machine");
		return false;
	}

	int err = 0;
	out->weaver = backend->ops->create(backend->create_fn, context, device, physicalDevice, graphicsQueue,
	                                   commandPool, hWnd, &err);
	if (out->weaver == nullptr) {
		U_LOG_E("Failed to create SR Vulkan weaver: %d (weaver '%ls')", err, backend->dll_path);
		return false;
	}
	out->weaver_ops = backend->ops;

	return true;
}

/* --- absolute weave target time -------------------------------------- *
 * This arm reaches its weaver through `leia_vk_weaver_ops`, so unlike the
 * D3D11/D3D12 arms (typed `SrWeaver` member) the branch here is the table
 * pointer: v1 backends leave `set_target_time` NULL and target mode simply
 * never engages. That difference is exactly why the three arms keep a small
 * identical-shaped helper each instead of one shared one — a shared version
 * would need a void* or a template to span both shapes. Everything that is not
 * arm-specific (per-weaver decision, probe classification, clock gate, clock read,
 * acceptance log) lives once, in leia_sr_v2_common.cpp.
 * ---------------------------------------------------------------------- */

/*!
 * Has target mode engaged for this weaver? Probes at most once, then latches.
 */
bool
w_target_time_available(leiasr *sr)
{
#ifdef DXR_LEIA_HAS_SR_V2
	if (sr->target_state == LEIA_SR_TARGET_AVAILABLE) {
		return true;
	}
	if (sr->target_state == LEIA_SR_TARGET_UNAVAILABLE) {
		return false;
	}

	// v1 backends leave the slot NULL. The decision (TARGET_TIME: auto by
	// default, on / off as overrides) comes before any target-time call: a
	// weaver that is not wanted never sees one, not even the probe.
	if (sr->instance_v2 == nullptr || sr->weaver == nullptr || sr->weaver_ops == nullptr ||
	    sr->weaver_ops->set_target_time == nullptr ||
	    !leia_sr_v2_target_time_wanted(static_cast<SrWeaver>(sr->weaver), "VK")) {
		sr->target_state = LEIA_SR_TARGET_UNAVAILABLE;
		return false;
	}

	// Clock gate BEFORE the probe: if srGetTimeUs is not the clock it
	// documents, we never call srWeaverSetTargetTime at all -- not even with
	// the probe's 0.
	if (!leia_sr_v2_clock_gate(sr->instance_v2, "VK")) {
		sr->target_state = LEIA_SR_TARGET_UNAVAILABLE;
		return false;
	}

	// THE PROBE, and the ONLY call in the plug-in that passes 0. Safe only
	// because it runs before any real target has ever been set on this weaver:
	// nothing for the broken clear (defect 1) to fail to restore, no
	// target-mode cadence state to starve (defect 2). A REAL weaver, because
	// the loader null-checks the handle BEFORE the dispatch slot -- a
	// null-handle call is not a capability probe (#625).
	const SrResult r = (SrResult)sr->weaver_ops->set_target_time(sr->weaver, 0);
	if (!leia_sr_v2_target_time_probe_ok(r, "VK", &sr->target_warn)) {
		sr->target_state = LEIA_SR_TARGET_UNAVAILABLE;
		return false;
	}

	sr->target_state = LEIA_SR_TARGET_AVAILABLE;
	U_LOG_W("Leia VK target time: ENGAGED - every weave from here sets a fresh absolute "
	        "target; never cleared, never toggled, setLatency no longer pushed");
	return true;
#else
	(void)sr;
	return false;
#endif
}

/*!
 * Express @p horizon_us as an absolute target for the weave about to run.
 * Weave thread only. On failure the previous (sticky) target stands.
 */
void
w_push_target_time(leiasr *sr, uint64_t horizon_us, uint64_t base_us)
{
#ifdef DXR_LEIA_HAS_SR_V2
	// Clamp OURSELVES -- the SDK documents the same 150 ms ceiling but its
	// bounds handling is what defect 2 is about. Floor is 0 by construction.
	const uint64_t horizon = horizon_us > (uint64_t)LEIA_SR_TARGET_MAX_HORIZON_US
	                             ? (uint64_t)LEIA_SR_TARGET_MAX_HORIZON_US
	                             : horizon_us;

	// base_us != 0: the instant the runtime's horizon was measured from
	// (stamped on arrival, same clock) -- the target is then the vblank the
	// runtime computed, with no second clock read. 0: the horizon is the
	// plug-in's own estimate, anchored to now.
	uint64_t now_us = base_us;
	if (now_us == 0 && !leia_sr_v2_now_us(sr->instance_v2, &now_us, "VK", &sr->target_warn)) {
		return;
	}

	const uint64_t target_us = now_us + horizon;
	if (target_us == 0) {
		// Unreachable in practice (srGetTimeUs is microseconds since boot, so a
		// live weave cannot read 0), but 0 is the SDK's CLEAR and 1584's clear
		// is broken. Making that a property of the code rather than of the
		// arithmetic keeps the invariant checkable by grep: the only call that
		// passes 0 is the one-shot probe above.
		return;
	}
	const SrResult r = (SrResult)sr->weaver_ops->set_target_time(sr->weaver, target_us);
	if (!SR_SUCCEEDED(r)) {
		static bool warned = false;
		if (!warned) {
			U_LOG_W("Leia VK target time: srWeaverSetTargetTime failed mid-run: %s (%d)",
			        leia_sr_v2_result_str(r), (int)r);
			warned = true;
		}
		return;
	}

	sr->target_pending_us = target_us;
	sr->target_pending_horizon_us = horizon;
	sr->target_pending = true;
#else
	(void)sr;
	(void)horizon_us;
	(void)base_us;
#endif
}

/*!
 * One-shot acceptance log. MUST be called immediately after the weave returns:
 * the target resolves to a horizon INSIDE srWeaverWeave, so a read taken before
 * it would report the previous weave.
 */
void
w_log_target_acceptance(leiasr *sr)
{
#ifdef DXR_LEIA_HAS_SR_V2
	if (sr->target_state == (int)LEIA_SR_TARGET_AVAILABLE) {
		// AVAILABLE implies the v2 backend (only it fills set_target_time),
		// so the opaque handle is an SrWeaver here, as for the decision.
		leia_sr_v2_panel_timing_poll(static_cast<SrWeaver>(sr->weaver), "VK", &sr->panel_timing);
	}
	if (!sr->target_pending) {
		return;
	}
	sr->target_pending = false;
	if (sr->target_logged || sr->weaver_ops->get_latency == nullptr) {
		return;
	}

	uint64_t resolved_us = 0;
	if (!sr->weaver_ops->get_latency(sr->weaver, &resolved_us)) {
		return; // next weave tries again
	}
	sr->target_logged = true;
	leia_sr_v2_log_target_accepted("VK", sr->target_pending_us, sr->target_pending_horizon_us,
	                               resolved_us);
#else
	(void)sr;
#endif
}

/*!
 * Read adaptive-latency knobs from the environment and apply the initial
 * setLatency() state. Env overrides (dev-only; product default is adaptive on):
 *   LEIA_VK_ADAPTIVE_LATENCY=0   disable adaptive estimation (keep SDK default)
 *   LEIA_VK_LATENCY_FIXED_US=N   bypass adaptive, pin setLatency(N) once (A/B)
 *   LEIA_VK_LATENCY_FRAMES=f     N_buffered, frames in flight (default 1.0)
 *   LEIA_VK_PANEL_HZ=hz          panel refresh for display term (default 60)
 *   LEIA_VK_LATENCY_DISPLAY_US=N override the constant display term in us
 *                                (default 1e6/PANEL_HZ; set 0 for pure
 *                                multiplicative A/B)
 *   LEIA_VK_LATENCY_MIN_US=N     clamp floor (default 5000)
 *   LEIA_VK_LATENCY_MAX_US=N     clamp ceiling (default 60000)
 *   LEIA_VK_LATENCY_EMA_ALPHA=a  interval smoothing 0.01..1.0 (default 0.15)
 *   DXR_LEIA_SR_TARGET_TIME / setting TARGET_TIME = auto|on|off
 *                                all arms; default auto = on where the SR
 *                                runtime answers srWeaverGetPanelTiming:
 *                                express the horizon computed below as an
 *                                ABSOLUTE target (srGetTimeUs + horizon)
 *                                instead of pushing it through setLatency;
 *                                off is the kill switch. A per-weaver probe +
 *                                clock gate still decide whether it actually
 *                                engages; see leia_sr_v2_common.h.
 */
void
ConfigureAdaptiveLatency(leiasr *sr)
{
	auto getf = [](const char *n, float def) -> float {
		const char *v = std::getenv(n);
		return (v == nullptr || v[0] == '\0') ? def : (float)atof(v);
	};
	auto getu = [](const char *n, uint64_t def) -> uint64_t {
		const char *v = std::getenv(n);
		if (v == nullptr || v[0] == '\0') return def;
		long long x = atoll(v);
		return x < 0 ? def : (uint64_t)x;
	};

	const char *en = std::getenv("LEIA_VK_ADAPTIVE_LATENCY");
	sr->adaptive_latency_enabled = !(en != nullptr && en[0] == '0');
	// Heuristic fallback keeps the classic 1-frame default: paced paths now
	// get their horizon from the runtime's MEASURED feed (set_frame_timing),
	// so the heuristic only serves never-measured paths (e.g. VK DComp
	// transparent) — where pre-late-weave pacing still applies and N=1 is
	// the correct shape. Replaces the interim DXR_LATE_WEAVE env coupling.
	sr->latency_frames_factor = getf("LEIA_VK_LATENCY_FRAMES", 1.0f);
	sr->latency_min_us = getu("LEIA_VK_LATENCY_MIN_US", 5000);
	sr->latency_max_us = getu("LEIA_VK_LATENCY_MAX_US", 60000);
	sr->latency_fixed_us = getu("LEIA_VK_LATENCY_FIXED_US", 0);
	float a = getf("LEIA_VK_LATENCY_EMA_ALPHA", 0.15f);
	sr->latency_ema_alpha = a < 0.01f ? 0.01f : (a > 1.0f ? 1.0f : a);

	// Constant display/scanout term: default to one panel refresh. PANEL_HZ
	// gives it from the refresh rate; DISPLAY_US overrides it outright (0 =
	// pure multiplicative, for A/B against the old shape).
	float panel_hz = getf("LEIA_VK_PANEL_HZ", 60.0f);
	uint64_t disp_default = (panel_hz > 1.0f) ? (uint64_t)(1.0e6 / panel_hz + 0.5) : 16667;
	sr->display_term_us = getu("LEIA_VK_LATENCY_DISPLAY_US", disp_default);

	if (sr->latency_fixed_us > 0) {
		sr->weaver_ops->set_latency(sr->weaver, sr->latency_fixed_us);
		sr->last_set_latency_us = sr->latency_fixed_us;
		U_LOG_W("Leia VK weave latency: FIXED %llu us (adaptive disabled)",
		        (unsigned long long)sr->latency_fixed_us);
	} else if (sr->adaptive_latency_enabled) {
		U_LOG_W("Leia VK weave latency: ADAPTIVE (horizon = %.2f x frame_interval + %llu us display, clamp %llu..%llu us, alpha %.2f)",
		        (double)sr->latency_frames_factor,
		        (unsigned long long)sr->display_term_us,
		        (unsigned long long)sr->latency_min_us,
		        (unsigned long long)sr->latency_max_us, sr->latency_ema_alpha);
	} else {
		U_LOG_W("Leia VK weave latency: SDK default (adaptive off, no override)");
	}
}

/*!
 * The arm's v2 `SrInstance` as an opaque pointer for the leia_sr_liveness_*
 * entry points, or NULL on the v1 path (and on a build without the v2 SDK,
 * where the member does not exist at all).
 *
 * Every liveness call site MUST pass this, stamp sites included: mixing an
 * SDK-id stamp with an SCM-derived poll would read as a restart that never
 * happened.
 */
void *
v2_instance_of(const struct leiasr *sr)
{
#ifdef DXR_LEIA_HAS_SR_V2
	return sr != nullptr ? static_cast<void *>(sr->instance_v2) : nullptr;
#else
	(void)sr;
	return nullptr;
#endif
}

/*!
 * runtime #2311: the desktop origin this instance reports — the binding's for
 * a per-screen weaver, the SR location cached at create otherwise (see
 * leia_sr_multi_win.h). Logs once when the two disagree.
 */
void
reported_origin(struct leiasr *sr, int32_t *out_left, int32_t *out_top)
{
	if (leia_win_screen_origin_pick(&sr->bind_origin, sr->display_screen_left, sr->display_screen_top, out_left,
	                                out_top) &&
	    !sr->bind_origin_logged.exchange(true, std::memory_order_relaxed)) {
		U_LOG_W("SR Vulkan per-screen weaver: SR placed the panel at (%d, %d) when this weaver was created, the "
		        "runtime bound it to the screen at (%d, %d) — reporting the binding's origin (window metrics)",
		        (int)sr->display_screen_left, (int)sr->display_screen_top, (int)*out_left, (int)*out_top);
	}
}

} // namespace anonymous

extern "C" {

xrt_result_t
leiasr_create(double maxTime,
              VkDevice device,
              VkPhysicalDevice physicalDevice,
              VkQueue graphicsQueue,
              VkCommandPool commandPool,
              void *windowHandle,
              struct leiasr **out)
{
	leiasr *sr = new leiasr;

	// NOTE: the v1 SR::SRContext is created LAZILY, in the v1 branch below —
	// NOT here. Creating it up front would open a second connection to the SR
	// server on the v2 path (which has its own SrInstance), duplicate the lens,
	// and leak the context on v2 teardown. Keep this ordering.
	{
		VkCommandBufferAllocateInfo allocInfo = {};
		allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		allocInfo.commandPool = commandPool;
		allocInfo.commandBufferCount = 1;
		vkAllocateCommandBuffers(device, &allocInfo, &sr->commandBuffer);
	}

	sr->physicalDevice = physicalDevice;
	sr->commandPool = commandPool;
	sr->graphicsQueue = graphicsQueue;
	sr->device = device;
	sr->windowHandle = (HWND)windowHandle;

	// Pass the real HWND to CreateVulkanWeaver.
	// The weaver does NOT create its own VkSwapchain — the compositor owns
	// the entire presentation pipeline (swapchain, framebuffers, present).
	// The HWND is used only for monitor detection, draw-region calculation,
	// and latency tracking. The weaver receives pre-created graphics objects
	// (command buffer, framebuffer, image views) via setCommandBuffer /
	// setOutputFrameBuffer / setInputViewTexture and records interlacing
	// commands into them.
	HWND weaverHwnd = (HWND)windowHandle;

#ifdef DXR_LEIA_HAS_SR_V2
	bool v2_vk_unsupported = false;
	if (leia_sr_api_selected() == LEIA_SR_API_V2 &&
	    create_v2(maxTime, weaverHwnd, device, physicalDevice, graphicsQueue, commandPool, *sr,
	              &v2_vk_unsupported)) {
		// v2 weaver is up; nothing else to do.
	} else if (leia_sr_api_selected() == LEIA_SR_API_V2 && !v2_vk_unsupported) {
		// A real fault, not a missing surface — do NOT silently run v1 on a
		// path the operator asked for v2 on. See leia_sr_d3d11.cpp.
		U_LOG_E("SR v2 Vulkan weaver creation failed - not falling back to v1 "
		        "(set DXR_LEIA_SR_API=v1 to force it)");
		delete sr;
		return XRT_ERROR_VULKAN;
	} else
#endif
	{
		if (!CreateSRContext(maxTime, *sr)) {
			U_LOG_E("Failed to create SR context");
			delete sr;
			return XRT_ERROR_VULKAN;
		}

		if (!CreateSRWeaver(sr->context, device, physicalDevice, graphicsQueue, commandPool, weaverHwnd,
		                    sr)) {
			U_LOG_E("Failed to create SR weaver");
			delete sr;
			return XRT_ERROR_VULKAN;
		}

		sr->context->initialize();
	}

	// EVERYTHING BELOW IS SHARED BY BOTH PATHS — the adaptive-latency policy is
	// runtime policy, not SDK plumbing.

	// Apply adaptive weave-latency policy (VK-only setLatency tuning; the app
	// never calls anything Leia-specific — we derive FPS from the weave cadence).
	ConfigureAdaptiveLatency(sr);

	// #158: stamp the SR platform incarnation we connected to, so a later poll
	// can tell "the platform restarted" from "the viewer is holding still".
	sr->platform_generation = leia_sr_liveness_platform_generation_ex(v2_instance_of(sr));

	*out = sr;

	U_LOG_W("Created leiasr instance with weaver for HWND %p", windowHandle);

	return XRT_SUCCESS;
}

xrt_result_t
leiasr_create_for_screen(double maxTime,
                         VkDevice device,
                         VkPhysicalDevice physicalDevice,
                         VkQueue graphicsQueue,
                         VkCommandPool commandPool,
                         void *windowHandle,
                         uint64_t display_id,
                         const struct leia_win_screen_origin *origin,
                         struct leiasr **out)
{
#ifdef DXR_LEIA_HAS_SR_V2
	// The per-screen surface (routing, binding, present origin, simulated
	// viewer) is v2-only. A v1 process (the bundled 1.36 stamp / legacy weaver
	// DLLs, kept on purpose for older devices) gets no per-screen DP — the
	// runtime shows that segment flat 2D rather than mis-weave it.
	if (leia_sr_api_selected() != LEIA_SR_API_V2) {
		U_LOG_W(
		    "SR Vulkan per-screen weaver: this process runs the v1 SR weaver — no per-screen DP for display "
		    "0x%016llx (that segment stays flat 2D)",
		    (unsigned long long)display_id);
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	leiasr *sr = new leiasr;
	{
		VkCommandBufferAllocateInfo allocInfo = {};
		allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		allocInfo.commandPool = commandPool;
		allocInfo.commandBufferCount = 1;
		vkAllocateCommandBuffers(device, &allocInfo, &sr->commandBuffer);
	}
	sr->physicalDevice = physicalDevice;
	sr->commandPool = commandPool;
	sr->graphicsQueue = graphicsQueue;
	sr->device = device;
	sr->windowHandle = (HWND)windowHandle;
	// The plan inputs, read by create_v2.
	sr->screen_bound = true;
	sr->bind_display_id = display_id;
	if (origin != nullptr) {
		sr->bind_origin = *origin;
	}

	bool unsupported = false;
	if (!create_v2(maxTime, (HWND)windowHandle, device, physicalDevice, graphicsQueue, commandPool, *sr,
	               &unsupported)) {
		U_LOG_W("SR Vulkan per-screen weaver for display 0x%016llx: creation failed%s",
		        (unsigned long long)display_id,
		        unsupported ? " (this SR Platform has no v2 Vulkan surface)" : "");
		if (sr->commandBuffer != VK_NULL_HANDLE) {
			vkFreeCommandBuffers(device, commandPool, 1, &sr->commandBuffer);
		}
		delete sr;
		return XRT_ERROR_VULKAN;
	}

	ConfigureAdaptiveLatency(sr);
	sr->platform_generation = leia_sr_liveness_platform_generation_ex(v2_instance_of(sr));
	*out = sr;
	U_LOG_W("Created leiasr per-screen instance for display 0x%016llx, HWND %p", (unsigned long long)display_id,
	        windowHandle);
	return XRT_SUCCESS;
#else
	(void)maxTime;
	(void)device;
	(void)physicalDevice;
	(void)graphicsQueue;
	(void)commandPool;
	(void)windowHandle;
	(void)origin;
	(void)out;
	U_LOG_W("SR Vulkan per-screen weaver: built without the SR v2 SDK — no per-screen DP for display 0x%016llx",
	        (unsigned long long)display_id);
	return XRT_ERROR_DEVICE_CREATION_FAILED;
#endif
}

void
leiasr_set_present_origin(struct leiasr *leiasr, int32_t panel_x, int32_t panel_y)
{
	if (leiasr == nullptr) {
		return;
	}
	leiasr->present_origin_x.store(panel_x, std::memory_order_relaxed);
	leiasr->present_origin_y.store(panel_y, std::memory_order_relaxed);
}

bool
leiasr_phases_from_present_origin(struct leiasr *leiasr)
{
	// Written once, by the synchronous create, before the holder is handed out.
	return leiasr != nullptr && leiasr->needs_present_origin;
}

void
leiasr_set_output_entry(struct leiasr *leiasr, uint32_t mode_index)
{
	if (leiasr == nullptr) {
		return;
	}
#ifdef DXR_LEIA_HAS_SR_MULTI_VIEWER
	const uint32_t cur = leiasr->mv_entry.load(std::memory_order_relaxed);
	leiasr->mv_entry.store(leia_multi_viewer_dp_entry(cur, mode_index, "Vulkan"), std::memory_order_relaxed);
#else
	(void)mode_index;
#endif
}

bool
leiasr_snap_window_rect(struct leiasr *leiasr,
                        int32_t origin_x,
                        int32_t origin_y,
                        int32_t target_x,
                        int32_t target_y,
                        int32_t *out_x,
                        int32_t *out_y)
{
	if (leiasr == nullptr || leiasr->weaver == nullptr) {
		return false;
	}
#ifdef DXR_LEIA_HAS_SR_V2
	// `weaver` is an SrWeaver iff instance_v2 (this arm's v1/v2 discriminant).
	if (leiasr->instance_v2 != nullptr) {
		if (leiasr->sdk_drag_snap) {
			// The SDK subclassed this window and snaps its drags itself;
			// a second snap on top of it disagrees and jitters (#2593).
			static bool logged = false;
			if (!logged) {
				logged = true;
				U_LOG_W("%s snap: SDK drag phase-snap owns this window - declining the runtime snap (#2593)",
				        "VK");
			}
			return false;
		}
		return leia_sr_v2_snap_to_phase(static_cast<SrWeaver>(leiasr->weaver), "VK", origin_x, origin_y,
		                                target_x, target_y, out_x, out_y);
	}
#endif
	(void)origin_x;
	(void)origin_y;
	(void)target_x;
	(void)target_y;
	(void)out_x;
	(void)out_y;
	return false;
}

bool
leiasr_is_screen_bound(struct leiasr *leiasr)
{
	return leiasr != nullptr && leiasr->screen_bound;
}

void
leiasr_destroy(struct leiasr *leiasr)
{
	if (leiasr == nullptr) {
		return;
	}

	U_LOG_I("leiasr_destroy: beginning cleanup");

	// WORKAROUND for SR SDK race condition in WndProcDispatcher:
	// The SR SDK's WeaverBaseImpl has a use-after-free bug where it releases
	// the lock before dereferencing the instance pointer in WndProcDispatcher.
	// This can cause crashes when window messages (especially mouse movement)
	// arrive during weaver destruction.
	//
	// Mitigation 1: Pump all pending window messages before destroying the weaver
	// to reduce the race window. This gives in-flight message handlers time to
	// complete before the weaver is destroyed.
	//
	// Not for a v2 weaver (no v1 WndProcDispatcher to race — see the v2
	// teardown below), which is every per-screen (multi-screen M6) instance
	// and, on a v2 process, the session's own: a window-handle hand-off
	// destroys those MID-SESSION, inside the app's own frame, where
	// dispatching the app's messages and sleeping 50 ms would re-enter its
	// window procedure and stall the frame.
	bool pump_messages = !leiasr->screen_bound;
#ifdef DXR_LEIA_HAS_SR_V2
	pump_messages = pump_messages && leiasr->instance_v2 == nullptr;
#endif
	if (pump_messages) {
		U_LOG_I("leiasr_destroy: pumping window messages before cleanup");
		MSG msg;
		// Process all pending messages (non-blocking)
		while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
			TranslateMessage(&msg);
			DispatchMessage(&msg);
		}
		// Small delay to let any in-flight handlers complete
		// The race window is very small, but mouse messages are high-frequency
		Sleep(50);
		// Pump again after the delay
		while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
			TranslateMessage(&msg);
			DispatchMessage(&msg);
		}
		U_LOG_I("leiasr_destroy: message pump complete");
	}

	// Mitigation 2: Explicitly destroy the weaver before deleting the context.
	// This ensures the window subclass is restored (via restoreOriginalWindowProc)
	// before the object memory is freed, reducing the race window further.
#ifdef DXR_LEIA_HAS_SR_V2
	if (leiasr->instance_v2 != nullptr) {
		// v2 teardown. No WndProc subclass to restore, so the message-pump
		// mitigations around the v1 path do not apply. There is also no v1
		// SRContext on this path — it is created lazily in the v1 branch of
		// leiasr_create precisely so this teardown has nothing to miss.
		if (leiasr->weaver != nullptr) {
			leiasr->weaver_ops->destroy(leiasr->weaver);
			leiasr->weaver = nullptr;
			leiasr->weaver_ops = nullptr;
		}
		if (leiasr->lens_v2 != nullptr) {
			// SR D3: a bound lens's request is context-owned and survives
			// srDestroyLens; a segment DP going away (the window left that
			// screen) must hand the panel back to 2D explicitly.
			if (leiasr->lens_bound) {
				(void)srLensDisable(leiasr->lens_v2);
			}
			// Frees the caller-owned handle wrapper only; see leia_sr_d3d11.cpp.
			leia_sr_serialized([&] { return srDestroyLens(leiasr->lens_v2); });
			leiasr->lens_v2 = nullptr;
			leiasr->lens_bound = false;
		}
		// The presence monitor is a sense on instance_v2: before it.
		leia_sr_presence_monitor_destroy(&leiasr->presence);
		leia_sr_serialized([&] { return srDestroyInstance(leiasr->instance_v2); });
		leiasr->instance_v2 = nullptr;

		// NOTE: this arm's destroy takes `struct leiasr *`, not a
		// pointer-to-pointer like the D3D/GL arms — there is no caller pointer
		// to null out here.
		delete leiasr;
		U_LOG_I("Destroyed VK SR weaver (v2)");
		return;
	}
#endif

	if (leiasr->weaver != nullptr) {
		U_LOG_I("leiasr_destroy: explicitly destroying weaver");
		leiasr->weaver_ops->destroy(leiasr->weaver);
		leiasr->weaver = nullptr;
		leiasr->weaver_ops = nullptr;
		U_LOG_I("leiasr_destroy: weaver destroyed");

		// Pump messages again after weaver destroy, since restoreOriginalWindowProc
		// was just called and there may be in-flight messages that got the old
		// instance pointer before the map was updated
		MSG msg;
		while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
			TranslateMessage(&msg);
			DispatchMessage(&msg);
		}
		Sleep(10);
		while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
			TranslateMessage(&msg);
			DispatchMessage(&msg);
		}
	}

	// SwitchableLensHint is managed by SRContext — do NOT delete it manually.
	// SRContext::~SRContext() calls deleteAllSenses() which cleans it up.
	// Manually deleting it causes a crash (double-free).
	leiasr->lens_hint = nullptr;

	// Clean up context (this triggers weaver destruction in SR SDK)
	if (leiasr->context != nullptr) {
		U_LOG_I("leiasr_destroy: deleting SR context");
		delete leiasr->context;
		leiasr->context = nullptr;
		U_LOG_I("leiasr_destroy: SR context deleted");
	}

	delete leiasr;

	U_LOG_I("Destroyed leiasr instance");
}

void
leiasr_weave_submitted(struct leiasr *leiasr, void *queue)
{
	if (leiasr == nullptr || leiasr->weaver == nullptr || leiasr->weaver_ops == nullptr) {
		return;
	}
	// NULL on v1 — the null-check IS the version gate, in one place.
	if (leiasr->weaver_ops->weave_submitted == nullptr) {
		return;
	}
	leiasr->weaver_ops->weave_submitted(leiasr->weaver, (VkQueue)queue);
}

bool
leiasr_enable_late_latching(struct leiasr *leiasr, bool enable)
{
	if (leiasr == nullptr || leiasr->weaver == nullptr || leiasr->weaver_ops == nullptr) {
		return false;
	}
	if (leiasr->weaver_ops->enable_late_latching == nullptr) {
		return false; // v1 path: no C99 surface, never latches.
	}
	// Refuse to enable without the submit hook. Enabling it anyway would give
	// a latch that reports success and never runs, which is worse than none —
	// a horizon predictor could stand down in its favour.
	if (enable && leiasr->weaver_ops->weave_submitted == nullptr) {
		U_LOG_W("late latching: refusing to enable without a weave-submitted hook "
		        "(it would report success and never latch)");
		return false;
	}
	return leiasr->weaver_ops->enable_late_latching(leiasr->weaver, enable);
}

void
leiasr_set_frame_timing(struct leiasr *leiasr,
                        uint64_t weave_to_scanout_ns,
                        uint64_t frame_period_ns)
{
	if (leiasr == nullptr) {
		return;
	}
	leiasr->measured_r_us = weave_to_scanout_ns / 1000;
	if (weave_to_scanout_ns > 0) {
		leiasr->measured_seen_ns = os_monotonic_get_ns();
	}
	if (frame_period_ns > 0) {
		leiasr->display_term_us = frame_period_ns / 1000;
	}
}

void
leiasr_set_predicted_scanout(struct leiasr *leiasr, uint64_t predicted_weave_to_scanout_ns)
{
	if (leiasr == nullptr) {
		return;
	}
	leiasr->forward_horizon_us = predicted_weave_to_scanout_ns / 1000;
	if (predicted_weave_to_scanout_ns > 0) {
		leiasr->forward_seen_ns = os_monotonic_get_ns();
#ifdef DXR_LEIA_HAS_SR_V2
		// The runtime measured this horizon from a QPC read it made just
		// before this call; stamp the arrival so the target is that instant.
		if (!leia_sr_v2_qpc_now_us(&leiasr->forward_stamp_us)) {
			leiasr->forward_stamp_us = 0;
		}
#endif
	}
}

void
leiasr_weave(struct leiasr *leiasr,
             VkCommandBuffer commandBuffer,
             VkImageView leftImageView,
             VkImageView rightImageView,
             VkRect2D viewport,
             int imageWidth,
             int imageHeight,
             VkFormat imageFormat,
             VkFramebuffer framebuffer,
             int framebufferWidth,
             int framebufferHeight,
             VkFormat framebufferFormat)
{
	if (leiasr == nullptr || leiasr->weaver == nullptr) {
		U_LOG_W("leiasr_weave called with null instance or weaver");
		return;
	}

	RECT rect = {};
	rect.left = viewport.offset.x;
	rect.top = viewport.offset.y;
	rect.right = rect.left + viewport.extent.width;
	rect.bottom = rect.top + viewport.extent.height;

	leiasr->weaver_ops->set_viewport(leiasr->weaver, rect);
	leiasr->weaver_ops->set_scissor_rect(leiasr->weaver, rect);
	// If caller provides a command buffer, use it; otherwise use the
	// pre-allocated one from leiasr_create(). The weaver always needs a
	// valid command buffer — passing VK_NULL_HANDLE causes a black screen,
	// and silently: v1's weave() early-returns on a null command buffer with
	// no error and no log (vkweaver.cpp:1260-1262), so the fallback above is
	// load-bearing, not defensive. The v2 C surface rejects null outright
	// (srWeaverSetCommandBufferVulkan -> SR_ERROR_VALIDATION_FAILURE), a
	// deliberate divergence from the C++ interface — so on the v2 path this
	// becomes a reported error instead of a black screen.
	VkCommandBuffer cmd = (commandBuffer != VK_NULL_HANDLE)
	                          ? commandBuffer
	                          : leiasr->commandBuffer;
	leiasr->weaver_ops->set_command_buffer(leiasr->weaver, cmd);
	leiasr->weaver_ops->set_input_view_texture(leiasr->weaver, leftImageView, rightImageView, imageWidth,
	                                           imageHeight, imageFormat);
	// Set the output framebuffer for weaving. The weaver renders to the
	// application-provided framebuffer — it does not manage its own swapchain.
	//
	// Retaining the previous framebuffer is done by NOT CALLING the setter,
	// which is what the skip below does. Do NOT "simplify" this by passing
	// VK_NULL_HANDLE through: the SDK stores the handle unconditionally,
	// including null, so passing null CLEARS the binding. Its weave() then
	// begins no render pass at all (`if (outputFramebuffer != nullptr)` guards
	// both vkCmdBeginRenderPass and vkCmdEndRenderPass), producing an invalid
	// recording rather than a wrong image.
	//
	// At the SDK boundary VK_NULL_HANDLE has a different, deliberate meaning:
	// "the command buffer I gave you has already begun a render pass, record
	// into it". We never use that mode. Confirmed against vkweaver.cpp with
	// the SDK team; an earlier comment here asserted the opposite and was
	// never exercised, because this skip meant null was never passed.
	if (framebuffer != VK_NULL_HANDLE) {
		leiasr->weaver_ops->set_output_framebuffer(leiasr->weaver, framebuffer, framebufferWidth,
		                                           framebufferHeight, framebufferFormat);
	}

	// Adaptive weave latency: estimate the motion-to-photon horizon from the
	// achieved weave() interval (= the app's frame period, observed entirely
	// inside the plugin — no app-side Leia call) and feed it to the predictor
	// via setLatency() BEFORE weave() so this frame's eye prediction uses it.
	if (leiasr->adaptive_latency_enabled && leiasr->latency_fixed_us == 0) {
		const uint64_t now_ns = os_monotonic_get_ns();
		if (leiasr->prev_weave_ns != 0) {
			const uint64_t dt_ns = now_ns - leiasr->prev_weave_ns;
			// Ignore hitches / first-frame gaps (>250 ms) so a stall doesn't
			// spike the smoothed interval.
			if (dt_ns < 250ULL * 1000 * 1000) {
				if (leiasr->ema_interval_ns <= 0.0) {
					leiasr->ema_interval_ns = (double)dt_ns;
				} else {
					const double a = leiasr->latency_ema_alpha;
					leiasr->ema_interval_ns =
					    a * (double)dt_ns + (1.0 - a) * leiasr->ema_interval_ns;
				}
			}
		}
		leiasr->prev_weave_ns = now_ns;

		// #206: the runtime's per-weave FORWARD horizon outranks everything
		// below. It is exact for THIS weave (next-vblank arithmetic on the
		// vsync-locked grid), so it is fed RAW: no EMA and no deadband —
		// under variable cadence those turned an exact quantity into ±ms of
		// per-weave error, which the SR predictor extrapolates undamped
		// (leia#206). Freshness gate 100 ms: the runtime recomputes it per
		// weave, so anything older means the feed stopped (grid lost) and
		// the retrospective paths below take back over.
		const bool forward_fresh = leiasr->forward_horizon_us > 0 &&
		                           (now_ns - leiasr->forward_seen_ns) < 100ULL * 1000 * 1000;

		// Both producing branches below compute a horizon and converge on the
		// ONE push at the end of the block, so the choice between "duration"
		// (setLatency) and "instant" (setTargetTime) is made in exactly one
		// place. The arithmetic, the clamps and the logs are unchanged — the
		// forward branch used to weave-and-return here, which is the same
		// thing as falling through to the weave at the end of the function.
		uint64_t push_us = 0;
		bool have_push = false;
		bool deadband_applies = false;
		bool deadband_pass = true;
		if (forward_fresh) {
			uint64_t latency_us = leiasr->forward_horizon_us;
			if (latency_us < leiasr->latency_min_us) {
				latency_us = leiasr->latency_min_us;
			}
			if (latency_us > leiasr->latency_max_us) {
				latency_us = leiasr->latency_max_us;
			}
			push_us = latency_us;
			have_push = true;
			if (!leiasr->forward_logged) {
				leiasr->forward_logged = true;
				U_LOG_W("Leia VK weave latency: #206 FORWARD per-weave horizon engaged "
				        "(%llu us this weave; raw, no smoothing, no deadband)",
				        (unsigned long long)latency_us);
			}
		}

		// Prefer the runtime's MEASURED weave→scanout residual (timing
		// feedback loop) when fresh; the additive heuristic
		// (N_buffered * frame_interval + T_display) is the fallback.
		const bool measured_fresh = !forward_fresh && leiasr->measured_r_us > 0 &&
		                            (now_ns - leiasr->measured_seen_ns) < 250ULL * 1000 * 1000;
		if (!forward_fresh && (measured_fresh || leiasr->ema_interval_ns > 0.0)) {
			double horizon_us;
			if (measured_fresh) {
				// One-shot lifecycle log: the horizon source flipped from
				// heuristic to runtime-measured (set_frame_timing loop).
				if (leiasr->measured_ema_us <= 0.0) {
					U_LOG_W("Leia VK weave latency: MEASURED horizon engaged (%llu us, display term %llu us)",
					        (unsigned long long)leiasr->measured_r_us,
					        (unsigned long long)leiasr->display_term_us);
				}
				const double a = leiasr->latency_ema_alpha;
				leiasr->measured_ema_us =
				    (leiasr->measured_ema_us <= 0.0)
				        ? (double)leiasr->measured_r_us
				        : a * (double)leiasr->measured_r_us + (1.0 - a) * leiasr->measured_ema_us;
				horizon_us = leiasr->measured_ema_us;
			} else {
				// Vblank contract: in target mode the instant handed to SR is
				// the scan-out start, and SR adds the panel term (stamp-to-light)
				// itself. The display term below is this plug-in's own stand-in
				// for that term on the setLatency path; adding it under a target
				// would count the panel twice.
#ifdef DXR_LEIA_HAS_SR_V2
				const bool target_engaged = leiasr->target_state == LEIA_SR_TARGET_AVAILABLE;
#else
				const bool target_engaged = false; // no target-time surface without SR v2
#endif
				// With no runtime horizon (the first weaves of a chain, before its
				// frame statistics exist) the frame interval says nothing about the
				// distance to scan-out: the first interval is start-up cost and gave
				// a 50-60 ms first target. Under a target, ask one panel period.
				horizon_us = target_engaged
				                 ? (double)leiasr->display_term_us
				                 : (double)leiasr->latency_frames_factor * leiasr->ema_interval_ns / 1000.0 +
				                       (double)leiasr->display_term_us;
				if (target_engaged && !leiasr->target_fallback_logged) {
					leiasr->target_fallback_logged = true;
					U_LOG_W("Leia VK target time: no runtime horizon for this weave - heuristic "
					        "fallback: one panel period (%u us) as the target",
					        (unsigned)leiasr->display_term_us);
				}
			}
			if (horizon_us < (double)leiasr->latency_min_us)
				horizon_us = (double)leiasr->latency_min_us;
			if (horizon_us > (double)leiasr->latency_max_us)
				horizon_us = (double)leiasr->latency_max_us;
			const uint64_t latency_us = (uint64_t)(horizon_us + 0.5);

			// Deadband: only re-push (and log) on a meaningful change (>=250 us)
			// to avoid per-frame churn from sub-ms jitter. It governs the
			// setLatency push ONLY (see the convergence point below): a target
			// is an instant, not a level, so a deadband on it is meaningless.
			const uint64_t prev = leiasr->last_set_latency_us;
			const uint64_t diff = latency_us > prev ? latency_us - prev : prev - latency_us;
			deadband_applies = true;
			deadband_pass = (prev == 0 || diff >= 250);
			// Throttle log to ~2 ms steps (not per frame; see debug-logging.md).
			// The 2000-us throttle implies the 250-us deadband, so hoisting the
			// log out of the push is exactly equivalent to the nesting it
			// replaces.
			if (prev == 0 || (latency_us > prev ? latency_us - prev : prev - latency_us) >= 2000) {
				U_LOG_I("Leia VK adaptive latency: %llu us (%.2f ms/frame ~ %.0f fps; %.2f x iv + %llu us disp)",
				        (unsigned long long)latency_us,
				        leiasr->ema_interval_ns / 1e6,
				        1e9 / leiasr->ema_interval_ns,
				        (double)leiasr->latency_frames_factor,
				        (unsigned long long)leiasr->display_term_us);
			}
			push_us = latency_us;
			have_push = true;
		}

		// ---- the single push ------------------------------------------
		// Once target mode has engaged for this weaver it stays engaged for
		// the weaver's life: a stale forward horizon does NOT clear the target
		// and does NOT fall back to setLatency (a sticky target would override
		// it anyway) -- whatever horizon the fallback above computed is simply
		// expressed as now+horizon instead.
		if (have_push) {
			/*
			 * DELIBERATE ASYMMETRY -- do not "make this consistent". The
			 * target branch pushes EVERY weave; only the setLatency branch
			 * keeps the deadband. A deadband suppresses a push when the value
			 * has not moved much, which is right for a LEVEL (a latency) and
			 * wrong for an INSTANT: skipping a target push does not hold the
			 * old target steady, it lets it AGE -- the weaver keeps aiming at
			 * a photon time that has already passed, and the error grows by a
			 * weave interval every time the deadband suppresses. Reviewed and
			 * confirmed load-bearing by the SDK author on PR #245.
			 */
			if (w_target_time_available(leiasr)) {
				w_push_target_time(leiasr, push_us, (forward_fresh) ? leiasr->forward_stamp_us : 0);
				leiasr->last_set_latency_us = push_us;
#ifdef DXR_LEIA_HAS_SR_V2
				if (leiasr->tstats_on < 0) {
					const char *e = getenv("DXR_LEIA_SR_TARGET_STATS");
					leiasr->tstats_on = (e != nullptr && e[0] == '1') ? 1 : 0;
				}
				if (leiasr->tstats_on == 1) {
					const double h = (double)push_us;
					if (leiasr->tstats_n == 0 || h < leiasr->tstats_min_us) {
						leiasr->tstats_min_us = h;
					}
					if (leiasr->tstats_n == 0 || h > leiasr->tstats_max_us) {
						leiasr->tstats_max_us = h;
					}
					leiasr->tstats_sum_us += h;
					leiasr->tstats_n++;
					if (forward_fresh) {
						leiasr->tstats_forward++;
					}
					uint64_t now_us = 0;
					if (leia_sr_v2_qpc_now_us(&now_us)) {
						if (leiasr->tstats_last_us == 0) {
							leiasr->tstats_last_us = now_us;
						} else if (now_us - leiasr->tstats_last_us >= 5000000ULL) {
							U_LOG_W("Leia VK target stats: horizon avg %.2f ms (min %.2f, max %.2f) over "
							        "%u weaves, %u from the runtime's forward horizon",
							        leiasr->tstats_sum_us / leiasr->tstats_n / 1000.0,
							        leiasr->tstats_min_us / 1000.0, leiasr->tstats_max_us / 1000.0,
							        leiasr->tstats_n, leiasr->tstats_forward);
							leiasr->tstats_n = 0;
							leiasr->tstats_forward = 0;
							leiasr->tstats_sum_us = 0.0;
							leiasr->tstats_last_us = now_us;
						}
					}
				}
#endif
			} else if (!deadband_applies || deadband_pass) {
				leiasr->weaver_ops->set_latency(leiasr->weaver, push_us);
				leiasr->last_set_latency_us = push_us;
			}
		}
	}

#if defined(DXR_LEIA_HAS_SR_V2) && defined(DXR_LEIA_HAS_SR_MULTI_WIN)
	if (leiasr->screen_bound && leiasr->instance_v2 != nullptr) {
		SrWeaver w = static_cast<SrWeaver>(leiasr->weaver);
		// Multi-screen M6: a windowless EXTERNAL weaver phases from the
		// present origin + the viewport and nothing else; the runtime feeds
		// the origin every frame it weaves (a drag moves it), so apply it
		// here, right before the weave that uses it. Cheap.
		if (leiasr->needs_present_origin) {
			srWeaverSetPresentOrigin(w, leiasr->present_origin_x.load(std::memory_order_relaxed),
			                         leiasr->present_origin_y.load(std::memory_order_relaxed));
		}
		if (leiasr->viewer_pinned) {
			// Per weave, not once: once the senses run, the weaver's own
			// tracking feed (no face on this display) wins over a one-time pin.
			SrSimulatedViewer viewer{};
			viewer.sType = SR_TYPE_SIMULATED_VIEWER;
			viewer.pNext = nullptr;
			viewer.leftEye.x = leiasr->pin_left_mm[0];
			viewer.leftEye.y = leiasr->pin_left_mm[1];
			viewer.leftEye.z = leiasr->pin_left_mm[2];
			viewer.rightEye.x = leiasr->pin_right_mm[0];
			viewer.rightEye.y = leiasr->pin_right_mm[1];
			viewer.rightEye.z = leiasr->pin_right_mm[2];
			srWeaverSetSimulatedViewer(w, &viewer);
		}
	}
#endif

#ifdef DXR_LEIA_HAS_SR_MULTI_VIEWER
	// #446: the multi-viewer override of the 3D entry this weaver draws
	// ("Multi-viewer" = ON; "Default (primary viewer)" = the MULTI_VIEWER
	// setting: off = OFF, system = the SDK default), applied on this weaver's first weave and on change
	// only, right before the weave that uses it. v2 only (instance_v2 is this arm's
	// discriminant; `weaver` is then an SrWeaver). A weaver pinned to a
	// simulated viewer is left alone.
	if (leiasr->instance_v2 != nullptr && !leiasr->viewer_pinned) {
		const uint32_t mv_entry = leiasr->mv_entry.load(std::memory_order_relaxed);
		leia_sr_v2_apply_multiviewer(static_cast<SrWeaver>(leiasr->weaver), leia_multi_viewer_wanted(mv_entry),
		                             &leiasr->mv, "Vulkan");
	}
#endif

	leiasr->weaver_ops->weave(leiasr->weaver);

#if defined(DXR_LEIA_HAS_SR_V2) && defined(DXR_LEIA_HAS_SR_MULTI_WIN)
	if (leiasr->viewer_pinned && !leiasr->pin_eyes_logged && leiasr->instance_v2 != nullptr) {
		// One-shot evidence that the pin took: a collapsed pair (L == R)
		// means the weaver wove 2D, whatever srWeaverWeave returned.
		leiasr->pin_eyes_logged = true;
		SrPoint3f l{}, r{};
		const SrResult er = srWeaverGetPredictedEyePositions(static_cast<SrWeaver>(leiasr->weaver), &l, &r);
		U_LOG_W(
		    "SR Vulkan per-screen weaver 0x%016llx: first weave with the pinned viewer — predicted eyes "
		    "L=(%.1f,%.1f,%.1f) R=(%.1f,%.1f,%.1f) (%s)",
		    (unsigned long long)leiasr->bind_display_id, l.x, l.y, l.z, r.x, r.y, r.z,
		    SR_SUCCEEDED(er) ? (fabsf(l.x - r.x) > 1.0f ? "PAIR — weaving" : "COLLAPSED — 2D fallback")
		                     : leia_sr_v2_result_str(er));
	}
#endif

	// Read the acceptance back AFTER the weave: the target resolves to a
	// horizon inside srWeaverWeave, so this reports what THIS weave predicted
	// against. One line, once per weaver.
	w_log_target_acceptance(leiasr);
}

bool
leiasr_predict_eye_positions_at(struct leiasr *leiasr, uint64_t target_ns, float out_left_eye[3], float out_right_eye[3])
{
#ifdef DXR_LEIA_HAS_SR_V2
	if (leiasr == nullptr || leiasr->weaver == nullptr || leiasr->weaver_ops == nullptr ||
	    leiasr->instance_v2 == nullptr) {
		return false;
	}
	int st = leiasr->predict_at_state.load(std::memory_order_relaxed);
	if (st == 2) {
		return false;
	}
	if (st == 0) {
		static const bool off = []() {
			const char *e = getenv("DXR_LEIA_SR_PREDICT_AT");
			return e != nullptr && e[0] == '0';
		}();
		const bool no_call = leiasr->weaver_ops->predict_eye_positions_at == nullptr;
		// The target is handed over on srGetTimeUs' clock: refuse unless that
		// is the clock it documents (same gate as the weave's target time).
		if (off || no_call || !leia_sr_v2_clock_gate(leiasr->instance_v2, "VK")) {
			leiasr->predict_at_state.store(2, std::memory_order_relaxed);
			U_LOG_W("Leia VK eyes-at: not used (%s) - the weaver's own predicted eyes are reported",
			        off       ? "DXR_LEIA_SR_PREDICT_AT=0"
			        : no_call ? "this weaver backend or SR SDK has no srWeaverPredictEyePositionsAt"
			                  : "srGetTimeUs is not the documented clock");
			return false;
		}
	}
	uint64_t now_us = 0;
	if (!leia_sr_v2_now_us(leiasr->instance_v2, &now_us, "VK", &leiasr->target_warn)) {
		return false;
	}
	const int64_t ahead_us = ((int64_t)target_ns - (int64_t)os_monotonic_get_ns()) / 1000;
	if (ahead_us <= 0 && !leiasr->predict_at_past_logged.exchange(true)) {
		U_LOG_W("Leia VK eyes-at: asked for a time %.2f ms in the PAST - SR answers for 'now' "
		        "(srWeaverPredictEyePositionsAt; logged once)",
		        (double)-ahead_us / 1000.0);
	}
	if (ahead_us > 150000 && !leiasr->predict_at_far_logged.exchange(true)) {
		U_LOG_W("Leia VK eyes-at: asked for %.1f ms ahead - SR stops at 150 ms "
		        "(srWeaverPredictEyePositionsAt; logged once)",
		        (double)ahead_us / 1000.0);
	}
	const uint64_t target_us = (uint64_t)((int64_t)now_us + (ahead_us > 0 ? ahead_us : 0));
	float l_mm[3], r_mm[3];
	const SrResult res =
	    (SrResult)leiasr->weaver_ops->predict_eye_positions_at(leiasr->weaver, target_us, l_mm, r_mm);
	if (st == 0) {
		const bool usable = SR_SUCCEEDED(res);
		leiasr->predict_at_state.store(usable ? 1 : 2, std::memory_order_relaxed);
		if (usable) {
			U_LOG_W("Leia VK eyes-at: srWeaverPredictEyePositionsAt in use - eyes are predicted for the "
			        "time the runtime names (first ask: %.2f ms ahead)",
			        (double)ahead_us / 1000.0);
		} else {
			U_LOG_W("Leia VK eyes-at: srWeaverPredictEyePositionsAt not available on this SR runtime "
			        "(%s, %d) - the weaver's own predicted eyes are reported",
			        leia_sr_v2_result_str(res), (int)res);
		}
	}
	if (!SR_SUCCEEDED(res)) {
		return false;
	}
	for (int i = 0; i < 3; i++) {
		out_left_eye[i] = l_mm[i] / 1000.0f;
		out_right_eye[i] = r_mm[i] / 1000.0f;
	}
	return true;
#else
	(void)leiasr;
	(void)target_ns;
	(void)out_left_eye;
	(void)out_right_eye;
	return false;
#endif
}

bool
leiasr_get_predicted_eye_positions(struct leiasr *leiasr, struct leiasr_eye_pair *out_eye_pos)
{
	if (leiasr == nullptr || out_eye_pos == nullptr) {
		return false;
	}

	if (leiasr->weaver == nullptr) {
		out_eye_pos->valid = false;
		return false;
	}

	// Get predicted eye positions from weaver's LookaroundFilter.
	// The weaver returns positions in millimeters. SR SDK throws
	// std::runtime_error ~per frame from inside this call as routine
	// internal control flow. Catch at the DP boundary so it never
	// crosses the C ABI. See [[feedback_leia_eye_pos_throws_intrinsic]].
	float leftEye[3], rightEye[3];
	if (!leiasr->weaver_ops->get_predicted_eye_positions(leiasr->weaver, leftEye, rightEye)) {
		out_eye_pos->valid = false;
		return false;
	}

	// Convert from millimeters to meters
	out_eye_pos->eyes[0].x = leftEye[0] / 1000.0f;
	out_eye_pos->eyes[0].y = leftEye[1] / 1000.0f;
	out_eye_pos->eyes[0].z = leftEye[2] / 1000.0f;
	out_eye_pos->eyes[1].x = rightEye[0] / 1000.0f;
	out_eye_pos->eyes[1].y = rightEye[1] / 1000.0f;
	out_eye_pos->eyes[1].z = rightEye[2] / 1000.0f;
	out_eye_pos->count = 2;
	out_eye_pos->timestamp_ns = os_monotonic_get_ns();
	out_eye_pos->valid = true;

	// Heuristic: when SR SDK loses tracking, eye positions collapse to a single point.
	// Detect this by checking if inter-eye distance is near zero.
	float dx = rightEye[0] - leftEye[0];
	float dy = rightEye[1] - leftEye[1];
	float dz = rightEye[2] - leftEye[2];
	float dist_sq = dx * dx + dy * dy + dz * dz;
	// Per-display user presence (SR event 20) wins when this display's own
	// camera has answered; otherwise the heuristic above, as always.
	bool pair_tracking = (dist_sq > 1e-6f);
#ifdef DXR_LEIA_HAS_SR_V2
	// A rested weaver means "no viewer", ahead of the display's presence
	// (leia_sr_presence_with_weaver); `weaver` is an SrWeaver iff instance_v2.
	const SrWeaver w = leiasr->instance_v2 != nullptr ? static_cast<SrWeaver>(leiasr->weaver) : nullptr;
	const enum leia_sr_weaver_tracking wt = leia_sr_v2_weaver_tracking(w);
	// MANUAL (XR eye-tracking mode): the weaver's own state decides
	// (leia_sr_presence_with_weaver_mode); reconciled onto the current weaver.
	const bool manual = leia_sr_v2_sync_tracking_loss_mode(w, &leiasr->loss_mode, "VK");
	// SR_SIMULATED_VIEWER: the eyes above are the test viewer's, and so is the
	// weaver's TRACKING (leia_sr_presence_with_weaver_viewer).
	out_eye_pos->is_tracking =
	    leia_sr_presence_apply(leia_sr_presence_with_weaver_viewer(leia_sr_presence_load(leiasr->presence_state), wt,
	                                                               manual, leiasr->env_viewer),
	                           pair_tracking);
#else
	out_eye_pos->is_tracking = pair_tracking;
#endif

	return true;
}

bool
leiasr_has_weaver(struct leiasr *leiasr)
{
	if (leiasr == nullptr) {
		return false;
	}

	return leiasr->weaver != nullptr;
}

bool
leiasr_get_display_dimensions(struct leiasr *leiasr, struct leiasr_display_dimensions *out_dims)
{
	if (leiasr == nullptr || out_dims == nullptr) {
		if (out_dims != nullptr) {
			out_dims->valid = false;
		}
		return false;
	}

	if (!leiasr->display_dims_valid) {
		out_dims->valid = false;
		return false;
	}

	out_dims->width_m = leiasr->display_width_m;
	out_dims->height_m = leiasr->display_height_m;
	out_dims->valid = true;

	return true;
}

void
leiasr_log_window_diagnostics(struct leiasr *leiasr, void *windowHandle)
{
	if (leiasr == nullptr || windowHandle == nullptr) {
		return;
	}

	HWND hwnd = (HWND)windowHandle;

	// Get window client area in screen coordinates.
	// Set DPI awareness so GetClientRect returns physical pixels.
	DPI_AWARENESS_CONTEXT oldDpiCtx =
	    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	RECT clientRect;
	GetClientRect(hwnd, &clientRect);
	if (oldDpiCtx != NULL) {
		SetThreadDpiAwarenessContext(oldDpiCtx);
	}
	POINT clientTopLeft = {clientRect.left, clientRect.top};
	POINT clientBottomRight = {clientRect.right, clientRect.bottom};
	ClientToScreen(hwnd, &clientTopLeft);
	ClientToScreen(hwnd, &clientBottomRight);

	int clientW = clientBottomRight.x - clientTopLeft.x;
	int clientH = clientBottomRight.y - clientTopLeft.y;

	// Compute window position relative to SR display
	int winOnDisplayX = clientTopLeft.x - leiasr->display_screen_left;
	int winOnDisplayY = clientTopLeft.y - leiasr->display_screen_top;

	// Get window rect (includes non-client area for comparison)
	RECT windowRect;
	GetWindowRect(hwnd, &windowRect);

	// Check DPI awareness
	UINT dpiX = 96, dpiY = 96;
	HDC hdc = GetDC(hwnd);
	if (hdc) {
		dpiX = GetDeviceCaps(hdc, LOGPIXELSX);
		dpiY = GetDeviceCaps(hdc, LOGPIXELSY);
		ReleaseDC(hwnd, hdc);
	}

	U_LOG_W("[diag] Window HWND=%p", windowHandle);
	U_LOG_W("[diag] Client area screen pos: (%d, %d) to (%d, %d) = %dx%d",
	        (int)clientTopLeft.x, (int)clientTopLeft.y,
	        (int)clientBottomRight.x, (int)clientBottomRight.y,
	        clientW, clientH);
	U_LOG_W("[diag] Window rect (incl borders): (%d, %d) to (%d, %d) = %dx%d",
	        (int)windowRect.left, (int)windowRect.top,
	        (int)windowRect.right, (int)windowRect.bottom,
	        (int)(windowRect.right - windowRect.left),
	        (int)(windowRect.bottom - windowRect.top));
	U_LOG_W("[diag] SR display rect: (%d, %d) to (%d, %d)",
	        leiasr->display_screen_left, leiasr->display_screen_top,
	        leiasr->display_screen_right, leiasr->display_screen_bottom);
	U_LOG_W("[diag] Window on SR display: (%d, %d), DPI: %ux%u (scale=%.1f%%)",
	        winOnDisplayX, winOnDisplayY, dpiX, dpiY, dpiX * 100.0f / 96.0f);
}

bool
leiasr_get_display_pixel_info(struct leiasr *leiasr,
                               uint32_t *out_display_pixel_width,
                               uint32_t *out_display_pixel_height,
                               int32_t *out_display_screen_left,
                               int32_t *out_display_screen_top,
                               float *out_display_width_m,
                               float *out_display_height_m)
{
	if (leiasr == nullptr || out_display_pixel_width == nullptr ||
	    out_display_pixel_height == nullptr || out_display_screen_left == nullptr ||
	    out_display_screen_top == nullptr || out_display_width_m == nullptr ||
	    out_display_height_m == nullptr) {
		return false;
	}

	if (!leiasr->display_pixel_dims_valid || !leiasr->display_dims_valid) {
		return false;
	}

	*out_display_pixel_width = leiasr->display_pixel_width;
	*out_display_pixel_height = leiasr->display_pixel_height;
	reported_origin(leiasr, out_display_screen_left, out_display_screen_top);
	*out_display_width_m = leiasr->display_width_m;
	*out_display_height_m = leiasr->display_height_m;

	return true;
}

bool
leiasr_get_recommended_view_dimensions(struct leiasr *leiasr,
                                        uint32_t *out_width,
                                        uint32_t *out_height)
{
	if (leiasr == nullptr || out_width == nullptr || out_height == nullptr) {
		return false;
	}

	if (!leiasr->recommended_dims_valid) {
		return false;
	}

	*out_width = leiasr->recommended_view_width;
	*out_height = leiasr->recommended_view_height;

	return true;
}

bool
leiasr_get_window_metrics(struct leiasr *leiasr,
                           struct leiasr_window_metrics *out_metrics)
{
	if (leiasr == nullptr || out_metrics == nullptr) {
		if (out_metrics != nullptr) {
			out_metrics->valid = false;
		}
		return false;
	}

	memset(out_metrics, 0, sizeof(*out_metrics));

	if (leiasr->windowHandle == nullptr ||
	    !leiasr->display_pixel_dims_valid ||
	    !leiasr->display_dims_valid) {
		return false;
	}

	uint32_t disp_px_w = leiasr->display_pixel_width;
	uint32_t disp_px_h = leiasr->display_pixel_height;
	int32_t disp_left = 0;
	int32_t disp_top = 0;
	reported_origin(leiasr, &disp_left, &disp_top);
	float disp_w_m = leiasr->display_width_m;
	float disp_h_m = leiasr->display_height_m;

	if (disp_px_w == 0 || disp_px_h == 0) {
		return false;
	}

	// Get window client rect.
	// Set DPI awareness so GetClientRect returns physical pixels.
	DPI_AWARENESS_CONTEXT oldDpiCtx =
	    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	RECT rect;
	BOOL gcr_ok = GetClientRect(leiasr->windowHandle, &rect);
	if (oldDpiCtx != NULL) {
		SetThreadDpiAwarenessContext(oldDpiCtx);
	}
	if (!gcr_ok) {
		return false;
	}
	uint32_t win_px_w = static_cast<uint32_t>(rect.right - rect.left);
	uint32_t win_px_h = static_cast<uint32_t>(rect.bottom - rect.top);
	if (win_px_w == 0 || win_px_h == 0) {
		return false;
	}

	// Get window screen position
	POINT client_origin = {0, 0};
	ClientToScreen(leiasr->windowHandle, &client_origin);

	// Compute pixel size (meters per pixel)
	float pixel_size_x = disp_w_m / (float)disp_px_w;
	float pixel_size_y = disp_h_m / (float)disp_px_h;

	// Window physical size
	float win_w_m = (float)win_px_w * pixel_size_x;
	float win_h_m = (float)win_px_h * pixel_size_y;

	// Window center in pixels (relative to display origin in screen coords)
	float win_center_px_x = (float)(client_origin.x - disp_left) + (float)win_px_w / 2.0f;
	float win_center_px_y = (float)(client_origin.y - disp_top) + (float)win_px_h / 2.0f;

	// Display center in pixels
	float disp_center_px_x = (float)disp_px_w / 2.0f;
	float disp_center_px_y = (float)disp_px_h / 2.0f;

	// Window center offset in meters
	// X: +right (screen coords and eye coords both +right)
	// Y: negated because screen coords Y-down, eye coords Y-up
	float offset_x_m = (win_center_px_x - disp_center_px_x) * pixel_size_x;
	float offset_y_m = -((win_center_px_y - disp_center_px_y) * pixel_size_y);

	// Fill output
	out_metrics->display_width_m = disp_w_m;
	out_metrics->display_height_m = disp_h_m;
	out_metrics->display_pixel_width = disp_px_w;
	out_metrics->display_pixel_height = disp_px_h;
	out_metrics->display_screen_left = disp_left;
	out_metrics->display_screen_top = disp_top;

	out_metrics->window_pixel_width = win_px_w;
	out_metrics->window_pixel_height = win_px_h;
	out_metrics->window_screen_left = static_cast<int32_t>(client_origin.x);
	out_metrics->window_screen_top = static_cast<int32_t>(client_origin.y);

	out_metrics->window_width_m = win_w_m;
	out_metrics->window_height_m = win_h_m;
	out_metrics->window_center_offset_x_m = offset_x_m;
	out_metrics->window_center_offset_y_m = offset_y_m;

	out_metrics->valid = true;

	return true;
}

bool
leiasr_request_display_mode(struct leiasr *leiasr, bool enable_3d)
{
#ifdef DXR_LEIA_HAS_SR_V2
	// The first 3D lifts the 2D-start hold in the same call as the lens.
	if (leiasr != nullptr && leiasr->instance_v2 != nullptr && leiasr->weaver != nullptr) {
		leia_sr_v2_weaver_tracking_on_lens((SrWeaver)leiasr->weaver, enable_3d, &leiasr->tracking_held_off, "VK");
	}
	/*
	 * Multi-screen M6: an EXTERNAL-routed (screen-bound) weaver never votes
	 * for the lens, so the runtime's 2D/3D requests drive it through the v2
	 * lens handle — the active panel's, or (SR D3) one bound to this display.
	 * No handle (a non-active display before D3) = this DP has no lens to
	 * switch, and says so. An unbound DP keeps the path below, unchanged.
	 */
	if (leiasr != nullptr && leiasr->screen_bound && leiasr->instance_v2 != nullptr) {
		if (leiasr->lens_v2 == nullptr) {
			return false;
		}
		const SrResult r = enable_3d ? srLensEnable(leiasr->lens_v2) : srLensDisable(leiasr->lens_v2);
		if (leiasr->lens_logged != (int)enable_3d) {
			// On change only: the runtime re-sends the session mode on every
			// segment DP create and on every 2D/3D toggle.
			leiasr->lens_logged = (int)enable_3d;
			U_LOG_W("SR Vulkan per-screen weaver 0x%016llx: lens %s -> %s (%s)",
			        (unsigned long long)leiasr->bind_display_id,
			        leiasr->lens_bound ? "(bound)" : "(active panel)", enable_3d ? "3D" : "2D",
			        leia_sr_v2_result_str(r));
		}
		return SR_SUCCEEDED(r);
	}
	/*
	 * #589: an unbound DP on the v2 path has no lens hint (the hint comes from
	 * the v1 SRContext, which is null there) but holds the active-display v2
	 * lens created with its weaver. Drive that, as the D3D11, D3D12 and GL DPs
	 * do; otherwise every 2D/3D request is a no-op on the panel.
	 */
	if (leiasr != nullptr && !leiasr->screen_bound && leiasr->instance_v2 != nullptr &&
	    leiasr->lens_hint == nullptr && leiasr->lens_v2 != nullptr) {
		const SrResult r = enable_3d ? srLensEnable(leiasr->lens_v2) : srLensDisable(leiasr->lens_v2);
		if (SR_SUCCEEDED(r)) {
			U_LOG_W("SR Vulkan display mode switched to %s", enable_3d ? "3D" : "2D");
		} else {
			U_LOG_E("SR Vulkan: lens %s failed (%s)", enable_3d ? "3D" : "2D", leia_sr_v2_result_str(r));
		}
		return SR_SUCCEEDED(r);
	}
#endif
	if (leiasr == nullptr || leiasr->lens_hint == nullptr) {
		return false;
	}

	try {
		if (enable_3d) {
			leiasr->lens_hint->enable();
		} else {
			leiasr->lens_hint->disable();
		}
		U_LOG_W("SR display mode switched to %s", enable_3d ? "3D" : "2D");
		return true;
	} catch (...) {
		U_LOG_E("Failed to switch SR display mode to %s", enable_3d ? "3D" : "2D");
		return false;
	}
}

bool
leiasr_supports_display_mode_switch(struct leiasr *leiasr)
{
	if (leiasr == nullptr) {
		return false;
	}

	return leiasr->lens_hint != nullptr;
}

bool
leiasr_get_hardware_3d_state(struct leiasr *leiasr, bool *out_is_3d)
{
	if (leiasr == nullptr || leiasr->lens_hint == nullptr || out_is_3d == nullptr) {
		return false;
	}
	try {
		*out_is_3d = leiasr->lens_hint->isEnabled();
		return true;
	} catch (...) {
		return false;
	}
}

uint32_t
leiasr_poll_backend_state(struct leiasr *leiasr)
{
	if (leiasr == nullptr) {
		return LEIA_SR_BACKEND_OK;
	}

	// No weaver at all — the DP already degrades on its own NULL checks, and
	// there is no connection whose generation could have changed. (`weaver` is
	// non-null on BOTH API families here, unlike the other arms.)
	if (leiasr->weaver == nullptr) {
		return LEIA_SR_BACKEND_DEGRADED;
	}

	// One source for the whole poll: the SDK-reported platform id when this arm
	// has a v2 instance and the SDK is new enough, the SCM probe otherwise
	// (leia_sr_liveness.h).
	void *const v2 = v2_instance_of(leiasr);
	const uint64_t gen = leia_sr_liveness_platform_generation_ex(v2);

	// #169: taken BEFORE the "platform down" / "generation changed"
	// early-returns below — an upgrade trips both of those, so after them this
	// check never ran on the only path it describes. TELEMETRY ONLY: it logs
	// the upgrade window and deliberately leaves the reported state alone. The
	// skew is transient (it clears once a weaver is rebuilt on the new images),
	// and the #169 crash it was briefly gated on was a race against the
	// installer's file-replacement window, not a durable skew — see
	// leia_sr_d3d11.cpp's poll for the full reasoning and the hardware evidence.
	if (!leia_sr_liveness_client_matches_platform()) {
		if (!leiasr->warned_client_skew) {
			leiasr->warned_client_skew = true;
			U_LOG_W("SR platform was upgraded while this process was running (VK arm) — the "
			        "mapped SR client DLLs no longer match the installed set. This is "
			        "expected to clear once the weaver is rebuilt; if tracking does not come "
			        "back after that, restart the DisplayXR service.");
		}
	} else {
		leiasr->warned_client_skew = false;
	}

	if (gen == 0) {
		// Platform down. The weaver keeps weaving on the last known eye
		// positions, which beats no picture — do not tear anything down; the
		// generation check below fires once the service is back.
		if (!leiasr->warned_platform_down) {
			leiasr->warned_platform_down = true;
			U_LOG_W("SR platform is DOWN (VK arm) — weaving untracked");
		}
		return LEIA_SR_BACKEND_DEGRADED;
	}
	leiasr->warned_platform_down = false;

	// The SDK's own LIVENESS signal — independent of the identity comparison
	// below, which the vendor expects to keep as the belt-and-braces backup. A
	// no-op unless the SDK is new enough (DXR_LEIA_HAS_SR_CONNECTION_STATE).
	// DISCONNECTED is terminal for the instance, and this arm cannot rebuild in
	// place, so it is exactly the STALE verdict.
	//
	// TODO(#158 follow-up): SR_ERROR_PLATFORM_DISCONNECTED can also come back
	// from the per-frame eye-position path; deliberately not wired there in this
	// change — this 1 Hz poll covers it and the hot path stays untouched.
	if (leia_sr_liveness_connection_is_dead(v2)) {
		if (!leiasr->warned_stale) {
			leiasr->warned_stale = true;
			U_LOG_W("SR platform connection reported DEAD by the SDK (VK arm) — the "
			        "weaver is STALE and cannot rebuild in place; recreate the display "
			        "processor (or restart the DisplayXR service) to recover eye tracking");
		}
		return LEIA_SR_BACKEND_STALE;
	}

	// A zero stamp means the token was never readable at create time, so
	// detection is simply off rather than firing on "unknown -> known".
	if (leiasr->platform_generation != 0 && gen != leiasr->platform_generation) {
		if (!leiasr->warned_stale) {
			leiasr->warned_stale = true;
			U_LOG_W("SR platform restarted (generation %llu -> %llu) — the VK weaver "
			        "is STALE and cannot rebuild in place; recreate the display processor "
			        "(or restart the DisplayXR service) to recover eye tracking",
			        (unsigned long long)leiasr->platform_generation, (unsigned long long)gen);
		}
		return LEIA_SR_BACKEND_STALE;
	}

	// The skew check that used to sit here is now taken right after the
	// generation read — see the #169 block above. It logs; it never changes
	// the state reported from here.

	return LEIA_SR_BACKEND_OK;
}

} // extern "C"

void
leiasr_set_tracking_loss_mode(struct leiasr *leiasr, uint32_t mode)
{
#ifdef DXR_LEIA_HAS_SR_V2
	if (leiasr != nullptr) {
		// Stored only: the next presence read applies it to the current weaver.
		leiasr->loss_mode.wanted.store(mode == 1u ? 1u : 0u, std::memory_order_release);
	}
#else
	(void)leiasr;
	(void)mode;
#endif
}
