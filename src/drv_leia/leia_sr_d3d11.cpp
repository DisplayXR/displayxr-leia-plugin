// Copyright 2024-2025, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Leia SR D3D11 weaver wrapper implementation.
 * @author David Fattal
 * @ingroup drv_leia
 */

#include "leia_sr_d3d11.h"
#include "leia_sr_api_select.h"
#include "leia_sr_liveness.h"
#include "leia_sr_ready.h"
#include "leia_sr_predict_trace.h"
#include "leia_sr_v2_common.h"
#include "leia_sr_target_time_setting.h" // LEIA_TARGET_TIME_* (predict-trace header)
#include "leia_multi_viewer.h" // leia_multi_viewer_wanted (#446)
#include "leia_sr_multi_win.h" // multi-screen M6 per-screen weaver plan (plain C)
#include "leia_sr_presence_win.h" // per-display user presence (SR event 20)
#include "leia_sr_lens_gate.h"   // #541: the lens belongs to its instance
#include "util/u_logging.h"
#include "os/os_time.h"
#include "leia_sr_serialize.h"

#include <sr/weaver/dx11weaver.h>
#include <sr/world/display/display.h>
#include <sr/sense/display/switchablehint.h>
#include <sr/utility/exception.h>

#ifdef DXR_LEIA_HAS_SR_V2
#include <sr/sr_dx11.h>
#include <sr/sr_weaver.h>
#ifdef DXR_LEIA_HAS_SR_MULTI_WIN
#include <sr/sr_display.h> // SrDisplayBindingInfo (multi-screen M6)
#endif
#ifdef DXR_LEIA_SDK_HAS_SR_COLOR_ENCODING
#include <sr/sr_loader.h> // SrDispatchTable: static_asserts on the colour-encoding slot
#endif
#endif

#include <d3d11.h>
#include <d3d11_4.h> // ID3D11Multithread — #144 async weaver create/destroy

#include <windows.h>
#include <sysinfoapi.h>

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

//! #144 async-creation states (see the struct comment block below).
enum
{
	LEIASR_ASYNC_PENDING = 0,   //!< worker still creating; entry points degrade
	LEIASR_ASYNC_READY = 1,     //!< SDK objects published; normal operation
	LEIASR_ASYNC_CANCELLED = 2, //!< destroyed while pending; worker self-cleans
};

/*!
 * D3D11 SR weaver instance.
 */
struct leiasr_d3d11
{
	// SR SDK objects, v1 (legacy C++). NULL on the v2 path.
	SR::SRContext *context = nullptr;
	SR::IDX11Weaver1 *weaver = nullptr;
	SR::SwitchableLensHint *lens_hint = nullptr;

#ifdef DXR_LEIA_HAS_SR_V2
	// SR SDK objects, v2 (C99). NULL on the v1 path.
	//
	// `weaver_v2 != nullptr` IS the discriminant used at every call site below.
	// The selector is consulted exactly once, in create(); after that "which
	// path am I on?" is a property of the object, not a re-query. That matters
	// because a selector that could be re-evaluated mid-session is a selector
	// that could answer differently mid-session, and a half-v1/half-v2 object
	// is the exact silent-divergence failure this migration exists to remove.
	SrInstance instance_v2 = nullptr;
	SrWeaver weaver_v2 = nullptr;
	SrLens lens_v2 = nullptr;
	//! Per-display user presence (SR event 20): the monitor on instance_v2,
	//! and its published leia_sr_presence. The state lives HERE, not in the
	//! monitor, so a frame-thread read never races the monitor's destroy.
	struct leia_sr_presence_monitor *presence = nullptr;
	std::atomic<int32_t> presence_state{0};
	//! MANAGED/MANUAL tracking-loss mode (the runtime's set_eye_tracking_mode),
	//! reconciled onto whichever weaver is current at each presence read.
	struct leia_sr_v2_loss_mode_sync loss_mode;
	//! The runtime's keep-tracking request (a share is fed), reconciled the same way.
	struct leia_sr_v2_keep_tracking_sync keep_tracking;
	//! The weaver waits at tracking policy OFF for its first 3D enable
	//! (leia_sr_v2_weaver_apply_tracking_policy, 2D start).
	std::atomic<bool> tracking_held_off{false};
#ifdef DXR_LEIA_HAS_SR_COMPOSE
	// ST-5788 weaver 2D compose. The compose ORDER is sticky per weaver, so the
	// probe is keyed to the weaver handle it ran on: a recreated weaver (#144
	// async recreate) is probed again. compose_ok is meaningful only while
	// compose_weaver == weaver_v2.
	SrWeaver compose_weaver = nullptr;
	bool compose_ok = false;
	//! The weaver also writes the FILTERED layer coverage into the output
	//! alpha (SR_COMPOSE_ORDER_2D_OVER_COVERAGE); else alpha stays 1.0.
	bool compose_coverage = false;
	//! ST-5799 / XR_DXR_weave v15: the filter strength last APPLIED to
	//! compose_weaver (sticky in SR), so the call is made only on change.
	//! compose_strength_valid false = nothing applied yet on this weaver.
	float compose_strength_applied = -1.0f;
	bool compose_strength_valid = false;
	SrWeaver compose_strength_weaver = nullptr; //!< the weaver compose_strength_* describes
	bool compose_strength_unsupported_logged = false;
#endif
	//! ST-5875 colour encoding: the (input, output) pair last applied to
	//! color_enc_weaver (sticky in SR), so srWeaverSetColorEncoding is called
	//! only on change. A weaver other than color_enc_weaver runs (AUTO, AUTO).
	SrWeaver color_enc_weaver = nullptr;
	int32_t color_enc_in = 0;
	int32_t color_enc_out = 0;
#endif

	// D3D11 resources, AddRef'd by bind_d3d11() and released by the
	// destructor. Owned, not borrowed: a destroy while the async create is
	// PENDING hands sr to the worker, and the caller may release its device
	// while that worker is still inside SR::CreateDX11Weaver on it (runtime
	// #918 split retire on a 10-bit atlas; the crash was EnterCriticalSection
	// on the freed device).
	ID3D11Device *device = nullptr;
	ID3D11DeviceContext *d3d11_context = nullptr;

	// Current input texture info
	ID3D11ShaderResourceView *input_srv = nullptr;
	uint32_t view_width = 0;
	uint32_t view_height = 0;
	DXGI_FORMAT input_format = DXGI_FORMAT_R8G8B8A8_UNORM;

	// Display dimensions in meters (for Kooima FOV calculation)
	float display_width_m = 0.0f;
	float display_height_m = 0.0f;
	bool display_dims_valid = false;

	// Display pixel resolution and screen position (for window metrics)
	uint32_t display_pixel_width = 0;
	uint32_t display_pixel_height = 0;
	int32_t display_screen_left = 0;
	int32_t display_screen_top = 0;
	bool display_pixel_dims_valid = false;

	// Recommended view texture dimensions from SR display
	uint32_t recommended_view_width = 0;
	uint32_t recommended_view_height = 0;
	bool recommended_dims_valid = false;

	// Configuration
	bool srgb_read = false;
	bool srgb_write = false;

	// --- #625 window-drag phase-snap probe ---------------------------------
	// A present-owner (CEF host) that drags its OWN window across processes can't
	// get the SR weaver's WndProc phase-snap, because that subclass installs
	// in-process via SetWindowLongPtr and the real weaver runs here in the
	// service against the host's CROSS-process HWND (SetWindowLongPtr fails
	// cross-process). To still snap, we drive the SDK's REAL SnapToPhase (no
	// reimplementation, ADR-019) through a service-owned hidden probe window
	// bound to its own SR weaver: that weaver's WndProc subclass installs
	// in-process, and SnapToPhase reads the DLL-global slant/pitch/user-distance
	// that the MAIN weaver already populates every frame in weave(). Created
	// lazily on the first snap; the probe weaver never weaves (it only carries
	// the WndProc). All driving happens on the snap-calling (IPC) thread —
	// SetWindowPos/SendMessage dispatch WM_WINDOWPOSCHANGING synchronously to the
	// WndProc only on the owning thread.
	HWND snap_probe_hwnd = nullptr;
	SR::IDX11Weaver1 *snap_probe_weaver = nullptr;
	DWORD snap_probe_thread = 0;    //!< Thread that created/owns snap_probe_hwnd.
	bool snap_probe_failed = false; //!< Lazy-init tried and failed — don't retry.

	// --- Adaptive weave-latency estimation (D3D11), microseconds ------------
	// Same additive motion-to-photon model as the VK arm (leia_sr.cpp):
	//     horizon = N_buffered * frame_interval + T_display
	// pushed via setLatency() each frame. The SDK's own frames-based heuristic
	// (setLatencyInFrames) uses the identical shape with N pinned by the app —
	// the point of the per-frame push is the N_BUFFERED KNOB: under the
	// runtime's late-weave scheduling (DXR_LATE_WEAVE=1) the weave runs ~one
	// refresh before scanout, so LEIA_D3D11_LATENCY_FRAMES=0 aligns the
	// predictor with the measured horizon instead of over-predicting ~2x.
	// Defaults reproduce today's numbers (N=1 + one refresh).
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
	// loop (xrt_display_processor set_frame_timing). When fresh, it
	// REPLACES the heuristic: exact per-path, per-panel-Hz horizon.
	uint64_t measured_r_us = 0;
	uint64_t measured_seen_ns = 0;
	double   measured_ema_us = 0.0;

	// #206: per-weave FORWARD horizon from the runtime's vsync-locked vblank
	// grid (set_predicted_scanout). When fresh it outranks both paths below
	// and is fed RAW — no EMA, no deadband (see the VK arm's note).
	uint64_t forward_horizon_us = 0;
	uint64_t forward_seen_ns = 0;
	uint64_t forward_stamp_us = 0;       //!< QPC us (srGetTimeUs clock) when the horizon arrived; 0 = unknown
	bool     forward_logged = false;
	bool     target_fallback_logged = false; //!< one WARN: heuristic ran in target mode

	// --- Absolute weave target time (default where SR reports panel timing) -
	// Lets this weaver express the horizon as the INSTANT the frame's scan-out
	// starts instead of a duration, removing the last lossy conversion.
	// TARGET_TIME (auto by default; DXR_LEIA_SR_TARGET_TIME or the setting
	// override) decides per weaver. Engages once per weaver and is then never
	// cleared and never toggled -- a sticky target must not be mixed with
	// setLatency, and the SDK 1584 clear/toggle paths were broken.
	// Full reasoning: leia_sr_v2_common.h, "Absolute target time".
	int      target_state = 0;              //!< enum leia_sr_target_state
	bool     target_pending = false;        //!< a target was set for the weave now running
	bool     target_logged = false;         //!< one-shot acceptance log already fired
	uint64_t target_pending_us = 0;         //!< the absolute target we set
	uint64_t target_pending_horizon_us = 0; //!< the horizon it was built from
	struct leia_sr_v2_warn_latches target_warn = {}; //!< per-weaver one-shot WARN latches
	struct leia_sr_v2_panel_timing_log panel_timing = {}; //!< stamp-to-light log (engaged weavers)
	//! srWeaverPredictEyePositionsAt: 0 unprobed, 1 usable, 2 not usable here.
	std::atomic<int> predict_at_state{0};
	std::atomic<bool> predict_at_past_logged{false};
	std::atomic<bool> predict_at_far_logged{false};

	// --- Per-weave eye-prediction recorder (DXR_LEIA_SR_PREDICT_TRACE) ----
	// PURELY OBSERVATIONAL. Everything below is written by the weave thread
	// and read by the weave thread; NOTHING in the weave path branches on any
	// of it, so a build with the recorder off behaves identically. See
	// leia_sr_predict_trace.h.
#ifdef DXR_LEIA_HAS_SR_V2
	struct leia_sr_predict_trace *trace = nullptr; //!< NULL unless the opt-in is set
#endif
	//! Horizon the converged push block computed THIS weave, BEFORE the
	//! deadband could suppress the push. Reset to 0 by the recorder each
	//! weave, so a weave that computed nothing records a 0 rather than the
	//! previous weave's value.
	uint64_t trace_push_us = 0;
	//! Did a set_latency/set_target actually happen this weave? Set beside
	//! each existing `last_set_latency_us = push_us` store, cleared by the
	//! recorder after it reads it.
	bool trace_pushed = false;
	//! Legacy arm only: `srGetTimeUs` sampled ONCE immediately before the
	//! weave. The target arm never uses this -- it derives its "now" from the
	//! target the push already built, so the record describes the real push
	//! rather than a second, later clock read.
	uint64_t trace_now_us = 0;
	bool trace_now_valid = false;
	uint64_t trace_seq = 0;                          //!< weave counter for the record
	struct leia_sr_v2_warn_latches trace_warn = {};  //!< own latches: the recorder must never
	                                                 //!< consume target mode's one-shot WARNs

	// --- #144 async weaver creation/destruction --------------------------
	// SR context + weaver creation blocks for seconds (SR-service retry
	// loops, correction-texture PNG loads from disk, senses start) and the
	// runtime's DP factory runs on the service's critical path holding
	// render_mutex. leiasr_d3d11_create_async() returns a PENDING handle
	// immediately; a detached worker runs the real creation and publishes
	// via async_state (release), which every entry point gates on through
	// w_ready() (acquire) — until then callers see the same "no weaver"
	// degradation the existing NULL checks already implement.
	//
	// Lifecycle contract: the worker is DETACHED. Whoever loses the
	// PENDING→{READY,CANCELLED} CAS race owns the struct:
	//   worker CAS PENDING→READY ok  → caller owns; worker never touches
	//                                  sr again (the CAS is its last access).
	//   destroy CAS PENDING→CANCELLED ok → worker observes it, tears down
	//                                  whatever it created, deletes sr.
	std::atomic<int> async_state{LEIASR_ASYNC_READY}; // sync create default
	std::atomic<int> pending_lens_wish{-1}; //!< -1 none, 0 → 2D, 1 → 3D
	//! runtime#1008: HWND handed to leiasr_d3d11_set_window while the async
	//! create was still PENDING. Applied by the worker at publish, exactly
	//! like @ref pending_lens_wish. 0 = none.
	std::atomic<uintptr_t> pending_hwnd{0};
	//! #567: create attempts that failed since the weaver last went PENDING (the
	//! worker resets it at entry). Read by leiasr_d3d11_wait_ready: a failing create
	//! is retrying, so a caps query no longer waits for it.
	std::atomic<uint32_t> create_failures{0};
	//! #567: a caps query already waited (or declined to) once; later ones never wait.
	std::atomic<bool> caps_waited{false};

	// --- #158 SR platform hot reconnect -----------------------------------
	// The SR platform can restart underneath a long-lived process (a LeiaSR
	// installer upgrade while displayxr-service.exe keeps running). The SDK
	// gives no notification and keeps answering getPredictedEyePositions with
	// a SUCCESS code and a FROZEN pair — so the only honest signal is the SR
	// service process's identity (leia_sr_liveness.h). On a change we rebuild
	// the SDK objects IN PLACE: this struct and the owning xrt_display_processor
	// keep their addresses, so nothing above the plug-in has to react.
	//
	// The rebuild reuses the #144 async machinery wholesale — CAS READY→PENDING
	// (which is exactly what every entry point's w_ready() gate already
	// degrades on), run the same worker body, CAS PENDING→READY. The lifecycle
	// contract is unchanged: a destroy racing the reconnect flips PENDING→
	// CANCELLED and the worker frees the struct.

	//! Generation token (leia_sr_liveness_platform_generation) captured at the
	//! last successful weaver create. Written before the publishing release
	//! CAS, so any reader that saw READY sees a valid value. 0 = never known.
	uint64_t platform_generation = 0;
	//! HWND the live weaver is bound to — the create argument, kept current by
	//! w_set_window. The reconnect worker has no caller to get it from.
	std::atomic<uintptr_t> bound_hwnd{0};

	// --- Multi-screen M6: per-screen weaver (create_dp_d3d11_for_screen) ---
	//! Created for ONE screen: plan EXTERNAL routing + display binding.
	//! The unbound DP (every pre-M6 caller) keeps SDK routing, byte-identical.
	bool screen_bound = false;
	//! The SR display to bind (0 = unknown ⟹ routing only).
	uint64_t bind_display_id = 0;
	//! The binding's desktop origin: what get_display_pixel_info reports
	//! instead of the SR location (runtime #2311). Set before any create.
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
	//! Follows the window bound NOW: set at create, recomputed by every
	//! successful w_set_window re-bind (written on the re-bind / async
	//! worker thread, read by snap_window_rect — hence atomic).
	std::atomic<bool> sdk_drag_snap{false};
	//! The create-time plan's part of sdk_drag_snap
	//! (leia_win_sr_plan_sdk_owns_drag_snap(&plan, true)): routing does not
	//! change on a re-bind, only the window does. Written before READY.
	bool sdk_drag_snap_plan = false;
	bool display_bound = false;
	bool binding_refused = false;
	//! The weaver reads its phase from the present origin + viewport only
	//! (EXTERNAL without a window). Applied before every weave.
	bool needs_present_origin = false;
	std::atomic<int32_t> present_origin_x{0};
	std::atomic<int32_t> present_origin_y{0};
	//! The runtime's active (tracked) display id, 0 = unknown.
	uint64_t active_display_id = 0;
	//! The bound display is not the tracked one: a fixed nominal viewer is
	//! pinned (David 2026-10-07: an untracked screen renders from its own
	//! nominal viewer; without the pin the weaver falls back to 2D). Re-applied
	//! before every weave: once the senses run, the weaver's own tracking
	//! feed (no face on this display) wins over a one-time pin.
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
	//! lens_v2 is bound to bind_display_id (SR D3): the vote outlives
	//! srDestroyLens (context-owned), so it is disabled before destroy.
	bool lens_bound = false;
	//! This segment has a tracker of its own (the active display, or SR D4
	//! reporting a tracker per device): senses on, late latching on, no pin.
	bool segment_tracked = true;
	float pin_left_mm[3] = {0.0f, 0.0f, 0.0f};
	float pin_right_mm[3] = {0.0f, 0.0f, 0.0f};
	bool pin_eyes_logged = false;
	//! Last 2D/3D wish the runtime asked for (-1 none). Sticky, unlike
	//! @ref pending_lens_wish which is consumed at publish: a reconnect must
	//! re-assert 3D on the fresh lens or the panel silently comes back 2D.
	std::atomic<int> last_lens_wish{-1};
	//! Completed in-place reconnects (diagnostics; also the "attempt N" in the log).
	std::atomic<uint64_t> reconnect_count{0};
	//! Backend state last returned by leiasr_d3d11_poll_backend_state.
	std::atomic<uint32_t> last_backend_state{LEIA_SR_BACKEND_OK};
	//! @name One-shot WARN edges for the poll (it runs ~1 Hz forever, so a
	//! plain log would be per-frame-class bloat). Cleared when the condition
	//! clears, so a second occurrence logs again.
	//! @{
	std::atomic<bool> warned_platform_down{false};
	std::atomic<bool> warned_client_skew{false};
	//! @}

	// --- #215 async lens hint ---------------------------------------------
	// srLensEnable/disable (v2) and SwitchableLensHint::enable/disable (v1)
	// are round trips to the SR service process — ~tens of ms, and the runtime
	// calls request_display_mode from the compositor frame path under its own
	// mutex. The wish goes into a mailbox drained by a short-lived worker
	// instead: latest wish wins, so a burst of flips costs one SR call per
	// value the worker actually observes, and the caller never blocks.
	std::atomic<int> lens_mailbox{-1};        //!< latest wish wins: -1 none, 0 → 2D, 1 → 3D
	std::atomic<bool> lens_worker_busy{false}; //!< a worker owns the mailbox right now
	std::thread lens_thread;                   //!< the current/last worker, joined at destroy
	std::mutex lens_thread_mtx;                //!< guards lens_thread (spawn vs join)
	bool async_lens = true;                    //!< false ⟹ synchronous lens call (kill-switch)
	//! runtime#939: set by lens_worker_join on the way to a destroy/reconnect so a
	//! worker sitting in its 2D dwell applies at once instead of finishing the wait.
	std::atomic<bool> lens_quit{false};

	// --- #541 the lens belongs to its instance ----------------------------
	// Every SR call on the lens (lens_v2 / lens_hint, and the weaver's 2D-start
	// hold that rides with a v2 switch) goes through lens_gate: under its lock,
	// and only between the publish at the end of create_weaver_attempt and the
	// retire at the top of destroy_sdk_objects. destroy_sdk_objects retires
	// BEFORE anything on the instance goes, so srDestroyInstance can never free
	// the lens hint under a lens call, and a lens call after the retire is a
	// no-op that the next publish re-requests (from last_lens_wish). Before
	// this, three paths could reach a destroyed SrInstance across a #158
	// reconnect: a lens worker spawned by a request that passed its READY check
	// just before the reconnect armed (so after the reconnect's
	// lens_worker_join), the synchronous lens path, and get_hardware_3d_state
	// (LeiaInc/LeiaSR#598).
	//
	// LOCK ORDER, outermost first:
	//   the runtime's render mutex (held by some callers)
	//     -> lens_thread_mtx
	//       -> lens_gate's lock (a LEAF)
	// lens_thread_mtx sits above the gate because lens_worker_join holds it
	// while joining a worker that takes the gate, and lens_post's thread-
	// creation fallback calls lens_set under it. So while holding the gate:
	// never take lens_thread_mtx, never join or post the lens worker, never call
	// into the runtime. The gate never nests with eyeMutex; async_state is an
	// atomic, not a lock.
	leia::lens_gate lens_gate;
	//! The display the lens was created bound to (SR D3); 0 = the active
	//! panel's lens. A recreate after a lens failure keeps the same binding.
	//! Written by the create path before the publish, then only under the gate.
	uint64_t lens_bind_display_id = 0;

	void
	bind_d3d11(void *dev, void *ctx)
	{
		device = static_cast<ID3D11Device *>(dev);
		d3d11_context = static_cast<ID3D11DeviceContext *>(ctx);
		device->AddRef();
		d3d11_context->AddRef();
	}

	~leiasr_d3d11()
	{
		if (d3d11_context != nullptr) {
			d3d11_context->Release();
		}
		if (device != nullptr) {
			device->Release();
		}
	}
};

namespace {

/*!
 * Create and wait for the SR context to become ready.
 */
bool
create_sr_context(double max_time, leiasr_d3d11 &sr)
{
	const double start_time = (double)GetTickCount64() / 1000.0;

	// Create SR context.
	while (sr.context == nullptr) {
		try {
			sr.context = leia_sr_serialized([&] { return SR::SRContext::create(); });
			break;
		} catch (SR::ServerNotAvailableException &e) {
			// Ignore errors because SR may be starting-up.
			(void)e;
		}

		U_LOG_D("Waiting for SR context...");

		// Wait a bit.
		Sleep(100);

		// Abort if we exceed the maximum allowed time.
		double cur_time = (double)GetTickCount64() / 1000.0;
		if ((cur_time - start_time) > max_time) {
			break;
		}
	}

	if (sr.context == nullptr) {
		U_LOG_E("Failed to create SR context within %.1f seconds", max_time);
		return false;
	}

	// Get display manager (modern API) and wait for display to be ready.
	SR::IDisplayManager *displayManager = nullptr;
	SR::IDisplay *display = nullptr;
	bool display_ready = false;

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

	while (!display_ready) {
		display = displayManager->getPrimaryActiveSRDisplay();
		if (display != nullptr && display->isValid()) {
			SR_recti display_location = display->getLocation();
			int64_t width = display_location.right - display_location.left;
			int64_t height = display_location.bottom - display_location.top;
			if ((width != 0) && (height != 0)) {
				display_ready = true;

				// Cache display dimensions in meters for Kooima FOV calculation
				// Use SR SDK's physical size API (returns cm, convert to meters)
				float raw_width_cm = display->getPhysicalSizeWidth();
				float raw_height_cm = display->getPhysicalSizeHeight();
				sr.display_width_m = raw_width_cm / 100.0f;
				sr.display_height_m = raw_height_cm / 100.0f;
				sr.display_dims_valid = true;

				// Cache display pixel resolution and screen position
				sr.display_pixel_width = static_cast<uint32_t>(width);
				sr.display_pixel_height = static_cast<uint32_t>(height);
				sr.display_screen_left = static_cast<int32_t>(display_location.left);
				sr.display_screen_top = static_cast<int32_t>(display_location.top);
				sr.display_pixel_dims_valid = true;

				// Cache recommended view texture dimensions from SR display
				sr.recommended_view_width = display->getRecommendedViewsTextureWidth();
				sr.recommended_view_height = display->getRecommendedViewsTextureHeight();
				sr.recommended_dims_valid = (sr.recommended_view_width > 0 && sr.recommended_view_height > 0);

				U_LOG_W("SR D3D11 display (modern API): %ldx%ld px, physical %.2fcm x %.2fcm = %.4fm x %.4fm",
				        (long)width, (long)height,
				        raw_width_cm, raw_height_cm,
				        sr.display_width_m, sr.display_height_m);
				U_LOG_W("SR recommended view texture: %ux%u per eye",
				        sr.recommended_view_width, sr.recommended_view_height);

				break;
			}
		}

		U_LOG_D("Waiting for SR display...");

		Sleep(100);

		double cur_time = (double)GetTickCount64() / 1000.0;
		if ((cur_time - start_time) > max_time) {
			break;
		}
	}

	if (!display_ready) {
		U_LOG_E("SR display not ready within %.1f seconds", max_time);
		return false;
	}

	// Create SwitchableLensHint for 2D/3D mode switching
	try {
		sr.lens_hint = SR::SwitchableLensHint::create(*sr.context);
		U_LOG_W("SR D3D11 SwitchableLensHint created successfully");
	} catch (...) {
		sr.lens_hint = nullptr;
		U_LOG_W("SR D3D11 SwitchableLensHint not available on this display");
	}

	return true;
}

#ifdef DXR_LEIA_HAS_SR_V2
/*!
 * The whole v2 creation sequence: instance, display, weaver, senses, lens.
 *
 * Mirrors the v1 ordering exactly, including the one piece of it that is not
 * obvious — `srInitialize` runs *after* the weaver exists, because
 * initialisation starts the senses and the weaver must be registered before
 * they come up. (v1 has the same constraint and the same comment.)
 */
bool
create_v2(double max_time, void *hwnd, leiasr_d3d11 &sr)
{
	if (!leia_sr_v2_create_instance(max_time, &sr.instance_v2)) {
		return false;
	}

	// #480: SR re-keys a panel when its FPC pairs (an EDID_ONLY id is a hash until
	// then), so a bound weaver binds the id SR lists now, not the one it was made for.
	if (sr.screen_bound) {
		sr.bind_display_id = leia_sr_v2_current_display_id(sr.bind_display_id, &sr.bind_origin,
		                                                   &sr.bind_edid_manufacturer, &sr.bind_edid_product,
		                                                   &sr.bind_edid_serial, "D3D11");
	}

	// Multi-screen M6: what the runtime can do, and what this DP will ask for.
	// An unbound DP gets an empty plan (SDK routing, no binding) — today's
	// single-screen behaviour, byte-identical.
	struct leia_win_sr_multi_caps mcaps = {};
	leia_sr_v2_query_multi_caps(sr.instance_v2, &mcaps);
	struct leia_win_sr_weaver_plan plan =
	    leia_win_sr_plan_weaver(&mcaps, sr.screen_bound, hwnd != nullptr, sr.bind_display_id);
	if (sr.screen_bound) {
		U_LOG_W("SR D3D11 per-screen weaver: display 0x%016llx, window %p, caps{known=%d external=%d snap=%d "
		        "binding=%d maxBound=%u} -> plan{external=%d keep_drag_snap=%d bind=%d}",
		        (unsigned long long)sr.bind_display_id, hwnd, (int)mcaps.known, (int)mcaps.external_routing,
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
	                                         &sr.bind_edid_serial, "D3D11", &info)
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
	sr.display_screen_left = info.screen_left;
	sr.display_screen_top = info.screen_top;
	sr.display_pixel_dims_valid = true;
	sr.recommended_view_width = info.recommended_view_width;
	sr.recommended_view_height = info.recommended_view_height;
	sr.recommended_dims_valid = info.recommended_valid;

	// Same DPI dance as v1: the SDK reads the HWND's geometry during creation
	// and must see physical pixels. See LeiaInc/LeiaSR@a8a9fb9.
	DPI_AWARENESS_CONTEXT oldDpiCtx = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

	SrWeaverCreateInfoDX11 ci{};
	ci.sType = SR_TYPE_WEAVER_CREATE_INFO_DX11;
	ci.pNext = nullptr;
	ci.d3d11Context = sr.d3d11_context;
	ci.window = (SrNativeWindowHandle)hwnd;

	SrResult wr = SR_ERROR_RUNTIME_FAILURE;
#ifdef DXR_LEIA_HAS_SR_MULTI_WIN
	// Multi-screen M6: chain routing + binding per the plan; on a refusal
	// drop the binding first, then routing (leia_win_sr_plan_weaver_fallback),
	// so a runtime that refuses an id still yields a weaver.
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
		wr = leia_sr_serialized([&] { return srCreateWeaverDX11(sr.instance_v2, &ci, &sr.weaver_v2); });
		if (SR_SUCCEEDED(wr) && sr.weaver_v2 != nullptr) {
			break;
		}
		if (!plan.bind_display && !plan.routing_external) {
			break; // the plain create failed: a real fault, reported below
		}
		U_LOG_W("srCreateWeaverDX11 refused plan{external=%d bind=%d id=0x%016llx}: %s (%d) — falling back",
		        (int)plan.routing_external, (int)plan.bind_display, (unsigned long long)plan.display_id,
		        leia_sr_v2_result_str(wr), (int)wr);
		if (plan.bind_display) {
			sr.binding_refused = true;
		}
		sr.weaver_v2 = nullptr;
		if (!leia_win_sr_plan_weaver_fallback(&plan)) {
			break;
		}
	}
#else
	wr = leia_sr_serialized([&] { return srCreateWeaverDX11(sr.instance_v2, &ci, &sr.weaver_v2); });
#endif
	sr.external_routed = plan.routing_external;
	// The SDK can only subclass a window of THIS process. A window owned by
	// another process (the DisplayXR Browser's Chrome window under the
	// service's XR_DXR_weave route) gets no SDK hook, and the caller's
	// explicit snap is its only snapper, so it must not be declined.
	sr.sdk_drag_snap_plan = leia_win_sr_plan_sdk_owns_drag_snap(&plan, true);
	sr.sdk_drag_snap.store(
	    leia_win_sr_sdk_owns_drag_snap_after_rebind(sr.sdk_drag_snap_plan, leia_win_hwnd_in_this_process(hwnd)),
	    std::memory_order_relaxed);
	sr.display_bound = plan.bind_display;
	sr.needs_present_origin = leia_win_sr_plan_needs_present_origin(&plan, hwnd != nullptr);
	if (sr.screen_bound && hwnd == nullptr && !sr.needs_present_origin) {
		// runtime ADR-060 R2: the DP may already have told the runtime (predicted
		// from the probe's caps) that it phases from the present origin. SR
		// refused EXTERNAL for this create, so it cannot: this windowless weaver
		// reads no window and ignores the origin — its phase is display-scoped.
		U_LOG_W("SR refused EXTERNAL routing for a WINDOWLESS per-screen weaver — its phase cannot follow the "
		        "runtime's present origin (display-scoped until the DP is recreated)");
	}

	if (oldDpiCtx != NULL) {
		SetThreadDpiAwarenessContext(oldDpiCtx);
	}

	if (!SR_SUCCEEDED(wr) || sr.weaver_v2 == nullptr) {
		U_LOG_E("srCreateWeaverDX11 failed: %s (%d)", leia_sr_v2_result_str(wr), (int)wr);
		sr.weaver_v2 = nullptr;
		leia_sr_serialized([&] { return srDestroyInstance(sr.instance_v2); });
		sr.instance_v2 = nullptr;
		return false;
	}

	/*
	 * Per-weave eye-prediction recorder, if DXR_LEIA_SR_PREDICT_TRACE is set.
	 *
	 * HERE, and nowhere else, because the recorder owns two SENSES (an eye
	 * tracker and a system monitor) and the SDK requires senses AND their
	 * callbacks to exist before srInitialize starts them
	 * (sr_eye_tracker.h:179 and :258; the Linux arm obeys the same rule at
	 * drv_leia_linux/leia_sr_linux_sdk.c:256-276). Between the weaver create
	 * above and the initialize below is the only window that satisfies both
	 * that rule and "the weaver exists, so its identity can go in the header".
	 *
	 * A NULL result is the normal, uninstrumented case and needs no handling:
	 * every entry point below NULL-checks, exactly as it does for the lens.
	 */
	if (leia_sr_predict_trace_enabled()) {
		struct leia_sr_predict_trace_open_info ti = {};
		// The arm is REPORTED, never chosen. Which one a weave uses is
		// decided at its first weave (TARGET_TIME, probe, clock gate), after
		// this header, so the header carries the configured value and every
		// W row the arm that weave actually used.
		{
			const int mode = leia_sr_target_time_mode(nullptr);
			ti.arm = mode == LEIA_TARGET_TIME_ON ? "target" : mode == LEIA_TARGET_TIME_OFF ? "legacy" : "auto";
		}
		ti.weaver_arm = "d3d11";
#ifdef DXR_PLUGIN_GIT_DESC
		ti.plugin_version = DXR_PLUGIN_GIT_DESC;
#else
		ti.plugin_version = "unknown";
#endif
#ifdef DXR_LEIA_SR_V2_SDK_PIN
		ti.sdk_pin = DXR_LEIA_SR_V2_SDK_PIN;
#else
		ti.sdk_pin = "unknown";
#endif
		ti.api_reason = leia_sr_api_reason();
		ti.hwnd = hwnd;
		ti.weaver = sr.weaver_v2;
		ti.display_pixel_width = info.pixel_width;
		ti.display_pixel_height = info.pixel_height;
		ti.display_screen_left = info.screen_left;
		ti.display_screen_top = info.screen_top;
		ti.display_width_m = info.width_m;
		ti.display_height_m = info.height_m;
		sr.trace = leia_sr_predict_trace_create(sr.instance_v2, &ti);
	}

	/*
	 * Multi-screen M6: a weaver bound to a display that is NOT the runtime's
	 * active one pins a fixed nominal viewer (below) and so has no use for the
	 * senses — the tracker follows the active display (until SR D4), and a
	 * running tracker feed of "no face" is exactly what would drive this
	 * weaver back to 2D. Its instance is therefore never initialised; the
	 * weaver weaves from the simulated viewer alone.
	 */
	/*
	 * SR D4 (tracker per device): once the runtime reports
	 * eyeTrackerPerDevice, a weaver bound to a calibrated non-active
	 * display tracks that display's own camera automatically — then this
	 * DP must NOT pin a viewer (a pin overrides tracking), and it needs its
	 * senses like the active one. Until then (gate off, older service) the
	 * untracked-screen path below stands.
	 */
	const bool segment_tracked = leia_win_sr_plan_segment_tracked(
	    &mcaps, sr.display_bound ? sr.bind_display_id : 0, sr.active_display_id);
	const bool pin_viewer = !segment_tracked &&
	                        leia_win_sr_plan_pin_simulated_viewer(sr.display_bound ? sr.bind_display_id : 0,
	                                                              sr.active_display_id);
	sr.segment_tracked = segment_tracked;
	/*
	 * Per-display user presence (SR event 20): HERE, between the weaver
	 * create and srInitialize, because senses and their callbacks must exist
	 * before initialize starts them. Only when this instance WILL initialise:
	 * a pinned (untracked) segment has no camera of its own to report.
	 */
	if (!pin_viewer) {
		sr.presence = leia_sr_presence_monitor_create(sr.instance_v2, mcaps.display_user_presence, info.display_id,
		                                               "D3D11", &sr.presence_state);
		leia_sr_v2_weaver_apply_tracking_policy(sr.weaver_v2, &sr.tracking_held_off, "D3D11");
	}
	sr.env_viewer = leia_sr_v2_env_simulated_viewer(pin_viewer, "D3D11");
	if (!pin_viewer && !leia_sr_v2_initialize(sr.instance_v2)) {
		// The recorder's senses belong to this instance — take them down
		// before it, never after.
		leia_sr_predict_trace_destroy(&sr.trace);
		leia_sr_presence_monitor_destroy(&sr.presence);
		leia_sr_serialized([&] { return srDestroyWeaver(sr.weaver_v2); });
		sr.weaver_v2 = nullptr;
		leia_sr_serialized([&] { return srDestroyInstance(sr.instance_v2); });
		sr.instance_v2 = nullptr;
		return false;
	}

	// Default latency, overridden per-frame by the adaptive path below exactly
	// as on v1 (setLatency disables the SDK's frames mode).
	srWeaverSetLatencyInFrames(sr.weaver_v2, 1);

	// Late latching: automatic on this backend. It submits implicitly as it
	// records, so the weaver places its own completion marker inside weave()
	// (D3D11_QUERY_EVENT / glFenceSync) and needs nothing from us — unlike
	// Vulkan, where the compositor owns the submit and must call
	// srWeaverWeaveSubmittedVulkan.
	//
	// Read the EFFECTIVE state back rather than trusting the enable: the
	// unimplemented backends return a hardcoded false, and a live one clears
	// the flag itself on failure. Believing the enable is how a latency
	// predictor stands down in favour of a latch that never runs.
	// Multi-screen M6: a pinned (untracked) weaver has no predictor to latch
	// from — late latching pulls eyes from the tracker source at weave time,
	// which on a non-active display is "no face" = the 2D pair — so it stays
	// off there and the weave uses the simulated viewer alone.
	if (pin_viewer) {
		(void)srWeaverEnableLateLatching(sr.weaver_v2, SR_FALSE);
	} else if (SR_SUCCEEDED(srWeaverEnableLateLatching(sr.weaver_v2, SR_TRUE))) {
		SrBool32 ll = SR_FALSE;
		if (SR_SUCCEEDED(srWeaverIsLateLatchingEnabled(sr.weaver_v2, &ll))) {
			U_LOG_W("SR %s late latching: %s", "D3D11",
			        ll == SR_TRUE ? "enabled (configured; engages only with >=2 frames in flight)"
			                      : "declined by the backend");
		}
	}

	/*
	 * Multi-screen M6: a weaver bound to a display that is NOT the runtime's
	 * active one must not drive the lens (the lens handle is the active
	 * panel's until SR D3 binds lenses per device — it would switch the
	 * WRONG panel), and sees no face (the tracker follows the active display
	 * until SR D4), so it pins the nominal viewer: without one an EXTERNAL
	 * weaver falls back to 2D every frame, exactly like the active one with
	 * nobody in front of it.
	 */
	/*
	 * The lens. An unbound DP (every pre-M6 caller) and a screen-bound DP on
	 * the active display take the plain (active-display) lens, as always. A
	 * DP bound to another display must NOT: that handle would switch the
	 * active panel. With SR D3 (lens per device) it binds a lens to ITS
	 * display and drives it from the runtime's 2D/3D requests itself — its
	 * EXTERNAL weaver never votes; before D3 that screen's lens is left alone.
	 */
	const bool non_active = sr.display_bound && sr.active_display_id != 0 && sr.bind_display_id != sr.active_display_id;
	const bool bind_lens = non_active && leia_win_sr_plan_bind_lens(&mcaps, &plan);
	sr.lens_bind_display_id = 0;
	if (!non_active) {
		leia_sr_v2_create_lens(sr.instance_v2, 0, &sr.lens_v2);
	} else if (bind_lens) {
		leia_sr_v2_create_lens(sr.instance_v2, plan.display_id, &sr.lens_v2);
		sr.lens_bound = sr.lens_v2 != nullptr;
		sr.lens_bind_display_id = plan.display_id; // #541: a recreate binds the same display
	}
	if (sr.lens_v2 == nullptr) {
		leia_sr_v2_weaver_tracking_no_lens(sr.weaver_v2, &sr.tracking_held_off, "D3D11");
	}
	if (non_active && segment_tracked) {
		U_LOG_W("SR D3D11 per-screen weaver: display 0x%016llx is not the active 0x%016llx but the runtime "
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
		const SrResult vr = srWeaverSetSimulatedViewer(sr.weaver_v2, &viewer);
		sr.viewer_pinned = SR_SUCCEEDED(vr);
		U_LOG_W("SR D3D11 per-screen weaver: display 0x%016llx is not the active 0x%016llx — simulated "
		        "nominal viewer %s, lens %s",
		        (unsigned long long)sr.bind_display_id, (unsigned long long)sr.active_display_id,
		        sr.viewer_pinned ? "PINNED" : "REFUSED (will fall back to 2D)",
		        sr.lens_bound ? "BOUND to this display (D3)"
		                      : (bind_lens ? "bind REFUSED — left to the active panel"
		                                   : "left to the active panel (runtime predates D3)"));
	}
#endif

	U_LOG_W("SR D3D11 weaver created via the v2 C API%s%s%s",
	        sr.external_routed ? " (EXTERNAL routing" : "",
	        sr.external_routed ? (sr.display_bound ? ", display bound)" : ")") : "",
	        sr.needs_present_origin ? " [windowless: phase from the present origin]" : "");
	return true;
}
#endif // DXR_LEIA_HAS_SR_V2

/* ------------------------------------------------------------------ *
 * v1/v2 dispatch
 *
 * One helper per weaver operation, so the branch lives in exactly one place
 * per operation instead of being sprinkled through the call sites. The
 * discriminant is always `weaver_v2 != nullptr` — see the struct comment.
 *
 * When v1 is retired these bodies collapse to their v2 half and the call
 * sites do not change at all.
 * ------------------------------------------------------------------ */

void
w_set_latency(leiasr_d3d11 *sr, uint64_t latency_us)
{
#ifdef DXR_LEIA_HAS_SR_V2
	if (sr->weaver_v2 != nullptr) {
		srWeaverSetLatency(sr->weaver_v2, latency_us);
		return;
	}
#endif
	sr->weaver->setLatency(latency_us);
}

/* --- absolute weave target time ------------------------------------- *
 * Same "one place per operation" rule as the helpers around it. What is NOT
 * duplicated here lives in leia_sr_v2_common.cpp: the per-weaver decision, the probe
 * classification, the clock gate, the clock read and the acceptance log. Only
 * the three lines that touch THIS arm's weaver are here, because the D3D11 and
 * D3D12 arms hold a typed `SrWeaver` while the Vulkan arm holds an opaque
 * `void *` behind a vtable -- one shared helper would need a void* or a
 * template to cover both, which buys nothing over a nine-line function.
 * --------------------------------------------------------------------- */

/*!
 * Has target mode engaged for this weaver? Probes at most once, then latches.
 */
bool
w_target_time_available(leiasr_d3d11 *sr)
{
#ifdef DXR_LEIA_HAS_SR_V2
	if (sr->target_state == LEIA_SR_TARGET_AVAILABLE) {
		return true;
	}
	if (sr->target_state == LEIA_SR_TARGET_UNAVAILABLE) {
		return false;
	}

	// v1 weavers have no C surface for this at all. The decision (TARGET_TIME:
	// auto by default, on / off as overrides) comes before any target-time
	// call: a weaver that is not wanted never sees one, not even the probe.
	if (sr->weaver_v2 == nullptr || sr->instance_v2 == nullptr ||
	    !leia_sr_v2_target_time_wanted(sr->weaver_v2, "D3D11")) {
		sr->target_state = LEIA_SR_TARGET_UNAVAILABLE;
		return false;
	}

	// Clock gate BEFORE the probe. If srGetTimeUs is not the clock it
	// documents, we never call srWeaverSetTargetTime at all -- not even with
	// the probe's 0 -- so a failed gate cannot leave the weaver in a state the
	// broken clear would have to undo.
	if (!leia_sr_v2_clock_gate(sr->instance_v2, "D3D11")) {
		sr->target_state = LEIA_SR_TARGET_UNAVAILABLE;
		return false;
	}

	// THE PROBE. This is the ONLY call in the plug-in that passes 0, and it is
	// safe only because it runs before any real target has ever been set on
	// this weaver: there is nothing for the broken clear (defect 1) to fail to
	// restore and no target-mode cadence state to starve (defect 2).
	//
	// It is also a REAL weaver, deliberately. The loader's weaver trampolines
	// null-check the handle BEFORE the dispatch slot, so a null-handle call
	// returns SR_ERROR_HANDLE_INVALID whether the slot is present or not -- it
	// is NOT a capability probe. Same trap the snap work hit (#625).
	const SrResult r = srWeaverSetTargetTime(sr->weaver_v2, 0);
	if (!leia_sr_v2_target_time_probe_ok(r, "D3D11", &sr->target_warn)) {
		sr->target_state = LEIA_SR_TARGET_UNAVAILABLE;
		return false;
	}

	sr->target_state = LEIA_SR_TARGET_AVAILABLE;
	U_LOG_W("Leia D3D11 target time: ENGAGED - every weave from here sets a fresh absolute "
	        "target; never cleared, never toggled, setLatency no longer pushed");
	return true;
#else
	(void)sr;
	return false;
#endif
}

/*!
 * Express @p horizon_us as an absolute target for the weave about to run.
 *
 * Called on the weave thread only. On failure the previous (sticky) target
 * stands -- we never clear, so a missed push degrades to "one weave predicted
 * from the last instant" rather than to a mode change.
 */
void
w_push_target_time(leiasr_d3d11 *sr, uint64_t horizon_us, uint64_t base_us)
{
#ifdef DXR_LEIA_HAS_SR_V2
	// Clamp OURSELVES. The SDK documents the same 150 ms ceiling, but its
	// bounds handling is exactly what defect 2 is about. The floor is 0 by
	// construction: the horizon is unsigned.
	const uint64_t horizon = horizon_us > (uint64_t)LEIA_SR_TARGET_MAX_HORIZON_US
	                             ? (uint64_t)LEIA_SR_TARGET_MAX_HORIZON_US
	                             : horizon_us;

	// base_us != 0: the instant the runtime's horizon was measured from
	// (stamped on arrival, same clock) -- the target is then the vblank the
	// runtime computed, with no second clock read. 0: the horizon is the
	// plug-in's own estimate, anchored to now.
	uint64_t now_us = base_us;
	if (now_us == 0 && !leia_sr_v2_now_us(sr->instance_v2, &now_us, "D3D11", &sr->target_warn)) {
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
	const SrResult r = srWeaverSetTargetTime(sr->weaver_v2, target_us);
	if (!SR_SUCCEEDED(r)) {
		static bool warned = false;
		if (!warned) {
			U_LOG_W("Leia D3D11 target time: srWeaverSetTargetTime failed mid-run: %s (%d)",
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
 * One-shot acceptance log. MUST be called immediately after the weave returns.
 *
 * srWeaverGetLatency resolves inside srWeaverWeave, so a read taken before the
 * weave reports the PREVIOUS weave's horizon; read here it reports the one this
 * weave's predictors actually used.
 */
void
w_log_target_acceptance(leiasr_d3d11 *sr)
{
#ifdef DXR_LEIA_HAS_SR_V2
	if (sr->target_state == (int)LEIA_SR_TARGET_AVAILABLE) {
		leia_sr_v2_panel_timing_poll(sr->weaver_v2, "D3D11", &sr->panel_timing);
	}
	if (!sr->target_pending) {
		return;
	}
	sr->target_pending = false;
	if (sr->target_logged) {
		return;
	}

	uint64_t resolved_us = 0;
	if (!SR_SUCCEEDED(srWeaverGetLatency(sr->weaver_v2, &resolved_us))) {
		return; // next weave tries again
	}
	sr->target_logged = true;
	leia_sr_v2_log_target_accepted("D3D11", sr->target_pending_us, sr->target_pending_horizon_us,
	                               resolved_us);
#else
	(void)sr;
#endif
}

void
w_set_latency_in_frames(leiasr_d3d11 *sr, uint64_t frames)
{
#ifdef DXR_LEIA_HAS_SR_V2
	if (sr->weaver_v2 != nullptr) {
		srWeaverSetLatencyInFrames(sr->weaver_v2, frames);
		return;
	}
#endif
	sr->weaver->setLatencyInFrames(frames);
}

void
w_set_input_texture(leiasr_d3d11 *sr)
{
#ifdef DXR_LEIA_HAS_SR_V2
	if (sr->weaver_v2 != nullptr) {
		srWeaverSetInputTextureDX11(sr->weaver_v2, sr->input_srv, (int32_t)sr->view_width,
		                            (int32_t)sr->view_height, (int32_t)sr->input_format);
		return;
	}
#endif
	sr->weaver->setInputViewTexture(sr->input_srv, static_cast<int>(sr->view_width),
	                                static_cast<int>(sr->view_height), sr->input_format);
}

void
w_set_srgb(leiasr_d3d11 *sr, bool read_srgb, bool write_srgb)
{
#ifdef DXR_LEIA_HAS_SR_V2
	if (sr->weaver_v2 != nullptr) {
		srWeaverSetShaderSRGBConversion(sr->weaver_v2, read_srgb ? SR_TRUE : SR_FALSE,
		                                write_srgb ? SR_TRUE : SR_FALSE);
		return;
	}
#endif
	sr->weaver->setShaderSRGBConversion(read_srgb, write_srgb);
}

void
w_weave(leiasr_d3d11 *sr)
{
#ifdef DXR_LEIA_HAS_SR_V2
	if (sr->weaver_v2 != nullptr) {
#ifdef DXR_LEIA_HAS_SR_MULTI_WIN
		// Multi-screen M6: a windowless EXTERNAL weaver phases from the
		// present origin + the viewport and nothing else; the runtime feeds
		// the origin every frame it weaves (a drag moves it), so apply it
		// here, right before the weave that uses it. Cheap.
		if (sr->needs_present_origin) {
			srWeaverSetPresentOrigin(sr->weaver_v2, sr->present_origin_x.load(std::memory_order_relaxed),
			                         sr->present_origin_y.load(std::memory_order_relaxed));
		}
		if (sr->viewer_pinned) {
			// Per weave, not once: see the field's comment.
			SrSimulatedViewer viewer{};
			viewer.sType = SR_TYPE_SIMULATED_VIEWER;
			viewer.pNext = nullptr;
			viewer.leftEye.x = sr->pin_left_mm[0];
			viewer.leftEye.y = sr->pin_left_mm[1];
			viewer.leftEye.z = sr->pin_left_mm[2];
			viewer.rightEye.x = sr->pin_right_mm[0];
			viewer.rightEye.y = sr->pin_right_mm[1];
			viewer.rightEye.z = sr->pin_right_mm[2];
			srWeaverSetSimulatedViewer(sr->weaver_v2, &viewer);
		}
#endif
#ifdef DXR_LEIA_HAS_SR_MULTI_VIEWER
		// #446: the multi-viewer override of the 3D entry this weaver draws
		// ("Multi-viewer" = ON; "Default (primary viewer)" = the MULTI_VIEWER
		// setting: off = OFF, system = the SDK default), applied on this weaver's first weave
		// and on change only, right before the weave that uses it. A weaver pinned to a
		// simulated viewer (an untracked secondary screen) has no tracked
		// viewers to add and is left alone.
		if (!sr->viewer_pinned) {
			const uint32_t mv_entry = sr->mv_entry.load(std::memory_order_relaxed);
			leia_sr_v2_apply_multiviewer(sr->weaver_v2, leia_multi_viewer_wanted(mv_entry), &sr->mv, "D3D11");
		}
#endif
		srWeaverWeave(sr->weaver_v2);
#ifdef DXR_LEIA_HAS_SR_PREDICTION_INFO
		leia_sr_v2_log_prediction_info(sr->weaver_v2);
#endif
#ifdef DXR_LEIA_HAS_SR_MULTI_WIN
		if (sr->viewer_pinned && !sr->pin_eyes_logged) {
			// One-shot evidence that the pin took: a collapsed pair (L == R)
			// means the weaver wove 2D, whatever srWeaverWeave returned.
			sr->pin_eyes_logged = true;
			SrPoint3f l{}, r{};
			const SrResult er = srWeaverGetPredictedEyePositions(sr->weaver_v2, &l, &r);
			U_LOG_W("SR D3D11 per-screen weaver 0x%016llx: first weave with the pinned viewer — predicted eyes "
			        "L=(%.1f,%.1f,%.1f) R=(%.1f,%.1f,%.1f) (%s)",
			        (unsigned long long)sr->bind_display_id, l.x, l.y, l.z, r.x, r.y, r.z,
			        SR_SUCCEEDED(er) ? (fabsf(l.x - r.x) > 1.0f ? "PAIR — weaving" : "COLLAPSED — 2D fallback")
			                         : leia_sr_v2_result_str(er));
		}
#endif
		return;
	}
#endif
	/*
	 * v1 throws as routine internal control flow, and the caller above us is
	 * the runtime's C compositor, which cannot catch. An exception escaping a
	 * per-frame display-processor method is std::terminate -- the whole app, or
	 * the whole service, gone with no WER record. Every other SR SDK call in
	 * this file is already wrapped; weave() was the one that was not.
	 *
	 * Dropping the frame is the right degradation: the target keeps whatever was
	 * last presented, and the next frame retries. The log is deliberately NOT
	 * per-frame -- a throwing weaver throws every frame, and a per-frame U_LOG
	 * would bury the log it is supposed to help you read.
	 *
	 * The v2 branch above needs no guard: srWeaverWeave catches internally
	 * (SR_CATCH_ALL in the SR runtime) and reports through SrResult instead.
	 */
	try {
		sr->weaver->weave();
	} catch (...) {
		static uint64_t throws;
		if ((throws++ % 600) == 0) {
			U_LOG_E("SR D3D11 v1 weave() threw -- frame not woven (throw #%llu; "
			        "logged 1-in-600 to stay off the per-frame path)",
			        (unsigned long long)throws);
		}
	}
}

/*!
 * Predicted eye positions in millimetres, or false if unavailable.
 *
 * The v1 call throws ~11 first-class exceptions per frame as routine internal
 * control flow (see the caller's comment) and the catch is mandatory. The v2
 * call returns an `SrResult` instead — the same condition, reported sanely —
 * but the try/catch stays on the v1 side because the v1 behaviour has not
 * changed. Units are millimetres on both: `rt_WeaverGetPredictedEyePositions`
 * forwards to the same getter.
 */
bool
w_get_predicted_eyes(leiasr_d3d11 *sr, float left_mm[3], float right_mm[3])
{
#ifdef DXR_LEIA_HAS_SR_V2
	if (sr->weaver_v2 != nullptr) {
		SrPoint3f l{};
		SrPoint3f r{};
		if (!SR_SUCCEEDED(srWeaverGetPredictedEyePositions(sr->weaver_v2, &l, &r))) {
			return false;
		}
		left_mm[0] = l.x;
		left_mm[1] = l.y;
		left_mm[2] = l.z;
		right_mm[0] = r.x;
		right_mm[1] = r.y;
		right_mm[2] = r.z;
		return true;
	}
#endif
	try {
		sr->weaver->getPredictedEyePositions(left_mm, right_mm);
	} catch (...) {
		return false;
	}
	return true;
}

/* --- per-weave eye-prediction recorder ------------------------------- *
 *
 * PURELY OBSERVATIONAL, and the two functions below are the whole of this
 * arm's share of it. Neither adds, moves or removes a srWeaverSetTargetTime /
 * srWeaverSetLatency call; neither changes what the converged push block
 * decides; neither is reachable at all unless DXR_LEIA_SR_PREDICT_TRACE is
 * set. The arm under test is whichever SHIPPING path the TARGET_TIME decision
 * selected for this weaver, exactly as it would have been without this; each
 * W row names the arm its weave actually used.
 *
 * Everything expensive (formatting, I/O) happens on the recorder's own writer
 * thread; what runs here is a fixed-size struct push into a lock-free ring,
 * plus the SDK reads the record is FOR.
 * --------------------------------------------------------------------- */

/*!
 * Legacy arm: sample the clock ONCE, immediately before the weave.
 *
 * Called from leiasr_d3d11_weave just ahead of w_weave. Does nothing on the
 * target arm and nothing at all when the recorder is off.
 */
void
w_trace_pre_weave(leiasr_d3d11 *sr)
{
#ifdef DXR_LEIA_HAS_SR_V2
	sr->trace_now_valid = false;
	if (sr->trace == nullptr || sr->instance_v2 == nullptr) {
		return;
	}
	/*
	 * TARGET ARM: deliberately no clock read.
	 *
	 * Its "now" is DERIVED in w_trace_record as target - horizon, which is
	 * the instant the push actually used. Reading the clock again here would
	 * produce a different, later instant, and the recorded horizon would then
	 * describe a push nobody made. The derivation touches nothing; a second
	 * read would be a second measurement of a thing already measured.
	 */
	if (sr->target_state == (int)LEIA_SR_TARGET_AVAILABLE) {
		return;
	}
	/*
	 * LEGACY ARM: setLatency carries a duration, so no instant exists
	 * anywhere for the record to derive. One read, here, and only when the
	 * recorder is running. Its own warn latches, so a failure here can never
	 * consume target mode's one-shot WARN and make that diagnostic lie.
	 */
	uint64_t now_us = 0;
	if (leia_sr_v2_now_us(sr->instance_v2, &now_us, "D3D11 trace", &sr->trace_warn)) {
		sr->trace_now_us = now_us;
		sr->trace_now_valid = true;
	}
#else
	(void)sr;
#endif
}

/*!
 * Build and push this weave's record. Called immediately after the weave
 * returns, on EVERY weave and on BOTH arms.
 *
 * MUST run BEFORE w_log_target_acceptance, which consumes `target_pending`.
 * That flag is this record's exact answer to "did a target actually land this
 * weave?" — it is set only by a srWeaverSetTargetTime that returned success,
 * alongside the target and horizon it was built from, so reading it here is
 * what keeps `now_us` from being derived out of a stale pair.
 *
 * The SDK reads below (latency readback, clock, predicted eyes) are what the
 * record is for; they are also the reason an instrumented run is not
 * comparable to an uninstrumented baseline, which the file says in its header.
 */
void
w_trace_record(leiasr_d3d11 *sr)
{
#ifdef DXR_LEIA_HAS_SR_V2
	if (sr->trace == nullptr || sr->weaver_v2 == nullptr) {
		return;
	}

	// Consume the push block's two pure stores and clear them: a weave that
	// computed no horizon must record 0, not the previous weave's value.
	const uint64_t push_us = sr->trace_push_us;
	const bool pushed_latency = sr->trace_pushed;
	sr->trace_push_us = 0;
	sr->trace_pushed = false;

	const bool target_arm = sr->target_state == (int)LEIA_SR_TARGET_AVAILABLE;
	const bool now_valid = sr->trace_now_valid;
	sr->trace_now_valid = false;

	struct leia_sr_predict_trace_weave w = {};
	w.seq = ++sr->trace_seq;
	w.arm_target = target_arm ? 1u : 0u;
	w.push_us = push_us;
	w.last_set_latency_us = sr->last_set_latency_us;

	if (target_arm) {
		if (!sr->target_pending) {
			// No target landed this weave, so there is no instant the
			// push used and nothing to derive a "now" from. The only way
			// this happens is a failed srGetTimeUs inside the push (or a
			// weave that computed no horizon at all); either way the row
			// would be a guess. Count it instead.
			leia_sr_predict_trace_skip_weave(sr->trace, LEIA_SR_PREDICT_TRACE_SKIP_NO_CLOCK);
			return;
		}
		w.pushed = 1;
		w.target_us = sr->target_pending_us;
		w.horizon_us = sr->target_pending_horizon_us;
		w.now_us = sr->target_pending_us - sr->target_pending_horizon_us;
	} else {
		if (!now_valid) {
			leia_sr_predict_trace_skip_weave(sr->trace, LEIA_SR_PREDICT_TRACE_SKIP_NO_CLOCK);
			return;
		}
		w.pushed = pushed_latency ? 1u : 0u;
		w.target_us = 0;
		w.horizon_us = push_us;
		w.now_us = sr->trace_now_us;
	}

	// ONE definition of the evaluation instant, identical on both arms — the
	// whole point of the comparison is that the two arms are scored against
	// the same question.
	w.scanout_us = w.now_us + push_us;

	// Record only, exactly as the acceptance log says: srWeaverGetLatency
	// reports the horizon the weave RESOLVED to, and feeding it back into any
	// computation would close a loop between our prediction and the SDK's
	// rounding of it.
	uint64_t resolved_us = 0;
	if (SR_SUCCEEDED(srWeaverGetLatency(sr->weaver_v2, &resolved_us))) {
		w.resolved_us = resolved_us;
	}

	// The getter below runs a FRESH prediction against its own clock read, so
	// the scorer has to know when that was. Sampled immediately before it.
	uint64_t read_now_us = 0;
	if (leia_sr_v2_now_us(sr->instance_v2, &read_now_us, "D3D11 trace", &sr->trace_warn)) {
		w.read_now_us = read_now_us;
	}

	float l[3] = {0.0f, 0.0f, 0.0f};
	float r[3] = {0.0f, 0.0f, 0.0f};
	if (!w_get_predicted_eyes(sr, l, r)) {
		leia_sr_predict_trace_skip_weave(sr->trace, LEIA_SR_PREDICT_TRACE_SKIP_NO_EYES);
		return;
	}
	for (int i = 0; i < 3; i++) {
		w.pl[i] = (double)l[i];
		w.pr[i] = (double)r[i];
	}
	// The getter swaps left/right when left.x > right.x; the raw tracker rows
	// do not. Recording the flag rather than undoing it keeps the file a
	// record of what the SDK said, and lets the scorer report per-eye numbers
	// separately for the two populations.
	w.swap_flag = w.pl[0] > w.pr[0] ? 1u : 0u;

	leia_sr_predict_trace_on_weave(sr->trace, &w);
#else
	(void)sr;
#endif
}

/*!
 * Is there a usable weaver, on whichever path we are on?
 *
 * Every public entry point guards on this. Before the v2 path existed the
 * guards read `leiasr->weaver == nullptr` directly, which on v2 is ALWAYS true
 * — so left unchanged they would have turned eye tracking, sRGB configuration
 * and mode switching into silent no-ops returning `false`, on a path whose
 * weaver was working perfectly. Nothing would have crashed; the display would
 * simply have had no eye tracking.
 */
bool
w_ready(const leiasr_d3d11 *sr)
{
	// #144: while an async create is pending, the SDK-object fields are
	// being written by the worker — the acquire load here is what makes
	// reading them safe after it flips to READY (release CAS in the worker).
	if (sr->async_state.load(std::memory_order_acquire) != LEIASR_ASYNC_READY) {
		return false;
	}
#ifdef DXR_LEIA_HAS_SR_V2
	if (sr->weaver_v2 != nullptr) {
		return true;
	}
#endif
	return sr->weaver != nullptr;
}

/*!
 * Is a lens present at all? False means 2D/3D switching is unavailable, and
 * also while the lens is retired (#541: between a teardown and the publish of
 * the rebuilt lens). Lock-free: the frame path asks this.
 */
bool
lens_present(leiasr_d3d11 *sr)
{
	return sr->lens_gate.present();
}

#ifdef DXR_LEIA_HAS_SR_V2
/*!
 * #541: srLensEnable / srLensDisable on the v2 lens, recreating the lens on the
 * CURRENT instance and retrying once when the call fails. Runs inside
 * lens_gate.call(), so the instance is alive for the whole call.
 *
 * SR_ERROR_LENS_NOT_AVAILABLE is what LeiaSR#892 returns for a lens whose
 * instance is gone, and what #845 returns for a lens with no hint; an SR runtime
 * without #892 can fail other ways. Either way this handle cannot switch, and a
 * new lens on the live instance is the remedy, so every failure takes the same
 * path. One WARN per failure episode (the gate latches it), never per call.
 */
bool
lens_v2_switch_locked(leiasr_d3d11 *sr, leia::lens_gate &gate, bool enable)
{
	SrResult first = SR_SUCCESS;
	auto apply = [&]() {
		const SrResult r = enable ? srLensEnable(sr->lens_v2) : srLensDisable(sr->lens_v2);
		if (first == SR_SUCCESS) {
			first = r;
		}
		return SR_SUCCEEDED(r);
	};
	auto recreate = [&]() {
		// The failing handle is only freed, never disabled: srDestroyLens frees
		// the wrapper alone and the hint stays the live instance's (a bound
		// lens's vote is context-owned and survives it).
		const bool was_bound = sr->lens_bound;
		leia_sr_serialized([&] { return srDestroyLens(sr->lens_v2); });
		sr->lens_v2 = nullptr;
		sr->lens_bound = false;
		leia_sr_v2_create_lens(sr->instance_v2, sr->lens_bind_display_id, &sr->lens_v2);
		sr->lens_bound = was_bound && sr->lens_v2 != nullptr;
		return sr->lens_v2 != nullptr;
	};
	auto warn = [&]() {
		U_LOG_W("SR D3D11 lens %s failed (%s) — recreating the lens on the current SR instance and "
		        "retrying (#541)",
		        enable ? "enable" : "disable", leia_sr_v2_result_str(first));
	};
	const bool ok = gate.apply_with_recovery(apply, recreate, warn);
	if (!ok && sr->lens_v2 == nullptr) {
		// No lens on this instance any more: say so once, with the switch that
		// found out. The next rebuild (#158) publishes a fresh one.
		U_LOG_W("SR D3D11 lens could not be recreated — 2D/3D switching unavailable until the SR "
		        "instance is rebuilt (#541)");
	}
	return ok;
}
#endif

/*!
 * Switch the lens. #541: through the gate, so it never reaches an instance that
 * is being torn down or is gone. Returns lens_gate_result::deferred when the lens
 * is retired (a teardown or rebuild is under way): no SR call was made, and the
 * publish of the rebuilt lens re-requests last_lens_wish. A v1 hint that throws
 * comes back as failed.
 */
leia::lens_gate_result
lens_set(leiasr_d3d11 *sr, bool enable)
{
	return sr->lens_gate.call([sr, enable](leia::lens_gate &gate) -> bool {
		(void)gate;
#ifdef DXR_LEIA_HAS_SR_V2
		if (sr->weaver_v2 != nullptr) {
			// The first 3D lifts the 2D-start hold in the same call as the lens.
			leia_sr_v2_weaver_tracking_on_lens(sr->weaver_v2, enable, &sr->tracking_held_off, "D3D11");
			if (sr->lens_v2 == nullptr) {
				return true;
			}
			return lens_v2_switch_locked(sr, gate, enable);
		}
#endif
		if (sr->lens_hint == nullptr) {
			return true;
		}
		try {
			enable ? sr->lens_hint->enable() : sr->lens_hint->disable();
			return true;
		} catch (...) {
			return false;
		}
	});
}

/*!
 * Read the lens's physical state for a frame-path caller. #541: through the
 * gate, and only if no lens call holds it right now (it never waits behind an SR
 * round trip). False = unknown: busy, retired, no lens, or the read failed.
 */
bool
lens_query_3d(leiasr_d3d11 *sr, bool *out_is_3d)
{
	return sr->lens_gate.try_query([sr, out_is_3d]() -> bool {
#ifdef DXR_LEIA_HAS_SR_V2
		if (sr->weaver_v2 != nullptr) {
			SrBool32 enabled = SR_FALSE;
			if (sr->lens_v2 == nullptr || !SR_SUCCEEDED(srLensIsEnabled(sr->lens_v2, &enabled))) {
				return false;
			}
			*out_is_3d = enabled == SR_TRUE;
			return true;
		}
#endif
		if (sr->lens_hint == nullptr) {
			return false;
		}
		try {
			*out_is_3d = sr->lens_hint->isEnabled();
			return true;
		} catch (...) {
			return false;
		}
	});
}

/*!
 * #541: the lens on the instance create_weaver_attempt just built is in place —
 * open the gate. If a lens call arrived while it was retired (a request that
 * raced the teardown), re-request the runtime's latest wish: the create worker
 * applies pending_lens_wish right after this, on the new lens.
 */
void
lens_publish(leiasr_d3d11 *sr)
{
	bool exists = sr->lens_hint != nullptr;
#ifdef DXR_LEIA_HAS_SR_V2
	if (sr->weaver_v2 != nullptr) {
		exists = sr->lens_v2 != nullptr;
	}
#endif
	if (sr->lens_gate.publish(exists)) {
		const int latest = sr->last_lens_wish.load(std::memory_order_acquire);
		if (latest >= 0) {
			sr->pending_lens_wish.store(latest, std::memory_order_release);
		}
		U_LOG_W("SR D3D11 lens: a 2D/3D request raced the SR instance rebuild and was held; "
		        "re-requesting %s on the new lens (#541)",
		        latest == 1 ? "3D" : (latest == 0 ? "2D" : "nothing (no wish recorded)"));
	}
}

/*!
 * #541: close the gate and destroy the lens handle, BEFORE anything else on the
 * instance goes. Waits for a lens call in flight (one SR round trip at most).
 * Idempotent.
 */
void
lens_retire(leiasr_d3d11 *sr)
{
	sr->lens_gate.retire([sr]() {
#ifdef DXR_LEIA_HAS_SR_V2
		// The v2 lens must be destroyed; the v1 one must NOT. That is not
		// because ownership inverted — v2 adds a second, smaller object that v1
		// has no equivalent of:
		//
		//   v1 SwitchableLensHint : owned by the SRContext. Deleting it is a
		//                           double-free, which is why it is only nulled.
		//   v2 SrLens             : a thin handle WRAPPER we own, over that same
		//                           context-owned hint. srDestroyLens frees only
		//                           the wrapper and deliberately does not touch
		//                           the hint underneath.
		//
		// So there is no double-free hazard in calling it, and skipping it leaks
		// the wrapper (one small struct), not the lens. Confirmed against the SR
		// runtime source — sr_lens.h documents neither.
		if (sr->lens_v2 != nullptr) {
			// SR D3: a bound lens's request is context-owned and survives
			// srDestroyLens; a segment DP going away (the window left that
			// screen) must hand the panel back to 2D explicitly. The
			// active-display lens keeps today's behaviour (the service owns it).
			if (sr->lens_bound) {
				(void)srLensDisable(sr->lens_v2);
			}
			leia_sr_serialized([&] { return srDestroyLens(sr->lens_v2); });
			sr->lens_v2 = nullptr;
			sr->lens_bound = false;
		}
#endif
		// SwitchableLensHint is managed by SRContext — do NOT delete it manually.
		// SRContext::~SRContext() calls deleteAllSenses() which cleans it up.
		// Manually deleting it causes a crash (double-free).
		sr->lens_hint = nullptr;
	});
}

/*!
 * runtime#939: how long the lens worker holds a 2D wish before applying it, so
 * a 3D wish that follows within the window replaces it and the pair collapses
 * to no lens movement at all. Every 3D->2D writer funnels through the mailbox
 * (the runtime's mode request, its teardown failsafe, the zone-mask verdict), and
 * a present-owner that has just been uncovered re-asks for 3D ~300 ms after a
 * stale 2D was replayed on its behalf -- so without this the switchable lens
 * went 3D -> 2D -> 3D on every focus trade against a second client (a visible
 * blink), and the ~16 ms 3D -> 2D -> 3D churn on every 3D entry when the mask
 * verdict races the app's own request. The window is deliberately SHORT: it
 * coalesces those bursts and is imperceptible on a real 3D -> 2D transition
 * (leaving a 3D page), which must still go flat promptly -- a long hold there
 * is a regression, not a fix. 2D -> 3D is never held.
 * DXR_LEIA_LENS_2D_DWELL_MS, default 75; 0
 * applies 2D immediately (the pre-#939 behaviour).
 */
static int64_t
lens_2d_dwell_ms()
{
	static int64_t ms = -1;
	if (ms < 0) {
		const char *e = std::getenv("DXR_LEIA_LENS_2D_DWELL_MS");
		ms = (e != nullptr && e[0] != '\0') ? atoll(e) : 75;
		if (ms < 0) {
			ms = 0;
		}
	}
	return ms;
}

/*!
 * #215: drain the lens mailbox on our own thread, then exit. Latest wish wins
 * — a burst of flips collapses to however many values we actually observe.
 *
 * The whole body is wrapped in a catch-all: an exception escaping a
 * std::thread body terminates the process, and the SR SDK throws as routine
 * control flow.
 *
 * The #158 in-place reconnect worker tears down lens_v2 / lens_hint on its OWN
 * thread; it joins this worker first (lens_worker_join, #527), so a worker in
 * its 2D dwell lands that call on the old objects before they go rather than
 * on freed ones afterwards. A worker spawned AFTER that join (a request that
 * passed its READY check just before the reconnect armed) is covered by the
 * lens gate (#541): its call either lands before the teardown's retire, or
 * becomes a no-op that the rebuilt lens's publish re-requests.
 */
void
lens_worker_body(leiasr_d3d11 *sr)
{
	try {
		for (;;) {
			int wish = sr->lens_mailbox.exchange(-1, std::memory_order_acq_rel);
			while (wish >= 0) {
				// runtime#939: a 2D wish waits out its dwell here; a 3D wish posted
				// meanwhile replaces it (and is applied below -- a same-state SR
				// call when the lens never left 3D, which the SR service treats as a
				// no-op). A repeated 2D neither extends nor shortens the wait, and
				// lens_quit (destroy / reconnect on the way) ends it at once.
				if (wish == 0) {
					const int64_t dwell_ms = lens_2d_dwell_ms();
					if (dwell_ms > 0 && !sr->lens_quit.load(std::memory_order_acquire)) {
						const ULONGLONG deadline = GetTickCount64() + (ULONGLONG)dwell_ms;
						bool superseded = false;
						while (GetTickCount64() < deadline &&
						       !sr->lens_quit.load(std::memory_order_acquire)) {
							Sleep(5);
							if (sr->lens_mailbox.exchange(-1, std::memory_order_acq_rel) == 1) {
								superseded = true;
								break;
							}
						}
						if (superseded) {
							U_LOG_W("SR D3D11 display mode: 2D wish withdrawn -- 3D re-asked inside the "
							        "%lld ms dwell, the lens is not moved through 2D (runtime #939)",
							        (long long)dwell_ms);
							wish = 1;
						}
					}
				}
				LARGE_INTEGER t0 = {}, t1 = {}, freq = {};
				QueryPerformanceFrequency(&freq);
				QueryPerformanceCounter(&t0);
				// #541: no lens_present() pre-check here. The gate decides, under
				// its lock: a wish that meets a retired lens (a #158 rebuild under
				// way) is recorded as deferred, and the publish of the rebuilt lens
				// re-requests the runtime's latest wish. Pre-checking would drop it
				// silently instead.
				const bool had_lens = lens_present(sr);
				try {
					const leia::lens_gate_result res = lens_set(sr, wish == 1);
					QueryPerformanceCounter(&t1);
					const double ms =
					    freq.QuadPart > 0
					        ? (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart
					        : 0.0;
					if (res == leia::lens_gate_result::applied && had_lens) {
						U_LOG_W("SR D3D11 display mode switched to %s (async lens, SR call %.1f ms)",
						        wish == 1 ? "3D" : "2D", ms);
					} else if (res == leia::lens_gate_result::failed) {
						U_LOG_E("Failed to switch SR D3D11 display mode to %s (async lens)",
						        wish == 1 ? "3D" : "2D");
					}
					// deferred: logged once by lens_publish when the rebuild lands.
				} catch (...) {
					U_LOG_E("Failed to switch SR D3D11 display mode to %s (async lens)",
					        wish == 1 ? "3D" : "2D");
				}
				wish = sr->lens_mailbox.exchange(-1, std::memory_order_acq_rel);
			}

			sr->lens_worker_busy.store(false, std::memory_order_release);

			// Close the race: a wish posted after our last exchange and
			// before busy dropped saw busy == true and did not spawn.
			if (sr->lens_mailbox.load(std::memory_order_acquire) < 0) {
				break;
			}
			if (sr->lens_worker_busy.exchange(true, std::memory_order_acq_rel)) {
				break; // a poster took over — it owns the mailbox now
			}
		}
	} catch (...) {
		// Nothing may escape a thread body. Drop the claim so the next wish
		// can spawn a replacement worker.
		sr->lens_worker_busy.store(false, std::memory_order_release);
		U_LOG_E("SR D3D11 async lens worker aborted on an exception");
	}
}

/*!
 * #215: join whatever lens worker is still running and empty the mailbox.
 * Bounded by one in-flight SR call. A no-op when no worker was ever spawned
 * (a default-constructed std::thread is not joinable).
 *
 * Every path that deletes the struct or tears down the SDK objects must call
 * this first (#527): std::thread's destructor calls std::terminate on a
 * joinable thread, and a finished worker stays joinable until joined. A
 * PENDING weaver can still own one: a #158 reconnect starts from a READY
 * weaver that may have posted lens wishes, and the create worker itself posts
 * a recorded 2D wish through lens_post before its READY CAS. So the reconnect
 * worker joins before its teardown, and the create/reconnect worker joins on
 * every CANCELLED exit before `delete`.
 *
 * Never call it from the lens worker itself (self-join), and never with a
 * lock the lens worker takes: it uses atomics plus lens_set, which takes the
 * lens gate (#541) — so never join while holding the gate (see the lock order
 * in the struct).
 */
void
lens_worker_join(leiasr_d3d11 *sr)
{
	// runtime#939: a worker in its 2D dwell applies at once and exits, so the
	// join stays bounded by one SR call and a departing DP still lands its 2D.
	sr->lens_quit.store(true, std::memory_order_release);
	{
		std::lock_guard<std::mutex> g(sr->lens_thread_mtx);
		if (sr->lens_thread.joinable()) {
			sr->lens_thread.join();
		}
	}
	sr->lens_quit.store(false, std::memory_order_release);
	sr->lens_mailbox.store(-1, std::memory_order_release);
}

/*!
 * #215 / runtime#939: post @p wish to the lens mailbox and make sure a worker
 * is draining it. Falls back to a synchronous SR call if a thread cannot be
 * created; returns false only when that fallback call itself failed.
 */
static bool
lens_post(leiasr_d3d11 *sr, int wish)
{
	sr->lens_mailbox.store(wish, std::memory_order_release);
	if (!sr->lens_worker_busy.exchange(true, std::memory_order_acq_rel)) {
		std::lock_guard<std::mutex> g(sr->lens_thread_mtx);
		if (sr->lens_thread.joinable()) {
			// The previous worker has already dropped busy -> it is on its way
			// out; the join is ~immediate.
			sr->lens_thread.join();
		}
		try {
			sr->lens_thread = std::thread([sr]() { lens_worker_body(sr); });
		} catch (...) {
			// Thread creation failed: fall back to synchronous, drop busy.
			sr->lens_worker_busy.store(false, std::memory_order_release);
			int w = sr->lens_mailbox.exchange(-1, std::memory_order_acq_rel);
			if (w >= 0) {
				try {
					// Under lens_thread_mtx: allowed, the gate sits below it.
					if (lens_set(sr, w == 1) == leia::lens_gate_result::failed) {
						return false;
					}
				} catch (...) {
					return false;
				}
			}
		}
	}
	return true;
}

/*!
 * After a successful re-bind: the drag-snap owner follows the window bound
 * now. The create-time answer is stale once the weaver moves to a window of
 * another process (the service's panel DP re-bound to an IPC client's
 * window), which the SDK cannot subclass — keeping it declines the runtime's
 * snap with nobody snapping, and the 3D stutters while that window is
 * dragged. One WARN per change (a lifecycle event, never per frame).
 */
static void
w_rebind_update_drag_snap_owner(leiasr_d3d11 *sr, HWND hwnd)
{
	const bool in_process = leia_win_hwnd_in_this_process(hwnd);
	const bool now = leia_win_sr_sdk_owns_drag_snap_after_rebind(sr->sdk_drag_snap_plan, in_process);
	const bool was = sr->sdk_drag_snap.exchange(now, std::memory_order_relaxed);
	if (was != now) {
		U_LOG_W("D3D11 snap: window re-bound to hwnd=%p (%s process) - drag phase-snap owner now %s "
		        "(sdk_drag_snap %d -> %d)",
		        (void *)hwnd, in_process ? "this" : "another", now ? "the SDK hook" : "the runtime",
		        (int)was, (int)now);
	}
}

/*!
 * runtime#1008: re-point a LIVE weaver at another window, on whichever API
 * family this instance is on. Both families expose it (v1
 * IWeaverBase1::setWindowHandle, v2 srWeaverSetWindowHandle) — the SDK
 * re-reads the window's geometry and re-subclasses its WndProc; it does not
 * touch the lens. Caller guarantees w_ready().
 *
 * Returns false on any SDK refusal so the runtime can fall back to
 * destroy+recreate. Never throws (the runtime is C).
 */
bool
w_set_window(leiasr_d3d11 *sr, HWND hwnd)
{
#ifdef DXR_LEIA_HAS_SR_V2
	if (sr->weaver_v2 != nullptr) {
		const SrResult r = srWeaverSetWindowHandle(sr->weaver_v2, (SrNativeWindowHandle)hwnd);
		if (!SR_SUCCEEDED(r)) {
			U_LOG_W("SR v2 srWeaverSetWindowHandle failed: %s (%d)", leia_sr_v2_result_str(r), (int)r);
			return false;
		}
		// #158: a reconnect recreates the weaver from scratch and has no
		// caller to take the window from — keep the record current here.
		sr->bound_hwnd.store(reinterpret_cast<uintptr_t>(hwnd), std::memory_order_relaxed);
		w_rebind_update_drag_snap_owner(sr, hwnd);
		return true;
	}
#endif
	if (sr->weaver == nullptr) {
		return false;
	}
	try {
		// Same DPI dance as creation: the SDK re-reads the HWND's geometry
		// here and must see physical pixels (see create_weaver_attempt).
		DPI_AWARENESS_CONTEXT oldDpiCtx =
		    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
		sr->weaver->setWindowHandle(hwnd);
		if (oldDpiCtx != NULL) {
			SetThreadDpiAwarenessContext(oldDpiCtx);
		}
	} catch (...) {
		U_LOG_E("SR D3D11 setWindowHandle(%p) threw — re-bind refused", (void *)hwnd);
		return false;
	}
	// #158: see the v2 branch — the reconnect worker recreates from this.
	sr->bound_hwnd.store(reinterpret_cast<uintptr_t>(hwnd), std::memory_order_relaxed);
	// v1 never declines (sdk_drag_snap_plan stays false; only the v2 snap
	// reads the flag), but keep the record honest on both families.
	w_rebind_update_drag_snap_owner(sr, hwnd);
	return true;
}

/*!
 * One full weaver-creation attempt (both API arms + the shared latency
 * config). Factored out of leiasr_d3d11_create so the #144 async worker can
 * run the identical body off the critical path. On failure every partially
 * created SDK object is torn down and nulled, so the struct is reusable for
 * a retry.
 */
bool
create_weaver_attempt(leiasr_d3d11 *sr, double max_time, void *hwnd)
{
#ifdef DXR_LEIA_HAS_SR_V2
	if (leia_sr_api_selected() == LEIA_SR_API_V2) {
		// Deliberately NOT falling back to v1 on failure.
		//
		// The selector already established that the v2 runtime loads and speaks
		// our API version; a failure past that point is a real fault (no SR
		// display, no device, a lost GPU) that v1 would hit for the same reason.
		// Silently retrying on the other path would convert a clear error into a
		// working-but-unexplained session on an API family nobody chose, and the
		// log would say "using v2" while the process ran v1. That is precisely
		// the divergence the selector exists to prevent.
		if (!create_v2(max_time, hwnd, *sr)) {
			U_LOG_E("SR v2 weaver creation failed - not falling back to v1 "
			        "(set DXR_LEIA_SR_API=v1 to force it)");
			return false;
		}
	} else
#endif
	{
		// Create SR context
		if (!create_sr_context(max_time, *sr)) {
			// create_sr_context can fail AFTER the context exists (display
			// never became ready) — clean the partial so a retry starts fresh.
			if (sr->context != nullptr) {
				leia_sr_serialized([&] { return SR::SRContext::deleteSRContext(sr->context); });
				sr->context = nullptr;
			}
			return false;
		}

		// Create D3D11 weaver (SR SDK installs its WndProc via SetWindowLongPtr).
		// Set DPI awareness so the SDK sees physical pixels when it queries the
		// HWND. See LeiaInc/LeiaSR@a8a9fb9 for the pattern.
		DPI_AWARENESS_CONTEXT oldDpiCtx =
		    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
		WeaverErrorCode result = leia_sr_serialized([&] {
			return SR::CreateDX11Weaver(sr->context, sr->d3d11_context, static_cast<HWND>(hwnd), &sr->weaver);
		});
		if (oldDpiCtx != NULL) {
			SetThreadDpiAwarenessContext(oldDpiCtx);
		}
		if (result != WeaverErrorCode::WeaverSuccess) {
			U_LOG_E("Failed to create SR D3D11 weaver: %d", (int)result);
			leia_sr_serialized([&] { return SR::SRContext::deleteSRContext(sr->context); });
			sr->context = nullptr;
			sr->weaver = nullptr;
			return false;
		}

		// Initialize the context AFTER the weaver has been registered.
		// initialize() starts the senses.
		sr->context->initialize();

		// Set default latency (1 frame). Kept as the fallback for
		// LEIA_D3D11_ADAPTIVE_LATENCY=0; the adaptive per-frame setLatency()
		// below overrides it (setLatency disables the SDK's frames mode).
		w_set_latency_in_frames(sr, 1);
	}

	// EVERYTHING BELOW IS SHARED BY BOTH PATHS and must stay that way. The
	// adaptive-latency configuration is runtime policy, not SDK plumbing: an
	// early return from the v2 branch above would silently skip it, leaving
	// v2 on the SDK default while v1 ran adaptive — which would present as
	// "v2 has worse latency" rather than as the configuration bug it is.

	// Adaptive-latency knobs, mirroring the VK arm's LEIA_VK_* set:
	//   LEIA_D3D11_ADAPTIVE_LATENCY=0   disable (keep SDK frames-based default)
	//   LEIA_D3D11_LATENCY_FIXED_US=N   bypass adaptive, pin setLatency(N) once
	//   LEIA_D3D11_LATENCY_FRAMES=f     N_buffered (default 1.0; 0 under late-weave)
	//   LEIA_D3D11_PANEL_HZ=hz          panel refresh for display term (default 60)
	//   LEIA_D3D11_LATENCY_DISPLAY_US=N override display term outright
	//   LEIA_D3D11_LATENCY_MIN_US/_MAX_US/_EMA_ALPHA  clamps + smoothing
	//   DXR_LEIA_SR_TARGET_TIME / setting TARGET_TIME = auto|on|off
	//                                   (default auto: on where the SR
	//                                   runtime answers srWeaverGetPanelTiming)
	//                                   express the horizon computed below as
	//                                   an ABSOLUTE target (srGetTimeUs +
	//                                   horizon) instead of pushing it through
	//                                   setLatency; off is the kill switch.
	//                                   Per-weaver probe + clock gate still
	//                                   decide; see leia_sr_v2_common.h.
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

		const char *en = std::getenv("LEIA_D3D11_ADAPTIVE_LATENCY");
		sr->adaptive_latency_enabled = !(en != nullptr && en[0] == '0');
		// Heuristic fallback keeps the classic 1-frame default: paced paths now
		// get their horizon from the runtime's MEASURED feed (set_frame_timing),
		// so the heuristic only serves never-measured paths (e.g. VK DComp
		// transparent) — where pre-late-weave pacing still applies and N=1 is
		// the correct shape. Replaces the interim DXR_LATE_WEAVE env coupling.
		sr->latency_frames_factor = getf("LEIA_D3D11_LATENCY_FRAMES", 1.0f);
		sr->latency_min_us = getu("LEIA_D3D11_LATENCY_MIN_US", 5000);
		sr->latency_max_us = getu("LEIA_D3D11_LATENCY_MAX_US", 60000);
		sr->latency_fixed_us = getu("LEIA_D3D11_LATENCY_FIXED_US", 0);
		float a = getf("LEIA_D3D11_LATENCY_EMA_ALPHA", 0.15f);
		sr->latency_ema_alpha = a < 0.01f ? 0.01f : (a > 1.0f ? 1.0f : a);

		float panel_hz = getf("LEIA_D3D11_PANEL_HZ", 60.0f);
		uint64_t disp_default = (panel_hz > 1.0f) ? (uint64_t)(1.0e6 / panel_hz + 0.5) : 16667;
		sr->display_term_us = getu("LEIA_D3D11_LATENCY_DISPLAY_US", disp_default);

		if (sr->latency_fixed_us > 0) {
			w_set_latency(sr, sr->latency_fixed_us);
			sr->last_set_latency_us = sr->latency_fixed_us;
			sr->adaptive_latency_enabled = false;
			U_LOG_W("Leia D3D11 weave latency: FIXED %llu us (adaptive disabled)",
			        (unsigned long long)sr->latency_fixed_us);
		} else if (sr->adaptive_latency_enabled) {
			U_LOG_W("Leia D3D11 weave latency: ADAPTIVE (horizon = %.2f x frame_interval + %llu us display, clamp %llu..%llu us, alpha %.2f)",
			        (double)sr->latency_frames_factor,
			        (unsigned long long)sr->display_term_us,
			        (unsigned long long)sr->latency_min_us,
			        (unsigned long long)sr->latency_max_us, sr->latency_ema_alpha);
		} else {
			U_LOG_W("Leia D3D11 weave latency: SDK frames-based default (adaptive off)");
		}
	}

	// #541: the lens on this new instance exists — lens calls may run from here
	// on, and nothing ran on it before. Every create (first, async, #158
	// reconnect) comes through here, after the lens and before any READY CAS.
	lens_publish(sr);

	return true;
}

/*!
 * Tear down every SDK object on the struct (both arms + the #625 snap
 * probe), leaving the struct itself alive. Shared by leiasr_d3d11_destroy
 * and the #144 async worker's cancelled path.
 */
void
destroy_sdk_objects(leiasr_d3d11 *sr)
{
	// #541 FIRST: the lens belongs to the instance. Close the gate (waiting out a
	// lens call in flight) and destroy the lens handle before anything on the
	// instance goes — the weaver, the senses, and above all srDestroyInstance,
	// which frees the hint the lens points into. From here on a lens call is a
	// no-op that the next publish re-requests.
	lens_retire(sr);

	// The target-time latch is per WEAVER, and the #158 in-place reconnect
	// recreates the weaver on this same struct. Reset it here so the new
	// weaver gets its own probe + clock gate rather than inheriting a verdict
	// reached about a weaver that no longer exists -- and so the one-shot
	// probe stays what it claims to be: the first target-time call made on
	// that weaver, before any real target.
	sr->target_state = 0; // LEIA_SR_TARGET_UNKNOWN
	sr->target_pending = false;
	sr->target_logged = false;
	sr->panel_timing = {};
	sr->target_pending_us = 0;
	sr->target_pending_horizon_us = 0;

#ifdef DXR_LEIA_HAS_SR_V2
	// The recorder FIRST: it holds senses on instance_v2 and a file, and its
	// destroy removes the SDK callbacks before destroying the senses (which
	// must themselves go before the instance). Doing it here also gives the
	// #158 in-place reconnect the behaviour the recorder wants for free — the
	// old file is closed with its trailer and the rebuilt weaver opens a new
	// one, instead of one file silently spanning two different weavers.
	leia_sr_predict_trace_destroy(&sr->trace);
	// The presence monitor is a sense on instance_v2 too: before it.
	leia_sr_presence_monitor_destroy(&sr->presence);
	sr->trace_push_us = 0;
	sr->trace_pushed = false;
	sr->trace_now_valid = false;
	sr->trace_seq = 0;
	sr->trace_warn = {};
#endif

	// #625: tear down the phase-snap probe (weaver restores the probe window's
	// WndProc) before the SRContext goes away.
	if (sr->snap_probe_weaver != nullptr) {
		leia_sr_serialized([&] { sr->snap_probe_weaver->destroy(); });
		sr->snap_probe_weaver = nullptr;
	}
	if (sr->snap_probe_hwnd != nullptr) {
		DestroyWindow(sr->snap_probe_hwnd);
		sr->snap_probe_hwnd = nullptr;
	}

#ifdef DXR_LEIA_HAS_SR_V2
	if (sr->weaver_v2 != nullptr) {
		// The lens (srDestroyLens) already went in lens_retire() at the top.
		leia_sr_serialized([&] { return srDestroyWeaver(sr->weaver_v2); });
		sr->weaver_v2 = nullptr;

		if (sr->instance_v2 != nullptr) {
			leia_sr_serialized([&] { return srDestroyInstance(sr->instance_v2); });
			sr->instance_v2 = nullptr;
		}
		return;
	}
#endif

	// The v1 lens hint was nulled (never deleted: the SRContext owns it) in
	// lens_retire() at the top.

	// Destroy weaver (SR SDK restores the app's original WndProc)
	if (sr->weaver != nullptr) {
		leia_sr_serialized([&] { sr->weaver->destroy(); });
		sr->weaver = nullptr;
	}

	// Destroy context
	if (sr->context != nullptr) {
		leia_sr_serialized([&] { return SR::SRContext::deleteSRContext(sr->context); });
		sr->context = nullptr;
	}
}

/*!
 * destroy_sdk_objects() for the paths that run on a detached thread (the async
 * create worker's CANCELLED exits, the async destroy reaper) or that return into
 * the runtime's C code (the sync destroy). The SR SDK throws as routine control
 * flow, and an exception escaping a std::thread body is std::terminate: the
 * whole displayxr-service aborts (WER: 0xc0000409, fail-fast subcode 7). The
 * reconnect worker already guards its teardown the same way. A throw here
 * leaves whatever the SDK did not free; the caller still frees `sr`.
 */
static void
destroy_sdk_objects_nothrow(leiasr_d3d11 *sr, const char *where)
{
	try {
		destroy_sdk_objects(sr);
	} catch (...) {
		U_LOG_E("Leia D3D11 %s: SDK teardown threw — continuing (objects it did not free are leaked)", where);
	}
}

/*!
 * #144: worker/reaper threads issue D3D11 calls concurrently with the
 * render thread on the SAME immediate context — v1 weaver construction does
 * one UpdateSubresource, and both arms' SDK destructors call Flush(). The
 * documented D3D11 mechanism for that is ID3D11Multithread protection
 * (a driver-level critical section per context call, negligible next to a
 * 16 ms frame). Enabled once, left on.
 */
void
enable_context_multithread_protection(ID3D11DeviceContext *ctx)
{
	ID3D11Multithread *mt = nullptr;
	if (SUCCEEDED(ctx->QueryInterface(__uuidof(ID3D11Multithread), (void **)&mt)) && mt != nullptr) {
		BOOL prev = mt->SetMultithreadProtected(TRUE);
		mt->Release();
		U_LOG_W("Leia D3D11 async weaver: immediate-context multithread protection ON (was %d)", (int)prev);
	} else {
		U_LOG_W("Leia D3D11 async weaver: ID3D11Multithread unavailable — "
		        "async create/destroy may race the render thread's context use");
	}
}

/*!
 * The arm's v2 `SrInstance` as an opaque pointer for the leia_sr_liveness_*
 * entry points, or NULL on the v1 path (and on a build without the v2 SDK,
 * where the member does not exist at all).
 *
 * Wrapping it keeps every call site identical on both builds — and every one of
 * them MUST pass this, stamp sites included: mixing an SDK-id stamp with an
 * SCM-derived poll would read as a restart that never happened.
 */
void *
v2_instance_of(const leiasr_d3d11 *sr)
{
#ifdef DXR_LEIA_HAS_SR_V2
	return sr != nullptr ? static_cast<void *>(sr->instance_v2) : nullptr;
#else
	(void)sr;
	return nullptr;
#endif
}

/*!
 * Shared body of the #144 async CREATE worker and the #158 in-place RECONNECT
 * worker. Runs on a detached thread and owns the PENDING→READY publish.
 *
 * The two are one function on purpose: the ownership contract is the delicate
 * part, and a second copy of it is a second place for it to rot. That contract
 * (from the struct's async comment block) is unchanged — the thread is
 * DETACHED, so whoever loses the PENDING→{READY,CANCELLED} CAS owns the
 * struct. Every checkpoint below re-reads async_state; on CANCELLED the
 * destroy caller has ALREADY nulled its own pointer and is expecting us to
 * free, so we tear down and delete.
 *
 * @param sr        The instance, in PENDING state.
 * @param max_time  Per-attempt SDK wait budget, in seconds.
 * @param reconnect Accounting/logging only — true when re-driven by
 *                  leiasr_d3d11_poll_backend_state after an SR platform
 *                  generation change.
 * @param start_ms  GetTickCount64() at the trigger, for the reconnect log.
 */
void
async_create_worker_body(leiasr_d3d11 *sr, double max_time, bool reconnect, uint64_t start_ms)
{
	uint32_t attempt = 0;
	//! #468: when the last retry wait was ended by SR identifying the panel (0 = it was not).
	uint64_t identified_ms = 0;
	sr->create_failures.store(0, std::memory_order_release); // #567
	for (;;) {
		if (sr->async_state.load(std::memory_order_acquire) == LEIASR_ASYNC_CANCELLED) {
			// Idempotent, and needed on every path: on the first create
			// iteration there is nothing to tear down, on a retry
			// create_weaver_attempt already cleaned its own partials, and
			// after a reconnect teardown everything is already null.
			// #527: a lens worker may still be joinable (spawned while the
			// weaver was READY, before a reconnect armed); `delete` on a
			// joinable std::thread is std::terminate. No-op if none.
			lens_worker_join(sr);
			destroy_sdk_objects_nothrow(sr, "async create (cancelled)");
			delete sr;
			return;
		}
		attempt++;
		// #469: while this weaver is pending the DP's getters report geometry
		// from the pending-panel refresher's snapshot. Start it here, so the
		// snapshot is warm before the first frame asks; the getters keep it
		// running from then on.
		leiasr_pending_refresh_poke();
		// #468: what SR had identified BEFORE this attempt. Taken after a
		// failed attempt instead, an identification that landed during the
		// attempt left no change to wake on, and only the geometry publish
		// caught it 1-3 s later.
		const leiasr_identify_mark mark = leiasr_identify_mark_take();

		void *hwnd = reinterpret_cast<void *>(sr->bound_hwnd.load(std::memory_order_relaxed));

		// The SDK throws as routine control flow and this is a detached
		// thread — an escaping exception is std::terminate, i.e. the whole
		// service dies. Treat a throw as a failed attempt and retry.
		bool created = false;
		try {
			created = create_weaver_attempt(sr, max_time, hwnd);
		} catch (...) {
			U_LOG_E("Leia D3D11 weaver create attempt %u threw — treating as failure", attempt);
			try {
				destroy_sdk_objects(sr);
			} catch (...) {
			}
			created = false;
		}

		if (created) {
			// runtime#1008: apply a window re-bind recorded while we
			// were creating (the weaver was built against the ORIGINAL
			// hwnd, so without this the DP would silently weave against
			// a window the runtime no longer presents to). Same
			// exactly-once exchange discipline as the lens wish below.
			uintptr_t want = sr->pending_hwnd.exchange(0, std::memory_order_acq_rel);
			if (want != 0) {
				if (w_set_window(sr, reinterpret_cast<HWND>(want))) {
					U_LOG_W("Leia D3D11 async weaver: applied recorded window "
					        "re-bind (hwnd=%p)",
					        (void *)want);
				}
			}
			// Apply any lens wish recorded while we were creating —
			// BEFORE the READY CAS, which must be the last access to
			// sr this thread makes on the success path. A wish that
			// lands in the tiny window between this exchange and the
			// CAS is self-applied by the recorder (it re-checks state
			// after storing), or re-driven by the next mode request.
			// #158 seeds this from last_lens_wish before a reconnect, so
			// a rebuilt weaver comes back in the mode the runtime asked for,
			// and #541's lens_publish (inside create_weaver_attempt) re-seeds
			// it when a lens call raced the teardown and was held.
			int wish = sr->pending_lens_wish.exchange(-1, std::memory_order_acq_rel);
			if (wish == 0 && sr->async_lens && lens_present(sr)) {
				// runtime#939: a 2D recorded while we were creating is usually a
				// leaver's parting state (a fresh panel DP after a teardown); the
				// survivor re-asks for 3D within ~300 ms. Through the mailbox it
				// gets the same dwell as any other 2D instead of moving the lens.
				(void)lens_post(sr, 0);
				U_LOG_W("Leia D3D11 async weaver: recorded lens wish (2D) queued through the "
				        "lens worker's dwell (runtime #939)");
			} else if (wish >= 0 && lens_present(sr)) {
				try {
					lens_set(sr, wish == 1);
					U_LOG_W("Leia D3D11 async weaver: applied recorded lens wish (%s)",
					        wish == 1 ? "3D" : "2D");
				} catch (...) {
				}
			}

			// #158: stamp the incarnation we just connected to BEFORE the
			// release CAS, so any reader that observes READY (acquire) also
			// observes a valid generation. A zero here (SCM unreachable)
			// disables detection rather than faking a restart — see
			// leiasr_d3d11_poll_backend_state.
			const uint64_t prev_gen = sr->platform_generation;
			sr->platform_generation = leia_sr_liveness_platform_generation_ex(v2_instance_of(sr));

			int expected = LEIASR_ASYNC_PENDING;
			if (sr->async_state.compare_exchange_strong(expected, LEIASR_ASYNC_READY,
			                                            std::memory_order_acq_rel)) {
				const uint64_t ready_ms = GetTickCount64();
				if (reconnect) {
					sr->reconnect_count.fetch_add(1, std::memory_order_relaxed);
					U_LOG_W("SR weaver reconnected (generation %llu → %llu), "
					        "%llu ms after trigger, attempt %u",
					        (unsigned long long)prev_gen,
					        (unsigned long long)sr->platform_generation,
					        (unsigned long long)(ready_ms - start_ms), attempt);
				} else {
					U_LOG_W("Leia D3D11 weaver READY (async create, attempt %u)", attempt);
				}
				if (identified_ms != 0) {
					U_LOG_W("Leia D3D11 %s weaver: READY %llu ms after SR identified the panel (#468)",
					        reconnect ? "reconnect" : "async",
					        (unsigned long long)(ready_ms - identified_ms));
				}
				// A weaver came up, so SR has identified the panel: if the
				// process-wide geometry (head device, get_display_info) is
				// still on the boot-time fallback, resolve + publish it now —
				// this retry loop is often the first thing to learn that the
				// panel woke up. After the READY CAS on purpose: `sr` is no
				// longer ours to touch, and this only reads shared statics.
				leiasr_ready_note_weaver_ready();
				return;
			}
			// Destroyed while we were creating — tear down and free.
			// runtime#939: the recorded-wish post just above may have spawned
			// a lens worker (possibly sitting in its 2D dwell); join it before
			// the SDK objects go, and before `delete` meets a joinable thread.
			lens_worker_join(sr);
			destroy_sdk_objects_nothrow(sr, "async create (cancelled after create)");
			delete sr;
			return;
		}

		// #567: a caps query waiting for this create stops waiting now.
		sr->create_failures.fetch_add(1, std::memory_order_acq_rel);
		U_LOG_W("Leia D3D11 %s weaver: create attempt %u failed — retrying in 5 s, or as soon as SR identifies "
		        "the panel",
		        reconnect ? "reconnect" : "async", attempt);
		// #468: after a long unplug SR takes 10-30 s to identify the panel
		// again; an identification that landed in this wait used to sit out
		// the rest of it on the flat blit. End the wait on identification
		// since the attempt began (the shared-memory count edge, or a
		// verified-geometry publish) — at the first tick when it came during
		// the attempt.
		const uint64_t wait_start_ms = GetTickCount64();
		identified_ms = 0;
		for (int i = 0; i < 50; i++) {
			if (sr->async_state.load(std::memory_order_acquire) == LEIASR_ASYNC_CANCELLED) {
				lens_worker_join(sr); // #527: same as the loop-top exit
				destroy_sdk_objects_nothrow(sr, "async create (cancelled in retry wait)");
				delete sr;
				return;
			}
			Sleep(100);
			leiasr_pending_refresh_poke();
			const leiasr_identify_wake woke = leiasr_identified_since(&mark);
			if (woke != LEIASR_IDENTIFY_WAKE_NONE) {
				identified_ms = GetTickCount64();
				U_LOG_W("Leia D3D11 %s weaver: SR identified the panel (%s) %.1f s into the retry wait — "
				        "retrying now (attempt %u) (#468)",
				        reconnect ? "reconnect" : "async", leiasr_identify_wake_name(woke),
				        (double)(identified_ms - wait_start_ms) / 1000.0, attempt + 1);
				break;
			}
		}
	}
}

/*!
 * #158: rebuild the SR SDK objects IN PLACE after the platform restarted.
 *
 * "In place" is the whole point — the @ref leiasr_d3d11 pointer and the
 * owning xrt_display_processor keep their addresses, so the runtime, the
 * compositor and every IPC client are untouched. The alternative (tearing the
 * DP down and asking the runtime to recreate it) is what a service restart
 * already does, and is exactly the outage this issue is about.
 *
 * Entered with async_state already CAS'd READY→PENDING by the poller, so every
 * public entry point is degrading through w_ready() before we touch anything.
 */
void
reconnect_worker_body(leiasr_d3d11 *sr, double max_time)
{
	const uint64_t start_ms = GetTickCount64();

	// A reader that passed w_ready() microseconds before the poller's CAS can
	// still be inside an SDK call. This is the same exposure the #144
	// async-destroy reaper already accepts, and the runtime additionally
	// serialises eye-pos reads against DP lifetime under its render mutex.
	// 100 ms is far longer than any single weaver call.
	Sleep(100);

	// We are about to run SDK teardown + construction off-thread against the
	// shared immediate context, which is what create_async enables this for.
	// Doing it here too is not redundant: a weaver created through the SYNC
	// path (DXR_LEIA_ASYNC_WEAVER=0) never went through create_async, so
	// without this a reconnect on that path would be the one unprotected
	// off-thread context user. Idempotent.
	enable_context_multithread_protection(sr->d3d11_context);

	// #527: a lens worker posted while we were READY (request_display_mode on
	// any 2D/3D switch) holds a raw sr pointer and calls into lens_v2 /
	// lens_hint -- possibly from its 2D dwell, long after it was posted. Join
	// it before destroy_sdk_objects frees those objects; this also leaves
	// lens_thread non-joinable, so a CANCELLED exit below can delete sr. A
	// no-op when no worker was spawned. Our own thread is never the lens
	// worker and holds no lock, so neither self-join nor deadlock. The mailbox
	// it empties is re-asserted from last_lens_wish just below.
	//
	// #541: the join is not the guarantee on its own. A request that passed its
	// READY check just before the CAS can post AFTER this join and spawn a fresh
	// worker, and the synchronous lens path and get_hardware_3d_state never go
	// through the worker at all. What makes all of them safe is the lens gate:
	// destroy_sdk_objects retires it (waiting out a call in flight) before the
	// instance goes, every later lens call is a no-op, and the publish of the
	// rebuilt lens re-requests the latest wish.
	lens_worker_join(sr);

	// Re-assert the mode the runtime last asked for. pending_lens_wish is
	// CONSUMED at publish so it is empty by now; last_lens_wish is the sticky
	// record. Seed it before teardown so a wish arriving mid-rebuild (which
	// writes pending_lens_wish itself) simply wins over this one.
	const int wish = sr->last_lens_wish.load(std::memory_order_acquire);
	if (wish >= 0) {
		sr->pending_lens_wish.store(wish, std::memory_order_release);
	}

	try {
		destroy_sdk_objects(sr);
	} catch (...) {
		U_LOG_E("Leia D3D11 reconnect: SDK teardown threw — continuing into a fresh create");
	}

	// #625: the snap probe is gone with the old SRContext, and a previous
	// lazy-init failure was a property of THAT context — give the fresh one its
	// own chance rather than inheriting a permanent no-snap verdict. Safe to
	// write here: every snap caller is parked on w_ready() while we are PENDING.
	sr->snap_probe_failed = false;

	async_create_worker_body(sr, max_time, /*reconnect=*/true, start_ms);
}

/*!
 * Arm an in-place reconnect: park every entry point on the w_ready() degrade
 * path and spawn exactly one worker.
 *
 * Winning the READY→PENDING CAS both parks the arm and claims the right to
 * spawn, so the WARN is inherently one-shot per armed reconnect. Factored out
 * because there are now TWO detectors that can arm one — the SDK's connection
 * state and the generation token — and this ownership contract must not exist
 * in two copies.
 *
 * @param reason Logged verbatim, so the line names the detector that fired.
 * @return true when THIS call won the claim.
 */
bool
arm_reconnect(leiasr_d3d11 *sr, const char *reason)
{
	int expected = LEIASR_ASYNC_READY;
	if (!sr->async_state.compare_exchange_strong(expected, LEIASR_ASYNC_PENDING, std::memory_order_acq_rel)) {
		return false;
	}

	const uint64_t n = sr->reconnect_count.load(std::memory_order_relaxed) + 1;
	U_LOG_W("%s — reconnecting weaver in place, attempt %llu", reason, (unsigned long long)n);
	// Detached, same ownership contract as the create worker.
	std::thread([sr]() { reconnect_worker_body(sr, 5.0); }).detach();
	return true;
}

} // namespace

extern "C" {

xrt_result_t
leiasr_d3d11_create(double max_time,
                    void *d3d11_device,
                    void *d3d11_context,
                    void *hwnd,
                    uint32_t view_width,
                    uint32_t view_height,
                    struct leiasr_d3d11 **out)
{
	if (d3d11_device == nullptr || d3d11_context == nullptr) {
		U_LOG_E("D3D11 device or context is null");
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	leiasr_d3d11 *sr = new leiasr_d3d11;
	sr->bind_d3d11(d3d11_device, d3d11_context);
	sr->view_width = view_width;
	sr->view_height = view_height;
	// #158: the reconnect worker recreates from this, not from a caller.
	sr->bound_hwnd.store(reinterpret_cast<uintptr_t>(hwnd), std::memory_order_relaxed);

	if (!create_weaver_attempt(sr, max_time, hwnd)) {
		delete sr;
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}
	// #158: stamp the SR platform incarnation we connected to.
	sr->platform_generation = leia_sr_liveness_platform_generation_ex(v2_instance_of(sr));
	// async_state already defaults to LEIASR_ASYNC_READY on the sync path.

	// Same late-geometry hook as the async worker (see async_create_worker_body).
	leiasr_ready_note_weaver_ready();

	*out = sr;

	U_LOG_I("Created D3D11 SR weaver for HWND %p, view size %ux%u", hwnd, view_width, view_height);

	return XRT_SUCCESS;
}

xrt_result_t
leiasr_d3d11_create_async(double max_time,
                          void *d3d11_device,
                          void *d3d11_context,
                          void *hwnd,
                          uint32_t view_width,
                          uint32_t view_height,
                          struct leiasr_d3d11 **out)
{
	if (d3d11_device == nullptr || d3d11_context == nullptr) {
		U_LOG_E("D3D11 device or context is null");
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	leiasr_d3d11 *sr = new leiasr_d3d11;
	sr->bind_d3d11(d3d11_device, d3d11_context);
	sr->view_width = view_width;
	sr->view_height = view_height;
	// #158: the reconnect worker recreates from this, not from a caller.
	sr->bound_hwnd.store(reinterpret_cast<uintptr_t>(hwnd), std::memory_order_relaxed);
	sr->async_state.store(LEIASR_ASYNC_PENDING, std::memory_order_relaxed);

	// The worker (and the async destroy reaper) will touch the shared
	// immediate context from off-thread — see the helper's comment.
	enable_context_multithread_protection(sr->d3d11_context);

	// Detached by design: whoever loses the PENDING→{READY,CANCELLED} CAS
	// owns/frees the struct (see the struct's async comment block). The body
	// is shared with the #158 in-place reconnect worker — hwnd comes off the
	// struct (bound_hwnd), which set_window keeps current.
	std::thread([sr, max_time]() {
		async_create_worker_body(sr, max_time, /*reconnect=*/false, /*start_ms=*/0);
	}).detach();

	*out = sr;

	U_LOG_W("Leia D3D11 weaver creation started ASYNC for HWND %p — DP degrades to flat blit until ready", hwnd);

	return XRT_SUCCESS;
}

xrt_result_t
leiasr_d3d11_create_for_screen(double max_time,
                               void *d3d11_device,
                               void *d3d11_context,
                               void *hwnd,
                               uint64_t display_id,
                               const struct leia_win_screen_origin *origin,
                               bool async,
                               struct leiasr_d3d11 **out)
{
	if (d3d11_device == nullptr || d3d11_context == nullptr) {
		U_LOG_E("D3D11 device or context is null");
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	leiasr_d3d11 *sr = new leiasr_d3d11;
	sr->bind_d3d11(d3d11_device, d3d11_context);
	sr->view_width = 0;
	sr->view_height = 0;
	sr->bound_hwnd.store(reinterpret_cast<uintptr_t>(hwnd), std::memory_order_relaxed);
	// The plan inputs — read by create_v2 on whichever thread creates.
	sr->screen_bound = true;
	sr->bind_display_id = display_id;
	if (origin != nullptr) {
		sr->bind_origin = *origin;
	}

	if (!async) {
		if (!create_weaver_attempt(sr, max_time, hwnd)) {
			delete sr;
			return XRT_ERROR_DEVICE_CREATION_FAILED;
		}
		sr->platform_generation = leia_sr_liveness_platform_generation_ex(v2_instance_of(sr));
		leiasr_ready_note_weaver_ready();
		*out = sr;
		U_LOG_I("Created D3D11 SR per-screen weaver for display 0x%016llx, HWND %p",
		        (unsigned long long)display_id, hwnd);
		return XRT_SUCCESS;
	}

	sr->async_state.store(LEIASR_ASYNC_PENDING, std::memory_order_relaxed);
	enable_context_multithread_protection(sr->d3d11_context);
	std::thread([sr, max_time]() {
		async_create_worker_body(sr, max_time, /*reconnect=*/false, /*start_ms=*/0);
	}).detach();
	*out = sr;
	U_LOG_W("Leia D3D11 per-screen weaver creation started ASYNC for display 0x%016llx, HWND %p — DP flat-blits "
	        "until ready",
	        (unsigned long long)display_id, hwnd);
	return XRT_SUCCESS;
}

bool
leiasr_d3d11_phases_from_present_origin(struct leiasr_d3d11 *leiasr, bool *out_known)
{
	*out_known = false;
	if (leiasr == nullptr || leiasr->async_state.load(std::memory_order_acquire) != LEIASR_ASYNC_READY) {
		return false;
	}
	*out_known = true;
	return leiasr->needs_present_origin;
}

void
leiasr_d3d11_set_present_origin(struct leiasr_d3d11 *leiasr, int32_t panel_x, int32_t panel_y)
{
	if (leiasr == nullptr) {
		return;
	}
	leiasr->present_origin_x.store(panel_x, std::memory_order_relaxed);
	leiasr->present_origin_y.store(panel_y, std::memory_order_relaxed);
}

void
leiasr_d3d11_destroy(struct leiasr_d3d11 **leiasr_ptr)
{
	if (leiasr_ptr == nullptr || *leiasr_ptr == nullptr) {
		return;
	}

	leiasr_d3d11 *sr = *leiasr_ptr;
	*leiasr_ptr = nullptr;

	// #144: still creating? Flag CANCELLED and hand ownership to the worker —
	// it observes the flag, tears down whatever it created, and frees sr.
	int expected = LEIASR_ASYNC_PENDING;
	if (sr->async_state.compare_exchange_strong(expected, LEIASR_ASYNC_CANCELLED,
	                                            std::memory_order_acq_rel)) {
		U_LOG_W("Leia D3D11 weaver destroy while async create pending — worker will clean up");
		return;
	}

	// #215: the async lens worker holds a raw sr pointer — it must be gone
	// before the SDK objects it calls into are. On the caller's thread here,
	// but bounded by one in-flight SR call (the mailbox is emptied, so the
	// worker cannot pick up more work).
	lens_worker_join(sr);

	destroy_sdk_objects_nothrow(sr, "destroy");
	delete sr;

	U_LOG_I("Destroyed D3D11 SR weaver");
}

void
leiasr_d3d11_destroy_async(struct leiasr_d3d11 **leiasr_ptr)
{
	if (leiasr_ptr == nullptr || *leiasr_ptr == nullptr) {
		return;
	}

	leiasr_d3d11 *sr = *leiasr_ptr;
	*leiasr_ptr = nullptr;

	// Still creating? Same hand-off as the sync destroy.
	int expected = LEIASR_ASYNC_PENDING;
	if (sr->async_state.compare_exchange_strong(expected, LEIASR_ASYNC_CANCELLED,
	                                            std::memory_order_acq_rel)) {
		U_LOG_W("Leia D3D11 weaver destroy while async create pending — worker will clean up");
		return;
	}

	// #144: SDK teardown blocks too (weaver->destroy / SRContext teardown /
	// a context Flush in both arms' destructors) and the runtime calls the
	// DP destroy under render_mutex on close/deactivate. Reap detached; the
	// immediate context already has multithread protection on (create_async).
	std::thread([sr]() {
		leiasr_d3d11 *victim = sr;
		// Nothing may escape a detached thread body (std::terminate aborts the
		// service): the SDK teardown is guarded inside the helper, and this
		// catch-all covers the join (std::system_error) as well.
		try {
			// #215: same join as the sync destroy, but INSIDE the reaper — so the
			// wait for an in-flight SR lens call never lands on the caller's
			// (runtime render) thread.
			lens_worker_join(victim);
			destroy_sdk_objects_nothrow(victim, "async reaper");
			delete victim;
			U_LOG_W("Leia D3D11 weaver destroyed (async reaper)");
		} catch (...) {
			U_LOG_E("Leia D3D11 async reaper: teardown threw — weaver struct leaked");
		}
	}).detach();
}

void
leiasr_d3d11_set_input_texture(struct leiasr_d3d11 *leiasr,
                               void *stereo_srv,
                               uint32_t view_width,
                               uint32_t view_height,
                               uint32_t format)
{
	if (leiasr == nullptr || !w_ready(leiasr)) {
		return;
	}

	// Log dimension changes (first time or when dimensions change)
	static uint32_t last_logged_width = 0, last_logged_height = 0;
	if (view_width != last_logged_width || view_height != last_logged_height) {
		U_LOG_I("SR weaver setInputViewTexture: view=%ux%u (expects side-by-side stereo SRV)",
		        view_width, view_height);
		last_logged_width = view_width;
		last_logged_height = view_height;
	}

	leiasr->input_srv = static_cast<ID3D11ShaderResourceView *>(stereo_srv);
	leiasr->view_width = view_width;
	leiasr->view_height = view_height;
	leiasr->input_format = static_cast<DXGI_FORMAT>(format);

	// Configure the weaver with the input texture
	// NOTE: view_width is single-eye width; SR SDK handles the side-by-side stereo layout internally
	w_set_input_texture(leiasr);
}

void
leiasr_d3d11_set_frame_timing(struct leiasr_d3d11 *leiasr,
                              uint64_t weave_to_scanout_ns,
                              uint64_t frame_period_ns)
{
	if (leiasr == nullptr) {
		return;
	}
	// #144: while the async worker is creating, it also writes the latency
	// config fields — skip this push (it re-arrives every frame anyway).
	if (leiasr->async_state.load(std::memory_order_acquire) == LEIASR_ASYNC_PENDING) {
		return;
	}
	leiasr->measured_r_us = weave_to_scanout_ns / 1000;
	if (weave_to_scanout_ns > 0) {
		leiasr->measured_seen_ns = os_monotonic_get_ns();
	}
	// The panel period also upgrades the heuristic fallback's display term
	// (previously a hard-coded 60 Hz constant).
	if (frame_period_ns > 0) {
		leiasr->display_term_us = frame_period_ns / 1000;
	}
}

void
leiasr_d3d11_set_predicted_scanout(struct leiasr_d3d11 *leiasr, uint64_t predicted_weave_to_scanout_ns)
{
	if (leiasr == nullptr) {
		return;
	}
	// #144: same async-creation guard as set_frame_timing.
	if (leiasr->async_state.load(std::memory_order_acquire) == LEIASR_ASYNC_PENDING) {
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
leiasr_d3d11_weave(struct leiasr_d3d11 *leiasr)
{
	if (leiasr == nullptr || !w_ready(leiasr)) {
		U_LOG_W("leiasr_d3d11_weave called with null instance or weaver");
		return;
	}

	// Adaptive weave latency: estimate the motion-to-photon horizon from the
	// achieved weave() interval and feed it to the predictor via setLatency()
	// BEFORE weave() so this frame's eye prediction uses it. Same model and
	// deadband as the VK arm (leia_sr.cpp).
	if (leiasr->adaptive_latency_enabled && leiasr->latency_fixed_us == 0) {
		const uint64_t now_ns = os_monotonic_get_ns();
		if (leiasr->prev_weave_ns != 0) {
			const uint64_t dt_ns = now_ns - leiasr->prev_weave_ns;
			// Ignore hitches / first-frame gaps (>250 ms).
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
		// below — exact for THIS weave, fed RAW (no EMA, no deadband; a
		// smoothed estimate of a non-constant quantity is the failure mode
		// this replaces). Freshness 100 ms: the runtime recomputes per
		// weave, so older means the feed stopped (grid lost).
		const bool forward_fresh = leiasr->forward_horizon_us > 0 &&
		                           (now_ns - leiasr->forward_seen_ns) < 100ULL * 1000 * 1000;
		// Prefer the runtime's MEASURED weave→scanout residual (timing
		// feedback loop) when fresh; heuristic only as fallback.
		const bool measured_fresh = leiasr->measured_r_us > 0 &&
		                            (now_ns - leiasr->measured_seen_ns) < 250ULL * 1000 * 1000;
		// Both producing branches below compute a horizon and converge on the
		// ONE push at the end of the block, so the choice between "duration"
		// (setLatency) and "instant" (setTargetTime) is made in exactly one
		// place. The arithmetic, the clamps and the logs in each branch are
		// unchanged.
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
				U_LOG_W("Leia D3D11 weave latency: #206 FORWARD per-weave horizon engaged "
				        "(%llu us this weave; raw, no smoothing, no deadband)",
				        (unsigned long long)latency_us);
			}
		} else if (measured_fresh || leiasr->ema_interval_ns > 0.0) {
			double horizon_us;
			if (measured_fresh) {
				// One-shot lifecycle log: the horizon source flipped from
				// heuristic to runtime-measured (set_frame_timing loop).
				if (leiasr->measured_ema_us <= 0.0) {
					U_LOG_W("Leia D3D11 weave latency: MEASURED horizon engaged (%llu us, display term %llu us)",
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
					U_LOG_W("Leia D3D11 target time: no runtime horizon for this weave - heuristic "
					        "fallback: one panel period (%u us) as the target",
					        (unsigned)leiasr->display_term_us);
				}
			}
			if (horizon_us < (double)leiasr->latency_min_us)
				horizon_us = (double)leiasr->latency_min_us;
			if (horizon_us > (double)leiasr->latency_max_us)
				horizon_us = (double)leiasr->latency_max_us;
			const uint64_t latency_us = (uint64_t)(horizon_us + 0.5);

			// Deadband: only re-push on a meaningful change (>=250 us).
			// It governs the setLatency push ONLY (see the convergence point
			// below): a target is an instant, not a level, so a deadband on it
			// would be meaningless.
			const uint64_t prev = leiasr->last_set_latency_us;
			const uint64_t diff = latency_us > prev ? latency_us - prev : prev - latency_us;
			deadband_applies = true;
			deadband_pass = (prev == 0 || diff >= 250);
			// The 2000-us log throttle implies the 250-us deadband, so hoisting
			// the log out of the push is exactly equivalent to the nesting it
			// replaces.
			if (prev == 0 || diff >= 2000) {
				U_LOG_I("Leia D3D11 adaptive latency: %llu us (%.2f ms/frame ~ %.0f fps; %.2f x iv + %llu us disp)",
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
			// OBSERVATIONAL RECORDER, pure store, no control flow: the
			// horizon THIS weave computed, captured BEFORE the deadband
			// below can decide not to push it. Nothing in the weave path
			// reads this field.
			leiasr->trace_push_us = push_us;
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
				// DIAGNOSTIC override (leia_sr_target_horizon_override_us):
				// 0 = unset = push exactly what was computed. Recorded as
				// push_us in the trace so the file says what was ASKED.
				const uint64_t ovr_us = leia_sr_target_horizon_override_us();
				const uint64_t tgt_push_us = ovr_us != 0 ? ovr_us : push_us;
				w_push_target_time(leiasr, tgt_push_us, (ovr_us == 0 && forward_fresh) ? leiasr->forward_stamp_us : 0);
				leiasr->last_set_latency_us = tgt_push_us;
				leiasr->trace_push_us = tgt_push_us;
				leiasr->trace_pushed = true; // observational, pure store
			} else if (!deadband_applies || deadband_pass) {
				w_set_latency(leiasr, push_us);
				leiasr->last_set_latency_us = push_us;
				leiasr->trace_pushed = true; // observational, pure store
			}
		}
	}

	// Observational recorder: the legacy arm's one clock read, immediately
	// before the weave. No-op when the recorder is off or on the target arm.
	w_trace_pre_weave(leiasr);

	// The weaver writes to the currently bound render target.
	// Make sure OMSetRenderTargets and RSSetViewports have been called.
	// Set DPI awareness so any internal GetClientRect returns physical pixels.
	DPI_AWARENESS_CONTEXT oldDpiCtx =
	    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	w_weave(leiasr);
	if (oldDpiCtx != NULL) {
		SetThreadDpiAwarenessContext(oldDpiCtx);
	}

	// Observational recorder: one row per weave, on BOTH arms. Runs BEFORE
	// the acceptance log because that log consumes `target_pending`, which is
	// this record's exact "did a target land this weave?".
	w_trace_record(leiasr);

	// Read the acceptance back AFTER the weave: the target resolves to a
	// horizon inside srWeaverWeave, so this reports what THIS weave predicted
	// against. One line, once per weaver.
	w_log_target_acceptance(leiasr);
}

/*!
 * #625: lazily create the hidden probe window + its SR weaver (which installs
 * the SDK's phase-snap WndProc subclass in-process). Reuses the live SRContext +
 * immediate context; the probe weaver never weaves. Returns true when the probe
 * is ready. Must run on the snap-calling thread (WndProc dispatch is
 * thread-affine) and under the render mutex (shared immediate context).
 */
static bool
leiasr_d3d11_snap_probe_ensure(struct leiasr_d3d11 *leiasr)
{
	if (leiasr->snap_probe_weaver != nullptr) {
		return true;
	}
	if (leiasr->snap_probe_failed) {
		return false; // tried once, don't thrash the SR SDK every drag step
	}
	if (leiasr->context == nullptr || leiasr->d3d11_context == nullptr) {
		leiasr->snap_probe_failed = true;
		return false;
	}

	// Register the probe window class once per process.
	static const wchar_t *kProbeClass = L"DXRLeiaSnapProbe";
	static bool class_registered = false;
	HINSTANCE hinst = GetModuleHandleW(nullptr);
	if (!class_registered) {
		WNDCLASSW wc = {};
		wc.lpfnWndProc = DefWindowProcW;
		wc.hInstance = hinst;
		wc.lpszClassName = kProbeClass;
		RegisterClassW(&wc); // benign if already registered
		class_registered = true;
	}

	// Hidden, non-activating popup on the 3D display. Position is overwritten
	// per-snap (SnapToPhase keys off absolute screen coords) and the window is
	// never shown, so it never paints.
	int px = leiasr->display_screen_left;
	int py = leiasr->display_screen_top;
	HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kProbeClass, L"", WS_POPUP, px, py, 1, 1,
	                            nullptr, nullptr, hinst, nullptr);
	if (hwnd == nullptr) {
		U_LOG_W("#625 snap: probe CreateWindowEx failed (err=%lu)", GetLastError());
		leiasr->snap_probe_failed = true;
		return false;
	}

	// Creating a 2nd weaver on the shared SR context transiently perturbs the
	// physical lens (a brief 2D blip) — which, with the present-owner still
	// feeding full-disparity content, would surface as one mismatched
	// 2D-lens+disparity frame (the drag-time crosstalk). Capture the lens state
	// NOW and re-assert it synchronously right after the create (below), so no
	// presented frame ever sees the lens demoted. (We only run lazily, after 3D
	// is already locked, so re-asserting is safe — it never forces 3D inside the
	// SR init-settle window, unlike pre-creating the probe early.)
	// #541: both lens touches go through the lens gate, like every other.
	bool lens_was_3d = false;
	if (!lens_query_3d(leiasr, &lens_was_3d)) {
		lens_was_3d = false;
	}

	// Bind an SR weaver to the probe window — this installs the SDK's real
	// phase-snap WndProc (SetWindowLongPtr on GA_ROOT of hwnd), in-process.
	DPI_AWARENESS_CONTEXT oldDpi = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	SR::IDX11Weaver1 *probe = nullptr;
	WeaverErrorCode result = leia_sr_serialized(
	    [&] { return SR::CreateDX11Weaver(leiasr->context, leiasr->d3d11_context, hwnd, &probe); });
	if (oldDpi != NULL) {
		SetThreadDpiAwarenessContext(oldDpi);
	}
	if (result != WeaverErrorCode::WeaverSuccess || probe == nullptr) {
		U_LOG_W("#625 snap: probe CreateDX11Weaver failed (%d) — drag phase-snap unavailable", (int)result);
		DestroyWindow(hwnd);
		leiasr->snap_probe_failed = true;
		return false;
	}

	// Re-assert the pre-create lens state so the probe's creation blip never
	// reaches a presented frame (see the capture above). Idempotent.
	if (lens_was_3d) {
		(void)lens_set(leiasr, true); // never throws: the v1 call is caught inside
	}

	leiasr->snap_probe_hwnd = hwnd;
	leiasr->snap_probe_weaver = probe;
	leiasr->snap_probe_thread = GetCurrentThreadId();
	U_LOG_W("#625 snap: probe window %p + weaver ready (thread %lu, lens_was_3d=%d)", (void *)hwnd,
	        leiasr->snap_probe_thread, (int)lens_was_3d);
	return true;
}

void
leiasr_d3d11_set_output_entry(struct leiasr_d3d11 *leiasr, uint32_t mode_index)
{
	if (leiasr == nullptr) {
		return;
	}
#ifdef DXR_LEIA_HAS_SR_MULTI_VIEWER
	const uint32_t cur = leiasr->mv_entry.load(std::memory_order_relaxed);
	leiasr->mv_entry.store(leia_multi_viewer_dp_entry(cur, mode_index, "D3D11"), std::memory_order_relaxed);
#else
	(void)mode_index;
#endif
}

bool
leiasr_d3d11_snap_window_rect(struct leiasr_d3d11 *leiasr,
                              int32_t origin_x,
                              int32_t origin_y,
                              int32_t target_x,
                              int32_t target_y,
                              int32_t *out_x,
                              int32_t *out_y)
{
	if (out_x == nullptr || out_y == nullptr) {
		return false;
	}
	*out_x = target_x; // default: no-op snap
	*out_y = target_y;
	if (leiasr == nullptr || !w_ready(leiasr)) {
		// #144: also covers "async create pending" — snap simply reports
		// unavailable and the runtime uses the raw drag position.
		return false;
	}

#ifdef DXR_LEIA_HAS_SR_V2
	if (leiasr->weaver_v2 != nullptr) {
		if (leiasr->sdk_drag_snap) {
			// The SDK subclassed this window and snaps its drags itself;
			// a second snap on top of it disagrees and jitters (#2593).
			static bool logged = false;
			if (!logged) {
				logged = true;
				U_LOG_W("%s snap: SDK drag phase-snap owns this window - declining the runtime snap (#2593)",
				        "D3D11");
			}
			return false;
		}
		// The windowless snap — the entry point we asked Leia for, replacing
		// the v1 probe below (a hidden window driven with a synthetic drag,
		// LeiaInc/LeiaSR#163). One body for every backend (runtime#2405):
		// when this returns false the caller keeps its target, and the probe
		// is NOT a fallback — it cannot run on the v2 path.
		return leia_sr_v2_snap_to_phase(leiasr->weaver_v2, "D3D11", origin_x, origin_y, target_x, target_y, out_x,
		                                out_y);
	}
#endif

	if (!leiasr_d3d11_snap_probe_ensure(leiasr)) {
		return false;
	}
	// The SDK WndProc only sees SetWindowPos/SendMessage dispatched on the
	// window's OWNING thread — we created the probe on this (IPC) thread.
	if (GetCurrentThreadId() != leiasr->snap_probe_thread) {
		static bool warned = false;
		if (!warned) {
			U_LOG_W("#625 snap: called from thread %lu but probe owned by %lu — skipping",
			        GetCurrentThreadId(), leiasr->snap_probe_thread);
			warned = true;
		}
		return false;
	}

	HWND h = leiasr->snap_probe_hwnd;
	DPI_AWARENESS_CONTEXT oldDpi = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

	// Drive the SDK's real drag-snap sequence synthetically:
	//   1. place the probe at the drag-start ORIGIN (moving=false ⟹ no snap);
	const UINT kSwp = SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW;
	SetWindowPos(h, nullptr, origin_x, origin_y, 0, 0, kSwp);
	//   2. begin the move — the WndProc records initialX/Y = GetWindowRect (=origin);
	SendMessageW(h, WM_ENTERSIZEMOVE, 0, 0);
	//   3. propose the TARGET — WM_WINDOWPOSCHANGING runs SnapToPhase, rewrites pos->x/y;
	SetWindowPos(h, nullptr, target_x, target_y, 0, 0, kSwp);
	//   4. read back the phase-snapped position the SDK committed;
	RECT r = {};
	bool got = GetWindowRect(h, &r) != 0;
	//   5. end the move.
	SendMessageW(h, WM_EXITSIZEMOVE, 0, 0);

	if (oldDpi != NULL) {
		SetThreadDpiAwarenessContext(oldDpi);
	}
	if (!got) {
		return false;
	}
	*out_x = r.left;
	*out_y = r.top;
	return true;
}

bool
leiasr_d3d11_set_window(struct leiasr_d3d11 *leiasr, void *hwnd)
{
	if (leiasr == nullptr || hwnd == nullptr) {
		return false;
	}

	// #144: weaver still creating — record the handle; the worker applies it
	// at publish. Re-check afterwards exactly as request_display_mode does: if
	// creation completed between the store and the worker's own consume, apply
	// it here (the exchange makes application happen exactly once).
	if (leiasr->async_state.load(std::memory_order_acquire) == LEIASR_ASYNC_PENDING) {
		leiasr->pending_hwnd.store(reinterpret_cast<uintptr_t>(hwnd), std::memory_order_release);
		if (leiasr->async_state.load(std::memory_order_acquire) == LEIASR_ASYNC_READY) {
			uintptr_t want = leiasr->pending_hwnd.exchange(0, std::memory_order_acq_rel);
			if (want != 0) {
				return w_set_window(leiasr, reinterpret_cast<HWND>(want));
			}
		} else {
			U_LOG_W("SR D3D11 window re-bind (hwnd=%p) recorded — weaver still creating",
			        (void *)hwnd);
		}
		// Accepted: whichever weaver publishes will be bound to this window,
		// so the runtime must NOT fall back to destroy+recreate.
		return true;
	}

	if (!w_ready(leiasr)) {
		return false;
	}

	// The snap probe (#625) deliberately needs NO update: it is a hidden
	// service-owned window with its own weaver, and SnapToPhase keys off
	// absolute screen coordinates plus the DLL-global phase grid — it never
	// referenced the bound presentation window.
	return w_set_window(leiasr, static_cast<HWND>(hwnd));
}

/*!
 * Check if weaver's HWND is still valid (for debugging "window handle is invalid" errors).
 */
bool
leiasr_d3d11_check_window_valid(struct leiasr_d3d11 *leiasr, void *hwnd)
{
	if (leiasr == nullptr) {
		return false;
	}

	HWND h = static_cast<HWND>(hwnd);
	if (h == nullptr) {
		U_LOG_W("leiasr_d3d11: HWND is null");
		return false;
	}

	if (!IsWindow(h)) {
		U_LOG_W("leiasr_d3d11: HWND %p is not a valid window", h);
		return false;
	}

	// Check if window is visible
	if (!IsWindowVisible(h)) {
		static bool warned_invisible = false;
		if (!warned_invisible) {
			U_LOG_W("leiasr_d3d11: Window %p is not visible", h);
			warned_invisible = true;
		}
	}

	// Get window position to check if it's on a valid monitor
	RECT rect;
	if (GetWindowRect(h, &rect)) {
		HMONITOR monitor = MonitorFromRect(&rect, MONITOR_DEFAULTTONULL);
		if (monitor == nullptr) {
			U_LOG_W("leiasr_d3d11: Window %p is not on any monitor (rect: %ld,%ld-%ld,%ld)",
			        h, rect.left, rect.top, rect.right, rect.bottom);
			return false;
		}
	}

	return true;
}

enum leia_sr_presence
leiasr_d3d11_get_user_presence(struct leiasr_d3d11 *leiasr)
{
#ifdef DXR_LEIA_HAS_SR_V2
	if (leiasr != nullptr) {
		// A rested weaver means "no viewer", ahead of the display's presence
		// (leia_sr_presence_with_weaver). weaver_v2 is read only once READY.
		const SrWeaver w = w_ready(leiasr) ? leiasr->weaver_v2 : nullptr;
		// MANUAL (XR eye-tracking mode): the weaver's own state decides
		// (leia_sr_presence_with_weaver_mode); the mode is reconciled onto
		// the current weaver here, so a recreated one picks it up too.
		const bool manual = leia_sr_v2_sync_tracking_loss_mode(w, &leiasr->loss_mode, "D3D11");
		leia_sr_v2_sync_keep_tracking(w, &leiasr->keep_tracking, &leiasr->tracking_held_off, "D3D11");
		// SR_SIMULATED_VIEWER: the weaver's TRACKING is the test viewer
		// (leia_sr_presence_with_weaver_viewer). Read only once READY, like w.
		const bool env_viewer = w != nullptr && leiasr->env_viewer;
		return leia_sr_presence_with_weaver_viewer(leia_sr_presence_load(leiasr->presence_state),
		                                           leia_sr_v2_weaver_tracking(w), manual, env_viewer);
	}
#else
	(void)leiasr;
#endif
	return LEIA_SR_PRESENCE_UNKNOWN;
}

bool
leiasr_d3d11_get_predicted_eye_positions(struct leiasr_d3d11 *leiasr,
                                         float out_left_eye[3],
                                         float out_right_eye[3])
{
	if (leiasr == nullptr || !w_ready(leiasr)) {
		return false;
	}

	// On v1 the SDK's getPredictedEyePositions throws ~11 first-chance
	// exceptions per frame (10x leap::api_exception + 1x std::runtime_error)
	// as routine internal control flow when its async cache races the call.
	// Verified empirically in LeiaViewer.exe (Leia's own reference app) —
	// same pattern, same rate. The catch is mandatory: the std::runtime_error
	// must not cross the C ABI boundary back into the runtime. On v2 the same
	// condition arrives as a plain SrResult. Both are handled in w_get_*.
	float left_mm[3], right_mm[3];
	if (!w_get_predicted_eyes(leiasr, left_mm, right_mm)) {
		return false;
	}
	out_left_eye[0]  = left_mm[0]  / 1000.0f;
	out_left_eye[1]  = left_mm[1]  / 1000.0f;
	out_left_eye[2]  = left_mm[2]  / 1000.0f;
	out_right_eye[0] = right_mm[0] / 1000.0f;
	out_right_eye[1] = right_mm[1] / 1000.0f;
	out_right_eye[2] = right_mm[2] / 1000.0f;
	return true;
}

bool
leiasr_d3d11_predict_eye_positions_at(struct leiasr_d3d11 *leiasr,
                                      uint64_t target_ns,
                                      float out_left_eye[3],
                                      float out_right_eye[3])
{
#if defined(DXR_LEIA_HAS_SR_V2) && defined(DXR_LEIA_HAS_SR_PREDICT_AT)
	if (leiasr == nullptr || !w_ready(leiasr) || leiasr->weaver_v2 == nullptr || leiasr->instance_v2 == nullptr) {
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
		// The target is handed over on srGetTimeUs' clock: refuse unless that
		// is the clock it documents (same gate as the weave's target time).
		if (off || !leia_sr_v2_clock_gate(leiasr->instance_v2, "D3D11")) {
			leiasr->predict_at_state.store(2, std::memory_order_relaxed);
			U_LOG_W("Leia D3D11 eyes-at: not used (%s) - the weaver's own predicted eyes are reported",
			        off ? "DXR_LEIA_SR_PREDICT_AT=0" : "srGetTimeUs is not the documented clock");
			return false;
		}
	}
	uint64_t now_us = 0;
	if (!leia_sr_v2_now_us(leiasr->instance_v2, &now_us, "D3D11", &leiasr->target_warn)) {
		return false;
	}
	const int64_t ahead_us = ((int64_t)target_ns - (int64_t)os_monotonic_get_ns()) / 1000;
	if (ahead_us <= 0 && !leiasr->predict_at_past_logged.exchange(true)) {
		U_LOG_W("Leia D3D11 eyes-at: asked for a time %.2f ms in the PAST - SR answers for 'now' "
		        "(srWeaverPredictEyePositionsAt; logged once)",
		        (double)-ahead_us / 1000.0);
	}
	if (ahead_us > 150000 && !leiasr->predict_at_far_logged.exchange(true)) {
		U_LOG_W("Leia D3D11 eyes-at: asked for %.1f ms ahead - SR stops at 150 ms "
		        "(srWeaverPredictEyePositionsAt; logged once)",
		        (double)ahead_us / 1000.0);
	}
	const uint64_t target_us = (uint64_t)((int64_t)now_us + (ahead_us > 0 ? ahead_us : 0));
	SrPoint3f l{};
	SrPoint3f r{};
	const SrResult res = srWeaverPredictEyePositionsAt(leiasr->weaver_v2, target_us, &l, &r);
	if (st == 0) {
		const bool usable = SR_SUCCEEDED(res);
		leiasr->predict_at_state.store(usable ? 1 : 2, std::memory_order_relaxed);
		if (usable) {
			U_LOG_W("Leia D3D11 eyes-at: srWeaverPredictEyePositionsAt in use - eyes are predicted for "
			        "the time the runtime names (first ask: %.2f ms ahead)",
			        (double)ahead_us / 1000.0);
		} else {
			U_LOG_W("Leia D3D11 eyes-at: srWeaverPredictEyePositionsAt not available on this SR runtime "
			        "(%s, %d) - the weaver's own predicted eyes are reported",
			        leia_sr_v2_result_str(res), (int)res);
		}
	}
	if (!SR_SUCCEEDED(res)) {
		return false;
	}
	out_left_eye[0] = l.x / 1000.0f;
	out_left_eye[1] = l.y / 1000.0f;
	out_left_eye[2] = l.z / 1000.0f;
	out_right_eye[0] = r.x / 1000.0f;
	out_right_eye[1] = r.y / 1000.0f;
	out_right_eye[2] = r.z / 1000.0f;
	return true;
#else
	(void)leiasr;
	(void)target_ns;
	(void)out_left_eye;
	(void)out_right_eye;
	return false;
#endif
}

void
leiasr_d3d11_set_srgb_conversion(struct leiasr_d3d11 *leiasr,
                                 bool read_srgb,
                                 bool write_srgb)
{
	if (leiasr == nullptr || !w_ready(leiasr)) {
		return;
	}

	leiasr->srgb_read = read_srgb;
	leiasr->srgb_write = write_srgb;
	w_set_srgb(leiasr, read_srgb, write_srgb);
}

void
leiasr_d3d11_set_latency_in_frames(struct leiasr_d3d11 *leiasr,
                                   uint64_t latency_frames)
{
	if (leiasr == nullptr || !w_ready(leiasr)) {
		return;
	}

	w_set_latency_in_frames(leiasr, latency_frames);
}

bool
leiasr_d3d11_compose_available(struct leiasr_d3d11 *leiasr)
{
#if defined(DXR_LEIA_HAS_SR_V2) && defined(DXR_LEIA_HAS_SR_COMPOSE)
	if (leiasr == nullptr || leiasr->weaver_v2 == nullptr || !w_ready(leiasr)) {
		return false;
	}
	if (leiasr->compose_weaver != leiasr->weaver_v2) {
		// Probe once per weaver: an SR runtime older than ST-5788 answers
		// SR_ERROR_FUNCTION_UNSUPPORTED, and then the runtime keeps its own
		// post-weave composite (the slot returns false).
		//
		// Prefer 2D_OVER_COVERAGE (= 3): the same compose, plus the weaver
		// writes the filtered coverage into the output alpha, which the alpha
		// gate then uses exactly. An SR runtime that predates it rejects the
		// value with SR_ERROR_VALIDATION_FAILURE; fall back to 2D_OVER, whose
		// output alpha stays 1.0. Numeric on purpose: the pinned headers may
		// predate the enumerator, and the answer is the INSTALLED runtime's.
		const SrWeaverComposeOrder k_order_coverage = static_cast<SrWeaverComposeOrder>(3);
		SrResult r = srWeaverSetComposeOrder(leiasr->weaver_v2, k_order_coverage);
		leiasr->compose_coverage = SR_SUCCEEDED(r);
		if (!leiasr->compose_coverage) {
			r = srWeaverSetComposeOrder(leiasr->weaver_v2, SR_COMPOSE_ORDER_2D_OVER);
		}
		leiasr->compose_weaver = leiasr->weaver_v2;
		leiasr->compose_ok = SR_SUCCEEDED(r);
		U_LOG_W("SR weaver 2D compose: %s%s (srWeaverSetComposeOrder = %s)",
		        leiasr->compose_ok ? "ENABLED - the 2D over-layer is composited and lens-filtered in the weave"
		                           : "UNAVAILABLE - the runtime composites the 2D over-layer post-weave",
		        leiasr->compose_coverage ? ", coverage in output alpha" : "", leia_sr_v2_result_str(r));
	}
	return leiasr->compose_ok;
#else
	(void)leiasr;
	return false;
#endif
}

void
leiasr_d3d11_set_compose_filter_strength(struct leiasr_d3d11 *leiasr, float strength)
{
#if defined(DXR_LEIA_HAS_SR_V2) && defined(DXR_LEIA_HAS_SR_COMPOSE_STRENGTH)
	if (!leiasr_d3d11_compose_available(leiasr)) {
		return; // also re-keys compose_weaver on a recreated weaver (probe above)
	}
	// Normalise: any negative = "the SR runtime's default" (config / compiled 0.6).
	const float want = (strength >= 0.0f && strength <= 1.0f) ? strength : SR_COMPOSE_FILTER_STRENGTH_DEFAULT;
	if (leiasr->compose_strength_weaver != leiasr->weaver_v2) {
		// A new weaver starts at the runtime default; forget what the old one had.
		leiasr->compose_strength_weaver = leiasr->weaver_v2;
		leiasr->compose_strength_valid = false;
	}
	const bool is_default = want < 0.0f;
	if (!leiasr->compose_strength_valid && is_default) {
		return; // a fresh weaver already runs the default — nothing to send
	}
	if (leiasr->compose_strength_valid && leiasr->compose_strength_applied == want) {
		return; // sticky in SR, unchanged
	}
	const SrResult r = srWeaverSetComposeFilterStrength(leiasr->weaver_v2, want);
	if (SR_SUCCEEDED(r)) {
		leiasr->compose_strength_applied = want;
		leiasr->compose_strength_valid = true;
		U_LOG_W("SR weaver 2D compose: filter strength %s%.2f (XR_DXR_weave v15)",
		        is_default ? "runtime default (" : "", is_default ? -1.0 : (double)want);
	} else if (!leiasr->compose_strength_unsupported_logged) {
		// FUNCTION_UNSUPPORTED on an SR runtime that predates ST-5799: its own
		// default applies, which is correct. Logged once.
		leiasr->compose_strength_unsupported_logged = true;
		leiasr->compose_strength_applied = want;
		leiasr->compose_strength_valid = true;
		U_LOG_W("srWeaverSetComposeFilterStrength(%.2f): %s - the SR runtime's default strength applies (logged once)",
		        (double)want, leia_sr_v2_result_str(r));
	}
#else
	(void)leiasr;
	(void)strength;
#endif
}

bool
leiasr_d3d11_compose_writes_coverage(struct leiasr_d3d11 *leiasr)
{
#if defined(DXR_LEIA_HAS_SR_V2) && defined(DXR_LEIA_HAS_SR_COMPOSE)
	return leiasr_d3d11_compose_available(leiasr) && leiasr->compose_coverage;
#else
	(void)leiasr;
	return false;
#endif
}

/*
 * ST-5875 colour encoding (srWeaverSetColorEncoding).
 *
 * It is not called through the static loader's trampoline, because an SDK
 * drop older than sr-sdk-v2-1.39.0.x has no slot for it (the pinned 1.39.0.2950
 * SDK declares it). Instead it is resolved at run time from the SR runtime's
 * own dispatch table:
 * the runtime the loader already loaded (LeiaSR_runtime.dll) exports the
 * bootstrap srGetDispatchTable(table, size), which fills min(size, its table)
 * and zeroes the rest. The table is append-only and frozen for SR API major 1
 * (sr_loader.h), and srWeaverSetColorEncoding sits at Windows slot 109 -- the
 * first slot past the 1.38 SDK's 109-entry table. A runtime that predates it
 * leaves the slot NULL. When the SDK in use declares the function, the
 * static_asserts below hold the local slot and values to it, so a drift fails
 * the build instead of mis-dispatching on a panel.
 */
#ifdef DXR_LEIA_HAS_SR_V2
namespace {

constexpr size_t k_sr_slot_weaver_set_color_encoding = 109; // Windows (DX11/DX12 slots present)
constexpr size_t k_sr_dispatch_probe_slots = 160;           // > any table; the runtime zero-fills the tail

#ifdef DXR_LEIA_SDK_HAS_SR_COLOR_ENCODING
static_assert(offsetof(SrDispatchTable, pfnWeaverSetColorEncoding) ==
                  k_sr_slot_weaver_set_color_encoding * sizeof(void *),
              "srWeaverSetColorEncoding moved in the SR dispatch table");
static_assert(sizeof(SrDispatchTable) <= k_sr_dispatch_probe_slots * sizeof(void *), "SR dispatch table grew");
static_assert((int)SR_COLOR_ENCODING_AUTO == LEIASR_COLOR_ENCODING_AUTO &&
                  (int)SR_COLOR_ENCODING_SRGB == LEIASR_COLOR_ENCODING_SRGB &&
                  (int)SR_COLOR_ENCODING_LINEAR == LEIASR_COLOR_ENCODING_LINEAR &&
                  (int)SR_COLOR_ENCODING_PQ == LEIASR_COLOR_ENCODING_PQ,
              "SrColorEncoding values moved");
#endif

typedef SrResult(SR_CALL *PFN_leia_srGetDispatchTable)(void *pTable, size_t tableSizeBytes);
typedef SrResult(SR_CALL *PFN_leia_srWeaverSetColorEncoding)(SrWeaver weaver, int32_t input, int32_t output);

//! 0 = not resolved yet, 1 = resolved (s_set_color_encoding valid), -1 = unavailable for the process.
std::atomic<int> s_color_enc_state{0};
std::atomic<PFN_leia_srWeaverSetColorEncoding> s_set_color_encoding{nullptr};
std::mutex s_color_enc_mtx;

PFN_leia_srWeaverSetColorEncoding
color_encoding_fn(void)
{
	const int st = s_color_enc_state.load(std::memory_order_acquire);
	if (st != 0) {
		return st > 0 ? s_set_color_encoding.load(std::memory_order_relaxed) : nullptr;
	}
	std::lock_guard<std::mutex> lock(s_color_enc_mtx);
	if (s_color_enc_state.load(std::memory_order_relaxed) != 0) {
		return s_set_color_encoding.load(std::memory_order_relaxed);
	}
	if (leia_sr_api_selected() != LEIA_SR_API_V2) {
		s_color_enc_state.store(-1, std::memory_order_release);
		return nullptr; // the v1 C++ weaver has no such control
	}
	// The SR loader loaded the runtime when it selected v2 (srCreateInstance).
	// Not loaded (yet) = ask again later, nothing cached.
	HMODULE rt = GetModuleHandleW(L"LeiaSR_runtime.dll");
	if (rt == nullptr) {
		return nullptr;
	}
	void *get_table_sym = reinterpret_cast<void *>(GetProcAddress(rt, "srGetDispatchTable"));
	const auto get_table = reinterpret_cast<PFN_leia_srGetDispatchTable>(get_table_sym);
	void *table[k_sr_dispatch_probe_slots] = {};
	SrResult r = SR_ERROR_RUNTIME_UNAVAILABLE;
	if (get_table != nullptr) {
		r = get_table(table, sizeof(table));
	}
	PFN_leia_srWeaverSetColorEncoding fn = nullptr;
	if (SR_SUCCEEDED(r)) {
		fn = reinterpret_cast<PFN_leia_srWeaverSetColorEncoding>(table[k_sr_slot_weaver_set_color_encoding]);
	}
	s_set_color_encoding.store(fn, std::memory_order_relaxed);
	s_color_enc_state.store(fn != nullptr ? 1 : -1, std::memory_order_release);
	U_LOG_W("SR weaver colour encoding (srWeaverSetColorEncoding, dispatch slot %u): %s",
	        (unsigned)k_sr_slot_weaver_set_color_encoding,
	        fn != nullptr ? "AVAILABLE - PQ (HDR10) atlases can be woven in linear light"
	        : get_table == nullptr ? "UNAVAILABLE (SR runtime exports no dispatch table)"
	                               : "UNAVAILABLE (the installed SR runtime predates it)");
	return fn;
}

} // namespace
#endif // DXR_LEIA_HAS_SR_V2

const char *
leiasr_color_encoding_str(enum leiasr_color_encoding e)
{
	switch (e) {
	case LEIASR_COLOR_ENCODING_AUTO: return "AUTO";
	case LEIASR_COLOR_ENCODING_SRGB: return "SRGB";
	case LEIASR_COLOR_ENCODING_LINEAR: return "LINEAR";
	case LEIASR_COLOR_ENCODING_PQ: return "PQ";
	default: return "?";
	}
}

bool
leiasr_d3d11_color_encoding_available(struct leiasr_d3d11 *leiasr)
{
#ifdef DXR_LEIA_HAS_SR_V2
	if (leiasr == nullptr) {
		return false;
	}
	if (w_ready(leiasr) && leiasr->weaver_v2 == nullptr) {
		return false; // a v1 weaver
	}
	return color_encoding_fn() != nullptr;
#else
	(void)leiasr;
	return false;
#endif
}

bool
leiasr_d3d11_set_color_encoding(struct leiasr_d3d11 *leiasr,
                                enum leiasr_color_encoding input,
                                enum leiasr_color_encoding output)
{
#ifdef DXR_LEIA_HAS_SR_V2
	if (leiasr == nullptr || !w_ready(leiasr) || leiasr->weaver_v2 == nullptr) {
		return false;
	}
	if (leiasr->color_enc_weaver != leiasr->weaver_v2) {
		// A new weaver (#144 recreate, #158 reconnect) starts at the SR default.
		leiasr->color_enc_weaver = leiasr->weaver_v2;
		leiasr->color_enc_in = LEIASR_COLOR_ENCODING_AUTO;
		leiasr->color_enc_out = LEIASR_COLOR_ENCODING_AUTO;
	}
	if (leiasr->color_enc_in == (int32_t)input && leiasr->color_enc_out == (int32_t)output) {
		return true; // sticky in SR, unchanged
	}
	const PFN_leia_srWeaverSetColorEncoding fn = color_encoding_fn();
	if (fn == nullptr) {
		return false;
	}
	const SrResult r = fn(leiasr->weaver_v2, (int32_t)input, (int32_t)output);
	if (SR_SUCCEEDED(r)) {
		leiasr->color_enc_in = (int32_t)input;
		leiasr->color_enc_out = (int32_t)output;
		return true;
	}
	// FUNCTION_UNSUPPORTED / RUNTIME_UNAVAILABLE: the runtime predates it.
	// FEATURE_NOT_SUPPORTED: this backend cannot honour it. Either way it will
	// not start working mid-process: disable it, once.
	if (r == SR_ERROR_FUNCTION_UNSUPPORTED || r == SR_ERROR_RUNTIME_UNAVAILABLE ||
	    r == SR_ERROR_FEATURE_NOT_SUPPORTED) {
		s_color_enc_state.store(-1, std::memory_order_release);
	}
	const bool disabled = s_color_enc_state.load(std::memory_order_relaxed) < 0;
	U_LOG_W("srWeaverSetColorEncoding(%s, %s): %s%s", leiasr_color_encoding_str(input),
	        leiasr_color_encoding_str(output), leia_sr_v2_result_str(r),
	        disabled ? " - colour-encoding control disabled for this process" : "");
	return false;
#else
	(void)leiasr;
	(void)input;
	(void)output;
	return false;
#endif
}

bool
leiasr_d3d11_set_compose_layer(struct leiasr_d3d11 *leiasr, void *layer_srv, bool layer_unchanged)
{
#if defined(DXR_LEIA_HAS_SR_V2) && defined(DXR_LEIA_HAS_SR_COMPOSE)
	if (!leiasr_d3d11_compose_available(leiasr)) {
		return false;
	}
#ifdef DXR_LEIA_HAS_SR_COMPOSE_UNCHANGED
	// XR_DXR_weave v14: reuse the cached prefilter on a static layer. Per weave
	// (the SR default is false), so it is sent every frame, true or false. An
	// SR runtime older than slot 94 answers FUNCTION_UNSUPPORTED: it re-filters
	// every frame, which is correct, so the answer is only logged once.
	if (layer_srv != nullptr) {
		const SrResult ur = srWeaverSetComposeLayerUnchanged(leiasr->weaver_v2, layer_unchanged ? SR_TRUE : SR_FALSE);
		static bool s_unsupported_logged = false;
		if (!SR_SUCCEEDED(ur) && !s_unsupported_logged) {
			s_unsupported_logged = true;
			U_LOG_W("srWeaverSetComposeLayerUnchanged: %s - the weaver re-filters the 2D layer every frame "
			        "(logged once)",
			        leia_sr_v2_result_str(ur));
		}
	}
#else
	(void)layer_unchanged;
#endif
	// The weaver AddRefs the view and drops it after the NEXT weave, so a
	// frame that passes NULL (or never calls) weaves with no layer.
	const SrResult r = srWeaverSetComposeInputsDX11(leiasr->weaver_v2,
	                                                static_cast<ID3D11ShaderResourceView *>(layer_srv), nullptr);
	if (!SR_SUCCEEDED(r)) {
		static uint32_t s_failed_logged = 0;
		if (s_failed_logged < 4) {
			s_failed_logged++;
			U_LOG_E("srWeaverSetComposeInputsDX11 failed: %s - runtime falls back to its post-weave composite",
			        leia_sr_v2_result_str(r));
		}
		return false;
	}
	return layer_srv != nullptr;
#else
	(void)leiasr;
	(void)layer_srv;
	(void)layer_unchanged;
	return false;
#endif
}

bool
leiasr_d3d11_is_ready(struct leiasr_d3d11 *leiasr)
{
	if (leiasr == nullptr) {
		return false;
	}

	return w_ready(leiasr);
}

bool
leiasr_d3d11_get_display_dimensions(struct leiasr_d3d11 *leiasr, struct leiasr_display_dimensions *out_dims)
{
	if (leiasr == nullptr || out_dims == nullptr) {
		if (out_dims != nullptr) {
			out_dims->valid = false;
		}
		return false;
	}

	// #144: w_ready also gates "async create pending" — the dims fields are
	// written by the worker and only safe to read after the READY publish.
	if (!w_ready(leiasr) || !leiasr->display_dims_valid) {
		out_dims->valid = false;
		return false;
	}

	out_dims->width_m = leiasr->display_width_m;
	out_dims->height_m = leiasr->display_height_m;
	out_dims->valid = true;

	return true;
}

bool
leiasr_d3d11_get_display_pixel_info(struct leiasr_d3d11 *leiasr,
                                     uint32_t *out_display_pixel_width,
                                     uint32_t *out_display_pixel_height,
                                     int32_t *out_display_screen_left,
                                     int32_t *out_display_screen_top,
                                     float *out_display_width_m,
                                     float *out_display_height_m)
{
	if (leiasr == nullptr || !w_ready(leiasr) || out_display_pixel_width == nullptr ||
	    out_display_pixel_height == nullptr || out_display_screen_left == nullptr ||
	    out_display_screen_top == nullptr || out_display_width_m == nullptr ||
	    out_display_height_m == nullptr) {
		return false;
	}

	if (!leiasr->display_pixel_dims_valid || !leiasr->display_dims_valid) {
		return false;
	}

	// runtime #2311: a per-screen weaver reports its binding's origin. The SR
	// location is a snapshot from create, and one taken inside a Windows
	// display transient stays wrong for the weaver's whole life.
	int32_t left = 0;
	int32_t top = 0;
	if (leia_win_screen_origin_pick(&leiasr->bind_origin, leiasr->display_screen_left, leiasr->display_screen_top,
	                                &left, &top) &&
	    !leiasr->bind_origin_logged.exchange(true, std::memory_order_relaxed)) {
		U_LOG_W("SR D3D11 per-screen weaver: SR placed the panel at (%d, %d) when this weaver was created, the "
		        "runtime bound it to the screen at (%d, %d) — reporting the binding's origin (window metrics)",
		        (int)leiasr->display_screen_left, (int)leiasr->display_screen_top, (int)left, (int)top);
	}

	*out_display_pixel_width = leiasr->display_pixel_width;
	*out_display_pixel_height = leiasr->display_pixel_height;
	*out_display_screen_left = left;
	*out_display_screen_top = top;
	*out_display_width_m = leiasr->display_width_m;
	*out_display_height_m = leiasr->display_height_m;

	return true;
}

bool
leiasr_d3d11_get_recommended_view_dimensions(struct leiasr_d3d11 *leiasr,
                                              uint32_t *out_width,
                                              uint32_t *out_height)
{
	if (leiasr == nullptr || !w_ready(leiasr) || out_width == nullptr || out_height == nullptr) {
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
leiasr_query_recommended_view_dimensions(double max_time,
                                          uint32_t *out_width,
                                          uint32_t *out_height,
                                          float *out_refresh_rate_hz,
                                          uint32_t *out_native_width,
                                          uint32_t *out_native_height)
{
	if (out_width == nullptr || out_height == nullptr) {
		return false;
	}

	// Readiness gate (leia_sr_ready.h): no SR context at all while the platform
	// has not identified a panel — a context created now would only ever see
	// the SDK's "default display", and this function used to spin on it for the
	// whole max_time, once per caller. Cheap: one file-mapping open.
	if (!leiasr_display_identified()) {
		static bool logged = false;
		if (!logged) {
			logged = true;
			U_LOG_W("SR query: panel not identified by the SR platform yet — dimension query declined "
			        "(will be retried once identified)");
		}
		return false;
	}
	max_time = leiasr_ready_clamp(max_time);

	const double start_time = (double)GetTickCount64() / 1000.0;

	// extern "C" boundary: NOTHING may escape. The SDK throws
	// ServerNotAvailableException while starting up, but also plain
	// std::runtime_error as routine control flow — the old catch of only the
	// former let the latter unwind through the C runtime.
	SR::SRContext *context = nullptr;
	bool success = false;
	try {
		// Create temporary SR context
		while (context == nullptr) {
			try {
				context = leia_sr_serialized([&] { return SR::SRContext::create(); });
				break;
			} catch (...) {
				context = nullptr;
			}

			U_LOG_D("Waiting for SR context (dimension query)...");
			Sleep(100);

			double cur_time = (double)GetTickCount64() / 1000.0;
			if ((cur_time - start_time) > max_time) {
				break;
			}
		}

		if (context == nullptr) {
			U_LOG_E("Failed to create SR context for dimension query within %.1f seconds", max_time);
			return false;
		}

		// Get display manager and query dimensions. A FRESH handle each
		// call, on purpose: the SDK caches the IDisplay* per handle, so one
		// created before identification stays "default" forever.
		SR::IDisplayManager *displayManager = SR::GetDisplayManagerInstance(*context);
		if (displayManager != nullptr) {
			// Wait for display to be ready
			while (!success) {
				SR::IDisplay *display = displayManager->getPrimaryActiveSRDisplay();
				if (display != nullptr && display->isValid()) {
					SR_recti display_location = display->getLocation();
					int64_t native_width = display_location.right - display_location.left;
					int64_t native_height = display_location.bottom - display_location.top;
					if ((native_width != 0) && (native_height != 0)) {
						*out_width = display->getRecommendedViewsTextureWidth();
						*out_height = display->getRecommendedViewsTextureHeight();
						success = (*out_width > 0 && *out_height > 0);
						if (success) {
							U_LOG_I("SR query: recommended view dimensions %ux%u per eye",
							        *out_width, *out_height);

							// Return native display dimensions if requested
							if (out_native_width != nullptr) {
								*out_native_width = static_cast<uint32_t>(native_width);
							}
							if (out_native_height != nullptr) {
								*out_native_height = static_cast<uint32_t>(native_height);
							}
							U_LOG_I("SR query: native display dimensions %ux%u",
							        (uint32_t)native_width, (uint32_t)native_height);

							// Query monitor refresh rate via Win32
							if (out_refresh_rate_hz != nullptr) {
								DEVMODEW dm = {};
								dm.dmSize = sizeof(dm);
								if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) &&
								    dm.dmDisplayFrequency > 1) {
									*out_refresh_rate_hz = (float)dm.dmDisplayFrequency;
									U_LOG_I("SR query: display refresh rate %.0f Hz",
									        *out_refresh_rate_hz);
								} else {
									*out_refresh_rate_hz = 60.0f;
									U_LOG_W("Could not query display refresh rate, defaulting to 60 Hz");
								}
							}
						}
						break;
					}
				}

				Sleep(100);

				double cur_time = (double)GetTickCount64() / 1000.0;
				if ((cur_time - start_time) > max_time) {
					break;
				}
			}
		}
	} catch (...) {
		U_LOG_E("Exception querying SR display dimensions");
		success = false;
	}

	// Clean up temporary context
	if (context != nullptr) {
		try {
			leia_sr_serialized([&] { return SR::SRContext::deleteSRContext(context); });
		} catch (...) {
		}
	}

	if (!success) {
		U_LOG_E("Failed to query SR recommended dimensions within %.1f seconds", max_time);
	}

	return success;
}

// Cached display dimensions for static queries
static float g_cached_display_width_m = 0.0f;
static float g_cached_display_height_m = 0.0f;
static float g_cached_nominal_x_m = 0.0f;
static float g_cached_nominal_y_m = 0.0f;
static float g_cached_nominal_z_m = 0.5f;
static bool g_display_dims_cached = false;

bool
leiasr_static_get_predicted_eye_positions(float out_left_eye[3],
                                          float out_right_eye[3])
{
	if (out_left_eye == nullptr || out_right_eye == nullptr) {
		return false;
	}

	// Eye position prediction requires an active weaver instance because:
	// 1. The weaver owns the LookaroundFilter that provides prediction
	// 2. Prediction is tuned to each application's update rate
	// Without a weaver, we cannot provide accurate predicted eye positions.
	// Callers should use leiasr_d3d11_get_predicted_eye_positions() with
	// their per-session weaver instance instead.

	// Return default center position for graceful fallback
	// This allows apps to start rendering before eye tracking is ready
	out_left_eye[0] = -0.032f;  // -32mm left of center
	out_left_eye[1] = 0.0f;
	out_left_eye[2] = 0.6f;     // 600mm from display

	out_right_eye[0] = 0.032f;  // +32mm right of center
	out_right_eye[1] = 0.0f;
	out_right_eye[2] = 0.6f;    // 600mm from display

	// Return false to indicate these are fallback values, not tracked
	return false;
}

bool
leiasr_static_get_display_dimensions(struct leiasr_display_dimensions *out_dims)
{
	if (out_dims == nullptr) {
		return false;
	}

	// Return cached values if available
	if (g_display_dims_cached) {
		out_dims->width_m = g_cached_display_width_m;
		out_dims->height_m = g_cached_display_height_m;
		out_dims->nominal_x_m = g_cached_nominal_x_m;
		out_dims->nominal_y_m = g_cached_nominal_y_m;
		out_dims->nominal_z_m = g_cached_nominal_z_m;
		out_dims->valid = true;
		return true;
	}

	// Readiness gate (leia_sr_ready.h): never read — and above all never
	// CACHE — the SDK's "default display" placeholders. The cache below is
	// only ever filled from an identified panel.
	if (!leiasr_display_identified()) {
		return false;
	}

	// Need to query from SR SDK
	// Create temporary context
	SR::SRContext *context = nullptr;

	try {
		context = leia_sr_serialized([&] { return SR::SRContext::create(); });
	} catch (...) {
		return false;
	}

	if (context == nullptr) {
		return false;
	}

	bool success = false;
	try {
		SR::IDisplayManager *displayManager = SR::GetDisplayManagerInstance(*context);
		if (displayManager != nullptr) {
			SR::IDisplay *display = displayManager->getPrimaryActiveSRDisplay();
			if (display != nullptr && display->isValid()) {
				// Get physical dimensions using SR SDK's physical size API
				// Returns centimeters, convert to meters
				float raw_width_cm = display->getPhysicalSizeWidth();
				float raw_height_cm = display->getPhysicalSizeHeight();

				if (raw_width_cm > 0.0f && raw_height_cm > 0.0f) {
					g_cached_display_width_m = raw_width_cm / 100.0f;
					g_cached_display_height_m = raw_height_cm / 100.0f;

					// Query nominal viewing position from SR SDK (returns mm)
					float nom_x_mm = 0.0f, nom_y_mm = 0.0f, nom_z_mm = 0.0f;
					try {
						display->getDefaultViewingPosition(nom_x_mm, nom_y_mm, nom_z_mm);
						g_cached_nominal_x_m = nom_x_mm / 1000.0f;
						g_cached_nominal_y_m = nom_y_mm / 1000.0f;
						g_cached_nominal_z_m = nom_z_mm / 1000.0f;
						U_LOG_W("SR nominal viewing position: (%.1f, %.1f, %.1f) mm = (%.4f, %.4f, %.4f) m",
						        nom_x_mm, nom_y_mm, nom_z_mm,
						        g_cached_nominal_x_m, g_cached_nominal_y_m, g_cached_nominal_z_m);
					} catch (...) {
						g_cached_nominal_x_m = 0.0f;
						g_cached_nominal_y_m = 0.0f;
						g_cached_nominal_z_m = 0.5f;
						U_LOG_W("SR getDefaultViewingPosition failed, using fallback (0, 0, 0.5) m");
					}

					g_display_dims_cached = true;

					out_dims->width_m = g_cached_display_width_m;
					out_dims->height_m = g_cached_display_height_m;
					out_dims->nominal_x_m = g_cached_nominal_x_m;
					out_dims->nominal_y_m = g_cached_nominal_y_m;
					out_dims->nominal_z_m = g_cached_nominal_z_m;
					out_dims->valid = true;
					success = true;

					U_LOG_W("Static display dimensions: %.2fcm x %.2fcm = %.4fm x %.4fm",
					        raw_width_cm, raw_height_cm,
					        g_cached_display_width_m, g_cached_display_height_m);
				}
			}
		}
	} catch (...) {
		U_LOG_E("Exception querying static display dimensions");
	}

	// Clean up temporary context
	if (context != nullptr) {
		try {
			leia_sr_serialized([&] { return SR::SRContext::deleteSRContext(context); });
		} catch (...) {
		}
	}

	return success;
}

void
leiasr_d3d11_set_async_lens(struct leiasr_d3d11 *leiasr, bool enabled)
{
	if (leiasr == nullptr) {
		return;
	}

	// Set once, at DP create, before any frame can call request_display_mode
	// — so a plain store is enough; no reader can be in flight yet.
	leiasr->async_lens = enabled;
}

bool
leiasr_d3d11_request_display_mode(struct leiasr_d3d11 *leiasr, bool enable_3d)
{
	if (leiasr == nullptr) {
		return false;
	}

	// #158: sticky record of what the runtime last asked for, so an in-place
	// reconnect can re-assert it on the freshly created lens. Distinct from
	// pending_lens_wish, which is consumed at publish and empty thereafter.
	leiasr->last_lens_wish.store(enable_3d ? 1 : 0, std::memory_order_release);

	// #144: weaver still creating — record the wish; the worker applies it at
	// publish. Re-check afterwards: if creation completed between the store
	// and the worker's own wish-consume, apply it ourselves (the exchange
	// makes application happen exactly once). This is a *request* API —
	// acceptance, not physical completion — so returning true is honest.
	if (leiasr->async_state.load(std::memory_order_acquire) == LEIASR_ASYNC_PENDING) {
		leiasr->pending_lens_wish.store(enable_3d ? 1 : 0, std::memory_order_release);
		if (leiasr->async_state.load(std::memory_order_acquire) == LEIASR_ASYNC_READY) {
			int wish = leiasr->pending_lens_wish.exchange(-1, std::memory_order_acq_rel);
			if (wish >= 0 && lens_present(leiasr)) {
				try {
					(void)lens_set(leiasr, wish == 1); // #541: gated like every lens call
				} catch (...) {
				}
			}
		} else {
			U_LOG_W("SR D3D11 display mode wish (%s) recorded — weaver still creating",
			        enable_3d ? "3D" : "2D");
		}
		return true;
	}

	if (!leiasr->async_lens) {
		if (!lens_present(leiasr)) {
			return false;
		}

		try {
			LARGE_INTEGER t0 = {}, t1 = {}, freq = {};
			QueryPerformanceFrequency(&freq);
			QueryPerformanceCounter(&t0);
			// #541: on the caller's thread, so this is the path most exposed to
			// a #158 rebuild — a teardown that started after our READY check.
			// The gate makes that a no-op (re-requested at the rebuild's publish,
			// which is still "accepted" for a request API) instead of a call
			// into a destroyed instance.
			const leia::lens_gate_result res = lens_set(leiasr, enable_3d);
			if (res == leia::lens_gate_result::deferred) {
				return true;
			}
			if (res == leia::lens_gate_result::failed) {
				U_LOG_E("Failed to switch SR D3D11 display mode to %s", enable_3d ? "3D" : "2D");
				return false;
			}
			QueryPerformanceCounter(&t1);
			const double ms = freq.QuadPart > 0
			                      ? (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart
			                      : 0.0;
			// The caller's thread paid for this call — say how much (#215).
			U_LOG_W("SR D3D11 display mode switched to %s (sync lens, SR call %.1f ms)",
			        enable_3d ? "3D" : "2D", ms);
			return true;
		} catch (...) {
			U_LOG_E("Failed to switch SR D3D11 display mode to %s", enable_3d ? "3D" : "2D");
			return false;
		}
	}

	// #215: the SR call is a round trip to the service process and the runtime
	// gets here from the compositor frame path under its own mutex. Post the
	// wish and let a short-lived worker make the call.
	if (!lens_present(leiasr)) {
		return false;
	}

	if (!lens_post(leiasr, enable_3d ? 1 : 0)) {
		return false;
	}

	U_LOG_W("SR D3D11 display mode wish (%s) queued — async lens worker (#215)",
	        enable_3d ? "3D" : "2D");
	return true; // a request API — acceptance, not physical completion
}

bool
leiasr_d3d11_supports_display_mode_switch(struct leiasr_d3d11 *leiasr)
{
	if (leiasr == nullptr || !w_ready(leiasr)) {
		return false;
	}

	return lens_present(leiasr);
}

bool
leiasr_d3d11_get_hardware_3d_state(struct leiasr_d3d11 *leiasr, bool *out_is_3d)
{
	if (leiasr == nullptr || !w_ready(leiasr) || !lens_present(leiasr) || out_is_3d == nullptr) {
		return false;
	}

	// #541: through the gate, so a read that passed w_ready() just before a
	// #158 reconnect armed cannot reach the instance once the teardown has begun.
	// Non-blocking: while a lens switch holds the gate (one SR round trip) this
	// answers "unknown" (false), which every runtime caller already treats as
	// "no verdict this time" rather than stalling its frame behind the switch.
	return lens_query_3d(leiasr, out_is_3d);
}

uint32_t
leiasr_d3d11_poll_backend_state(struct leiasr_d3d11 *leiasr)
{
	if (leiasr == nullptr) {
		return LEIA_SR_BACKEND_OK;
	}

	// A create or a reconnect is already in flight. Every public entry point
	// degrades through w_ready() while that is true, so there is nothing to
	// detect here and nothing to trigger.
	if (leiasr->async_state.load(std::memory_order_acquire) != LEIASR_ASYNC_READY) {
		leiasr->last_backend_state.store(LEIA_SR_BACKEND_DEGRADED, std::memory_order_relaxed);
		return LEIA_SR_BACKEND_DEGRADED;
	}

	// One source for the whole poll: the SDK-reported platform id when this arm
	// has a v2 instance and the SDK is new enough, the SCM probe otherwise
	// (leia_sr_liveness.h).
	void *const v2 = v2_instance_of(leiasr);
	const uint64_t gen = leia_sr_liveness_platform_generation_ex(v2);

	/*
	 * #169: the client/platform version verdict is taken HERE, ahead of the
	 * "platform down" and "generation changed" early-returns below.
	 *
	 * In #162 it sat AFTER them, which made it unreachable on the only path it
	 * describes: an upgrade takes the platform down (gen == 0) and brings it
	 * back under a new identity (generation changed), so one of those two
	 * always returned first and the log said nothing at all about the upgrade.
	 * Computing it up here is purely so it can be LOGGED where it happens.
	 *
	 * TELEMETRY ONLY — it deliberately does not change the verdict, and must
	 * not start to. The skew across an upgrade is TRANSIENT and heals through
	 * exactly the in-place reconnect below: two real 1491 -> 1494 upgrades under
	 * a live service reconnected successfully (10.4 s and 33.3 s) and left the
	 * same process running with the NEW SR images mapped. The #169 crash that
	 * first prompted a gate here was a race against the installer's
	 * file-replacement window (vendor-confirmed) — a partially swapped DLL set,
	 * not a durable skew — and the create-retry loop this reconnect already runs
	 * (5 s between attempts) is the correct mitigation: the retry succeeded
	 * there too. Blocking would forbid a mechanism that demonstrably works.
	 */
	if (!leia_sr_liveness_client_matches_platform()) {
		if (!leiasr->warned_client_skew.exchange(true, std::memory_order_relaxed)) {
			U_LOG_W("SR platform was upgraded while this process was running — the mapped SR "
			        "client DLLs no longer match the installed set. This is expected to clear "
			        "once the weaver is rebuilt; if tracking does not come back after that, "
			        "restart the DisplayXR service.");
		}
	} else {
		leiasr->warned_client_skew.store(false, std::memory_order_relaxed);
	}

	if (gen == 0) {
		// SR platform is down. Deliberately do NOT tear the weaver down: it
		// keeps weaving on the last known eye positions, which is a far
		// better picture than the flat blit a teardown would drop us to —
		// and when the service comes back the generation check below fires
		// and rebuilds. Nothing is lost by waiting.
		if (!leiasr->warned_platform_down.exchange(true, std::memory_order_relaxed)) {
			U_LOG_W("SR platform is DOWN — weaving untracked; will reconnect when it returns");
		}
		leiasr->last_backend_state.store(LEIA_SR_BACKEND_DEGRADED, std::memory_order_relaxed);
		return LEIA_SR_BACKEND_DEGRADED;
	}
	leiasr->warned_platform_down.store(false, std::memory_order_relaxed);

	// The SDK's own LIVENESS signal, and a strictly independent detector from
	// the identity comparison below — the vendor expects both to be wired. It
	// catches two cases identity cannot: a platform that crashed while its last
	// published id still lingers, and any machine where no token was readable at
	// create time (which switches the comparison below off entirely). A no-op
	// unless the SDK is new enough (DXR_LEIA_HAS_SR_CONNECTION_STATE).
	//
	// TODO(#158 follow-up): SR_ERROR_PLATFORM_DISCONNECTED can also come back
	// from the per-frame w_get_predicted_eyes() path. Deliberately NOT wired
	// there in this change — this 1 Hz poll already covers the case, and the hot
	// path stays untouched.
	if (leia_sr_liveness_connection_is_dead(v2)) {
		arm_reconnect(leiasr, "SR platform connection reported DEAD by the SDK");
		leiasr->last_backend_state.store(LEIA_SR_BACKEND_DEGRADED, std::memory_order_relaxed);
		return LEIA_SR_BACKEND_DEGRADED;
	}

	// platform_generation == 0 means we never managed to read a token at
	// create time (no SDK id and the SCM unreachable). Detection is simply off
	// in that case — treating "unknown then known" as a restart would rebuild
	// the weaver for no reason on every such machine.
	if (leiasr->platform_generation != 0 && gen != leiasr->platform_generation) {
		char reason[192];
		snprintf(reason, sizeof(reason), "SR platform restarted (generation %llu → %llu)",
		         (unsigned long long)leiasr->platform_generation, (unsigned long long)gen);
		arm_reconnect(leiasr, reason);
		leiasr->last_backend_state.store(LEIA_SR_BACKEND_DEGRADED, std::memory_order_relaxed);
		return LEIA_SR_BACKEND_DEGRADED;
	}

	// The skew check that used to sit here is now taken up front, right after
	// the generation read — see the #169 block above. It logs; it never
	// changes the state reported from here.

	leiasr->last_backend_state.store(LEIA_SR_BACKEND_OK, std::memory_order_relaxed);
	return LEIA_SR_BACKEND_OK;
}

bool
leiasr_d3d11_wait_ready(struct leiasr_d3d11 *leiasr, uint32_t timeout_ms)
{
	if (leiasr == nullptr) {
		return false;
	}
	// #567: wait only on the first query, and only while the create has not failed
	// yet. The service's weave path re-asks on every submit until it gets an answer,
	// so a wait here on a weaver stuck in its retry loop cost every frame 10 s.
	const bool waited_before = leiasr->caps_waited.exchange(true, std::memory_order_acq_rel);
	const uint64_t deadline = GetTickCount64() + timeout_ms;
	while (leiasr->async_state.load(std::memory_order_acquire) == LEIASR_ASYNC_PENDING) {
		const uint32_t failures = leiasr->create_failures.load(std::memory_order_acquire);
		if (!leiasr_caps_query_may_wait(waited_before, failures)) {
			if (!waited_before) {
				// Once per weaver: the first query found the create already retrying.
				U_LOG_W("Leia D3D11 weaver: still being created (%u failed attempt(s)) — capability query "
				        "answers 'not ready' without waiting (#567)",
				        failures);
			}
			return false;
		}
		if (GetTickCount64() >= deadline) {
			return false;
		}
		Sleep(20);
	}
	return w_ready(leiasr);
}

} // extern "C"

void
leiasr_d3d11_set_tracking_loss_mode(struct leiasr_d3d11 *leiasr, uint32_t mode)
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

void
leiasr_d3d11_set_keep_tracking(struct leiasr_d3d11 *leiasr, bool keep)
{
#ifdef DXR_LEIA_HAS_SR_V2
	if (leiasr != nullptr) {
		// Stored only: the next presence read applies it to the current weaver.
		leiasr->keep_tracking.wanted.store(keep, std::memory_order_release);
	}
#else
	(void)leiasr;
	(void)keep;
#endif
}
