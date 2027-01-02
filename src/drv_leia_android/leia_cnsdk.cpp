// Copyright 2025, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  CNSDK wrapper implementation — isolates CNSDK headers
 *         from the rest of the compositor.
 * @author David Fattal
 * @ingroup drv_leia
 */

#include "leia_cnsdk.h"
#include "leia_listener_fresh.h"
#include "leia_noface_hold.h"
#include "leia_roll_frame.h"
#include "leia_scam_separate.h"
#include "leia_stereo_camera_android.h"
#include "leia_stereo_camera_android_calib.h"
#include "leia_stereo_camera_android_user_calib.h"
#include "leia_viewing_distance.h"

#include "util/u_logging.h"
#include "os/os_time.h"

// CNSDK 0.10.x headers (relocated from leia/sdk/ → leia/core/ vs 0.7.28).
#include <leia/core/core.h>
#include <leia/core/experimental.h>
#include <leia/core/faceTracking.h>
// #206: we use `leia_interlacer_set_predicted_scanout_ns` and its _VERSION
// guard from here. interlacer.vulkan.h does include it transitively, so this is
// include-what-you-use rather than a fix — the feature guard resolves either
// way (verified by preprocessing without it).
#include <leia/core/interlacer.h>
#include <leia/core/interlacer.vulkan.h>
#include <leia/core/library.h>
#include <leia/core/deviceConfig.h>
#include <leia/core/sharedCameraSink.h>
#include <leia/headTracking/common/types.h>
#include <leia/common/version.h>

/*
 * LeiaInc/CNSDK 0.10.77 — `leia_interlacer_vulkan_initialize_with_queue`: a
 * plain LOADER entry point (vtable `INTRODUCED_IN 0.10.77`), not an
 * experimental one, so the leia_get_experimental_api-by-name pattern used for
 * get_last_weave_result / set_overlay_2d does not apply.
 *
 * It is consumed through a WEAK reference instead, declared here on every
 * header version (a redeclaration that only adds `weak` is legal against a
 * >= 0.10.77 header that already declares it):
 *   - built against the 0.10.75 pin, the import is weak-undefined, so the
 *     plug-in still links and loads; bionic binds it at dlopen if the
 *     ON-DEVICE libleiaCore-loader.so (bundled in the runtime APK) exports it,
 *     else the address is NULL;
 *   - a >= 0.10.77 loader against an OLDER core returns NULL from the thunk.
 *     (The v0.10.77 LOADER itself mis-declared the slot as INTRODUCED_IN
 *     0.10.76 — CNSDK#751 — so a 0.10.77 loader on a 0.10.76 core would have
 *     dereferenced a missing slot; 0.10.78 is the first tag with both the
 *     entry point and the correct threshold, hence the CNSDK_TAG pin.)
 * Both NULLs fall back to the legacy `leia_interlacer_vulkan_initialize`. So the
 * queue path switches on by the APK's CNSDK, without rebuilding this plug-in.
 */
extern "C" __attribute__((weak)) struct leia_interlacer *
leia_interlacer_vulkan_initialize_with_queue(struct leia_core *,
                                             struct leia_interlacer_init_configuration const *,
                                             VkDevice device,
                                             VkPhysicalDevice physicalDevice,
                                             VkQueue queue,
                                             uint32_t queueFamilyIndex,
                                             VkFormatInt renderTargetFormat,
                                             VkFormatInt depthStencilFormat,
                                             int32_t maxInFlightFrameCount);

#ifdef XRT_OS_ANDROID
#include "android/android_globals.h"
#include <sys/system_properties.h>
#include <dlfcn.h>
#ifdef XRT_DEBUG_ANDROID_VERBOSE
#include <android/trace.h>
#endif
#endif

/*
 * #1394 / LeiaInc/CNSDK#733 — "did the weave I just asked for actually reach the
 * GPU?"
 *
 * CNSDK PR #734 makes a failed weaver `vkQueueSubmit` DISARM its fence and
 * return false through `Apply2DEffect` (with a 500 ms bounded fence wait as the
 * net), and exposes the outcome as a new EXPERIMENTAL entry point:
 *
 *     leia_bool leia_interlacer_get_last_weave_result(struct leia_interlacer*)
 *
 *   1 = every GPU submit of the most recent `do_post_process` succeeded
 *   0 = that frame was DROPPED (a submit failed, or the 500 ms fence wait timed
 *       out — the two are the same host action and the API does not distinguish
 *       them; only CNSDK's own preceding log line does)
 *
 * It reflects THIS frame only (reset at the top of each Vulkan DoPostProcess),
 * so it must be read immediately after `do_post_process` returns, on the same
 * thread, before the next weave. That is exactly where `leia_cnsdk_weave` reads
 * it.
 *
 * The declaration below is a FALLBACK, kept for building against a CNSDK that
 * predates #734 (it was written when the pin was 0.10.67, which did). The pin is
 * now v0.10.68, whose interlacer.h publishes both the typedef and the _VERSION
 * macro — so the guard below is false and we take the header's declaration,
 * exactly as intended. Keep the fallback: it is what lets this file compile
 * against an older CNSDK_TAG, and against a NEWER core the runtime behaviour is
 * identical either way. On a core older than the fix `leia_get_experimental_api`
 * returns NULL, we never ask, and every frame reads as "not dropped" — i.e. the
 * pre-#230 behaviour, bit for bit.
 */
#if !defined(leia_interlacer_get_last_weave_result_VERSION)
typedef leia_bool (*leia_interlacer_get_last_weave_result)(struct leia_interlacer *);
#define leia_interlacer_get_last_weave_result_VERSION (1)
#endif

/*
 * 2D under the lens (LeiaInc/CNSDK#746): the interlacer composites the runtime's
 * 2D over-layer inside the weave. Same fallback shape as above: resolved by name,
 * so a core without it yields NULL and the DP declines the layer (the runtime then
 * keeps its post-weave composite, i.e. today's look).
 */
#if !defined(leia_interlacer_vulkan_set_overlay_2d_VERSION)
typedef leia_bool (*leia_interlacer_vulkan_set_overlay_2d)(struct leia_interlacer *,
                                                           VkImageView layerView,
                                                           VkFormatInt format,
                                                           int32_t width,
                                                           int32_t height,
                                                           float strength,
                                                           leia_bool layerUnchanged);
#define leia_interlacer_vulkan_set_overlay_2d_VERSION (1)
#endif

/*!
 * #1394: how many dropped-frame RUNS log verbatim before the 5 s throttle takes
 * over. Sized so a realistic episode (measured on the pad: 17 drops across 8
 * forced trials, every one of run length 1) is reported in full, while
 * drop/good alternation at frame rate cannot produce a per-frame WARN for more
 * than half a second.
 */
static const uint64_t kDropVerboseRuns = 32;

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <memory>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>


/*
 * leia_shared_camera_sink_on_image_timed (experimental API, version 1): a fed
 * camera frame WITH its capture timing, so the predictor times the sample from
 * the frame's own exposure and rolling-shutter skew instead of its fallback
 * constants. Released in CNSDK's sharedCameraSink.h since 0.10.101; declared
 * here for an older SDK. It is resolved BY NAME at run time
 * (leia_get_experimental_api), like leia_interlacer_set_predicted_scanout_ns,
 * and a library without it yields nullptr.
 */
#ifndef leia_shared_camera_sink_on_image_timed_VERSION
typedef struct leia_capture_timing
{
	uint32_t struct_size;
	int64_t exposure_ns;             //!< <= 0 = not reported
	int64_t rolling_shutter_skew_ns; //!< first row to last row of THIS image; <= 0 = not reported
	int32_t timestamp_at;            //!< 0 unknown, 1 exposure start of the first row, 2 readout start of the first row
	int32_t readout;                 //!< 0 unknown (use the config), 1 rows top->bottom, 2 bottom->top, 3 cols left->right, 4 right->left
} leia_capture_timing;
typedef void (*leia_shared_camera_sink_on_image_timed)(struct leia_shared_camera_sink *,
                                                       struct leia_image_desc const *,
                                                       struct leia_timestamp,
                                                       struct leia_capture_timing const *);
#define leia_shared_camera_sink_on_image_timed_VERSION (1)
#endif
// Version 1's layout on arm64, as agreed: the library reads struct_size bytes of
// exactly this. Checked against the SDK's own declaration too, when it has one.
static_assert(sizeof(struct leia_capture_timing) == 32, "leia_capture_timing: version 1 is 32 bytes");
static_assert(offsetof(struct leia_capture_timing, struct_size) == 0 &&
                  offsetof(struct leia_capture_timing, exposure_ns) == 8 &&
                  offsetof(struct leia_capture_timing, rolling_shutter_skew_ns) == 16 &&
                  offsetof(struct leia_capture_timing, timestamp_at) == 24 &&
                  offsetof(struct leia_capture_timing, readout) == 28,
              "leia_capture_timing: version 1 field offsets");

// Hardware-bring-up debug logging. Gated by XRT_DEBUG_ANDROID_VERBOSE
// which is passed via cppFlags from the Android Debug build variant
// (src/xrt/targets/openxr_android/build.gradle::debug). Compiles to
// nothing in release. Tag "HW_DBG_CNSDK:" is greppable in logcat.
#ifdef XRT_DEBUG_ANDROID_VERBOSE
#define DXR_HW_DBG(...)       U_LOG_I("HW_DBG_CNSDK: " __VA_ARGS__)
#define DXR_HW_DBG_ONCE(...)  do {                                                                 \
		static bool _logged = false;                                                                \
		if (!_logged) { U_LOG_I("HW_DBG_CNSDK[once]: " __VA_ARGS__); _logged = true; }              \
	} while (0)

// ATrace RAII scope — captures show up in Perfetto / Studio Profiler.
// Same gate as DXR_HW_DBG; release builds compile to nothing.
struct AtraceScopeCnsdk {
	AtraceScopeCnsdk(const char *name) { ATrace_beginSection(name); }
	~AtraceScopeCnsdk() { ATrace_endSection(); }
};
#define DXR_ATRACE(name) AtraceScopeCnsdk _atrace_##__LINE__(name)
#else
#define DXR_HW_DBG(...)       ((void)0)
#define DXR_HW_DBG_ONCE(...)  ((void)0)
#define DXR_ATRACE(name)      ((void)0)
#endif


/*
 *
 * Internal struct.
 *
 */

struct leia_cnsdk
{
	// CNSDK 0.10.x loader handle — loads the core impl (which talks to the
	// on-device Leia service). Held for the lifetime of the core; released
	// after the core in destroy.
	struct leia_core_library *lib{nullptr};
	struct leia_core *core{nullptr};
	struct leia_interlacer *interlacer{nullptr};

	// Face-tracking startup is offloaded to a worker thread because
	// leia_core_enable_face_tracking is heavy (CNSDK docs explicitly warn
	// against the main thread). Worker pattern:
	//   - Spawn in leia_cnsdk_create.
	//   - Worker polls leia_core_is_initialized until ready, then snapshots
	//     the camera center from leia_device_config (needed to convert
	//     CNSDK's camera-relative face positions into display-relative),
	//     calls enable + start face tracking, then sets
	//     face_tracking_started and exits.
	//   - Destroy sets shutting_down to ask the worker to bail if it's
	//     still in the polling phase, then joins.
	//
	// camera_center_{x,y,z}_m: cached at worker init. The `_m` suffix
	// reminds the reader they're already mm→m converted before storage.
	// These are read by leia_cnsdk_get_primary_face on the render thread
	// only after face_tracking_started.load(acquire) returns true — the
	// happens-before ordering of the atomic gives the read visibility on
	// the worker's writes.
	std::atomic<bool> face_tracking_started{false};
	std::atomic<bool> shutting_down{false};
	std::thread worker;

	// External tracking camera (leia_cnsdk_ext_tracking_*): while the plug-in's
	// stereo camera holds the front pair, this core tracks IN-APP from frames
	// pushed into ext_sink. ext_mu serialises the runtime switch against the
	// worker's first enable; ext_sink is our own reference (the core holds
	// another).
	std::mutex ext_mu;
	//! Atomic: the frame listener reads it to stay quiet in-app.
	std::atomic<bool> ext_in_app{false};
	struct leia_shared_camera_sink *ext_sink{nullptr};
	uint32_t ext_frames{0};

	// Eye-tracking control mode (#522): 0 = MANAGED (CNSDK owns the
	// tracking-loss lifecycle — grace + auto-2D via NoFaceMode), 1 = MANUAL
	// (CNSDK stands down; the app drives 2D⇄3D). Set by the runtime via
	// leia_cnsdk_set_eye_tracking_mode; applied by apply_eye_tracking_mode once
	// the core is initialized and the licensing/availability of face tracking is
	// known. Default MANAGED, matching the plug-in's advertised default.
	std::atomic<uint32_t> eye_tracking_mode{0};

	// Hardware 2D/3D backlight state actually APPLIED to the panel (-1 =
	// unknown, 0 = 2D, 1 = 3D). Per-instance (NOT a function-local static):
	// pause/destroy force it to 2D from the IPC/teardown threads while the
	// weave loop re-applies the wanted state on the render thread, and the
	// panel's switchable backlight is system-global — it stays however we
	// leave it (stuck-3D-after-close bug). throttle is render-thread-only.
	std::atomic<int> backlight_applied{-1};
	int backlight_throttle{0};
	// What the RUNTIME asked for via request_display_mode (mono/2D rendering modes
	// ask for false). Default 3D: a plug-in that never hears a request behaves
	// exactly as before. Combined with the debug prop in apply_backlight_toggle.
	std::atomic<bool> want_3d{true};

	// True when the host context handed to CNSDK is a real Activity
	// (in-process). leia_core_on_pause/on_resume internally call
	// Activity-typed Java helpers (FaceTrackingHelper.checkPermission) —
	// out-of-process the context is the runtime SERVICE, and the call
	// trips CheckJNI and aborts the service. Same gate as the
	// limit_orientations registration below.
	bool host_is_activity{false};

	// Camera extrinsics snapshot (leia_camera::translation_mm, mm->m at
	// storage time) — the camera's position relative to the DISPLAY CENTER.
	// Read once by the worker from leia_device_config_get_camera_data, then
	// read on the render thread only after face_tracking_started acquires.
	// Used to lift the frame-listener's CAMERA-space face into display-center
	// space; the core's predicted / non-predicted faces already carry the
	// extrinsics and must NOT be translated again (#152 L-c).
	float camera_center_x_m{0.0f};
	float camera_center_y_m{0.0f};
	float camera_center_z_m{0.0f};
	bool camera_extrinsics_ok{false};
	//! The tracking camera's device-config `id` (its Camera2 id; may be empty).
	char tracking_camera_id[16]{};
	//! tracking_camera_id names the tracker's camera for sure: CNSDK's own
	//! accessor, or the factory stereo main lens. False = the cameras[0] guess.
	bool tracking_camera_known{false};
	//! That camera's configured intrinsics (at its calibResolution, i.e. the
	//! tracker's own capture), when tracking_camera_known and they are sane.
	struct leia_camera_intrinsics tracking_cam_intr {};
	bool tracking_cam_intr_ok{false};
	//! Which intrinsics the in-app feed last pushed (1 config, 2 block): logged on change.
	int ext_intr_src{0};

	// In-service face readout. With LEIA_FACE_TRACKING_RUNTIME_IN_SERVICE the
	// detection runs in the system head-tracking service and steers the weave
	// directly — leia_core_get_primary_face stays empty in our process
	// (confirmed on the nubia NP02J: sdk_started=1 but pred/nonpred both 0).
	// To drive the app's per-eye cameras (scene parallax) we register a frame
	// listener and cache the latest head point (mm, camera-relative) from each
	// frame the service delivers. Written on the listener's background thread,
	// read on the render thread — atomics give cross-thread visibility. The
	// listener is OWNED by leia_core once set, so we never release it ourselves.
	struct leia_headtracking_frame_listener *frame_listener{nullptr};
	// #201 watchdog state: tracking_cycling gates the weave while the
	// watchdog cycles core pause/resume (CNSDK throws if the weave runs
	// mid-teardown — observed as terminate()/emutls SIGSEGV on the repaint
	// thread); lifecycle_paused stops the watchdog once the app itself
	// pauses (its own resume will redo the handshake anyway).
	std::atomic<bool> tracking_cycling{false};
	std::atomic<bool> lifecycle_paused{false};
	// Idle tracking rest (out-of-process only, see tracking_rest_tick): the
	// last weave, and whether the worker has stopped face tracking since. Keyed
	// on weaves, not on on_pause: a SERVICE-context DP (the browser's weave
	// session) only ever hears on_pause as a lens-vote release, and its
	// lifecycle_paused was measured true while the page was still weaving.
	// Without this a backgrounded browser kept the head-tracking camera
	// streaming for its whole life (NP02J: 26 min, +0.42 W). last_weave_ns is
	// written by the render thread; tracking_rested is also cleared by
	// ext_switch_locked, hence atomic.
	std::atomic<int64_t> last_weave_ns{0};
	std::atomic<bool> tracking_rested{false};
	int64_t rested_at_ns{0}; // worker only

	std::atomic<bool> listener_face_valid{false};
	std::atomic<int> listener_miss_count{0};
	// Monotonic timestamp of the LAST frame-listener invocation — stamped on
	// every callback, hit or miss. listener_miss_count only advances while the
	// callback keeps firing, so on its own it can never expire a latched face
	// when the callback STOPS (service hiccup, client eviction, camera loss):
	// the last tuple would stay valid forever and the DP would keep weaving a
	// stale eye. This wall clock is what bounds that (#152 L-c).
	std::atomic<int64_t> listener_frame_ns{0};
	// Monotonic timestamp of the last invocation that DELIVERED a face (a hit).
	// The callback keeps firing with nobody in view (about 3 times a second
	// measured), so the miss counter took ~27 s to drop a face that left and
	// the frame clock above never fired: this bounds the latch to
	// LEIA_LISTENER_HIT_MAX_AGE_NS after the last detection
	// (leia_listener_fresh.h). Stored before listener_face_valid's release.
	std::atomic<int64_t> listener_hit_ns{0};
	std::atomic<float> listener_face_x_mm{0.0f};
	std::atomic<float> listener_face_y_mm{0.0f};
	std::atomic<float> listener_face_z_mm{0.0f};

	// #ROLL: per-EYE data from the same listener frame, cached alongside the
	// face point above and written under the same listener_face_valid release.
	//
	// Two independent roll carriers, because on this hardware the core's own
	// face accessors come back empty (see the pred=0 note above) and the
	// listener is the only live source:
	//   - listener_eyes_*: leia_headtracking_raw_face::eyePoints[2], the
	//     DEPROJECTED per-eye camera-space points. Real eye geometry, so roll
	//     is carried exactly. listener_eyes_valid says whether this frame had
	//     them (raw faces can be absent while detected faces are present).
	//   - listener_roll_rad: leia_headtracking_detected_face::poseAngle.z, the
	//     head roll. Enough to orient a synthetic IPD vector when eyePoints
	//     are unavailable. listener_roll_valid gates it.
	// Both are CAMERA-space quantities (image Y down), lifted/flipped where
	// they are consumed, exactly like the face point.
	std::atomic<bool> listener_eyes_valid{false};
	std::atomic<float> listener_eye_l_x_mm{0.0f};
	std::atomic<float> listener_eye_l_y_mm{0.0f};
	std::atomic<float> listener_eye_l_z_mm{0.0f};
	std::atomic<float> listener_eye_r_x_mm{0.0f};
	std::atomic<float> listener_eye_r_y_mm{0.0f};
	std::atomic<float> listener_eye_r_z_mm{0.0f};
	std::atomic<bool> listener_roll_valid{false};
	std::atomic<float> listener_roll_rad{0.0f};

	// #ROLL: CNSDK experimental per-eye accessors, resolved once at library
	// load (leia_get_experimental_api is a plain library-level lookup, so it
	// needs no initialized core). Either may stay null on an SDK that dropped
	// them — every consumer null-checks. These are what the Unity/LeiaViewer
	// path consumes (libleiaSDK-jni exports getLookaroundEyes over the same
	// entry point), and they are the ONLY sources that carry the eye vector
	// rather than a bare face point.
	leia_core_get_lookaround_eyes fn_lookaround_eyes{nullptr};
	// #206: experimental registry entry that takes the ABSOLUTE predicted
	// scanout time. Guarded on CNSDK's own VERSION macro so this file still
	// builds against a CNSDK that predates the API — same shape as the
	// runtime's XRT_DP_VK_HAS_* convention. nullptr at runtime (API present at
	// compile time, absent in the loaded library) is also fine: we simply never
	// publish and CNSDK keeps facePredictLatencyMs.
#if defined(leia_interlacer_set_predicted_scanout_ns_VERSION)
	leia_interlacer_set_predicted_scanout_ns fn_set_predicted_scanout{nullptr};
#endif
	// A fed frame with its capture timing (leia_cnsdk_ext_tracking_feed_timed).
	// nullptr on a CNSDK without the call: the frame goes in with its
	// timestamp only (leia_shared_camera_sink_on_image).
	leia_shared_camera_sink_on_image_timed fn_sink_on_image_timed{nullptr};
	leia_core_get_non_predicted_eyes fn_nonpred_eyes{nullptr};
	// #1394: the per-frame weave outcome. nullptr on a core older than
	// LeiaInc/CNSDK#734 — we then never report a drop, which is today's
	// behaviour. See the typedef block at the top of this file.
	leia_interlacer_get_last_weave_result fn_get_last_weave_result{nullptr};
	// 2D under the lens: nullptr on a core without CNSDK#746.
	leia_interlacer_vulkan_set_overlay_2d fn_set_overlay_2d{nullptr};
	//! #1394: set by leia_cnsdk_weave from the call above; read by the DP
	//! immediately after, on the same (render) thread. Never latched across
	//! frames — the runtime asks about the frame it just submitted.
	bool last_weave_dropped{false};
	//! #1394 logging state, keyed on the drop RUN rather than the drop:
	//! length of the run in progress (0 = not in one), how many runs and how
	//! many drops this session, and the last time a rate-limited line went out.
	//! Render-thread only, like the weave itself.
	uint64_t weave_drop_run{0};
	uint64_t weave_drop_runs{0};
	uint64_t weave_drop_total{0};
	int64_t weave_drop_last_log_ns{0};
	int64_t weave_drop_last_rec_ns{0};

	// #ROLL: unit auto-detect for the experimental eye accessors. core.h does
	// not document whether they return mm (like get_primary_face) or meters,
	// and guessing wrong is a 1000x IPD error, so the first plausible pair
	// decides it from the measured separation. 0 = undecided, 1 = mm,
	// 2 = meters. eyes_unit_candidate/_run accumulate the consecutive-agreement
	// run that must be reached before latching — the reported separation is
	// noisy during acquisition, and a single stray sample must not decide the
	// scale for the session. Render-thread only.
	int eyes_unit{0};
	int eyes_unit_candidate{0};
	int eyes_unit_run{0};

	// #211: the last GOOD tier-1/2 pair (post unit-scale, millimetres,
	// pre-orientation) and when it was served. A single absent/rejected
	// lookaround frame otherwise falls through to a lower tier for that one
	// frame — a visible stereo-geometry pop (field-measured storm on NP02J
	// minutes after v2.6.7). Holding the last pair for up to the freshness
	// window smooths one-frame dropouts; a genuinely stale pair still falls
	// through, which stays the honest state. Same 100 ms freshness convention
	// as the #206 forward-horizon work (two staleness policies must agree).
	float eyes_held_l[3]{0, 0, 0};
	float eyes_held_r[3]{0, 0, 0};
	int64_t eyes_held_ns{0};
	// The head-roll fallback's quarter turn, measured against served eye pairs
	// per display orientation (leia_roll_frame.h). Same threading as the unit
	// latch above (the viewer query's callers).
	struct leia_roll_frame roll_frame{-1, 0, false, 0, 0};

	// End of the "nobody is there" hold of leia_cnsdk_get_viewer (monotonic ns,
	// 0 = none; leia_noface_hold.h). Atomic: the query comes from whichever
	// thread serves the runtime's eye-position call.
	std::atomic<int64_t> noface_until_ns{0};

	// Cached display metrics. Populated by the worker thread alongside
	// the camera-center snapshot; the atomic flag gives the render
	// thread happens-before visibility on the float/int writes. Once
	// set, leia_cnsdk_get_display_metrics returns the cached values
	// instead of calling get_device_config / release_device_config per
	// frame — eliminates a per-frame allocation churn AND the
	// concurrent-device-config-access concern (audit B9).
	std::atomic<bool> display_metrics_cached{false};
	float display_width_m_cached{0.0f};
	float display_height_m_cached{0.0f};
	uint32_t display_pixel_w_cached{0};
	uint32_t display_pixel_h_cached{0};
	// Per-view (tile) resolution in pixels, in the device NATURAL orientation —
	// CNSDK VIEW_RESOLUTION_PX. The 3D view_scale is tile ÷ panel (#518). Cached
	// alongside the panel res under the same display_metrics_cached release flag.
	uint32_t view_res_w_cached{0};
	uint32_t view_res_h_cached{0};

	// Device's natural orientation (LANDSCAPE=0 / PORTRAIT=1 / …), cached from
	// the device config in the worker. The predicted/non-predicted faces arrive
	// in this natural-orientation display frame (weave-ready); the look-around
	// face we return must be rotated into the CURRENT held orientation. -1 =
	// unspecified (no rotation until known). Read on the render thread.
	std::atomic<int> natural_orientation{-1};

	// One-shot flag: once leia_interlacer_vulkan_initialize fails, give
	// up rather than retrying every frame. Read + written only by the
	// render thread (no concurrent access; no atomic needed).
	bool interlacer_init_failed{false};

	// Window rect on the panel (runtime#1033 / #150, ADR-036 D6). The runtime's
	// per-window compositor instance reports where THIS window sits on screen —
	// in CURRENT-orientation screen pixels, exactly as Android's
	// View.getLocationOnScreen returns them (CNSDK rotates into the natural
	// orientation itself: interlacer.cpp "the user provides data in the current
	// orientation space, we convert it to the natural one"). It is the BASE the
	// per-frame zone/canvas offset is added to, so a window that is not at the
	// panel origin weaves at its own interlace phase instead of the panel's.
	// Written from the runtime's DP call (render thread), read in the weave on
	// the same thread; atomic anyway because a future compositor could report
	// off-thread. have_window_rect stays false until the first report ⟹ the
	// pre-#1033 display-scoped behaviour is bit-identical.
	std::atomic<bool> have_window_rect{false};
	std::atomic<int32_t> window_screen_x{0};
	std::atomic<int32_t> window_screen_y{0};
	std::atomic<int32_t> window_screen_w{0};
	std::atomic<int32_t> window_screen_h{0};
	// Panel size in the CURRENT orientation, from the runtime (0 = not reported).
	std::atomic<uint32_t> panel_now_w{0};
	std::atomic<uint32_t> panel_now_h{0};
	// #206: measured weave->scanout residual in ns (0 = unknown/untrusted).
	std::atomic<uint64_t> weave_to_scanout_ns{0};
	//! When that horizon was handed over (os_monotonic): what it counts from.
	std::atomic<int64_t> weave_to_scanout_at_ns{0};
	std::atomic<int32_t> window_display_id{-1};
};

static void
release_lens_preference(struct leia_cnsdk *cnsdk, const char *reason);
static void
assert_lens_preference(struct leia_cnsdk *cnsdk, const char *reason);


/*
 *
 * Calibration knobs (runtime-tunable via `setprop`).
 *
 * Three CNSDK conventions are ambiguous from the SDK headers and can
 * only be validated on real Lume Pad hardware. Each lives behind a
 * `debug.dxr.leia.*` system property so we can flip the right knob
 * without rebuilding the plug-in. Cached once at first read (CNSDK
 * init time) because `__system_property_get` is not free, and
 * because changing these mid-session would race against in-flight
 * frames. To re-read after a flip, force-stop the app.
 *
 * See `displayxr-leia-plugin/docs/cnsdk-android-calibration.md` for
 * the symptom→knob table.
 */
struct calibration_knobs {
	bool flip_uv;        // debug.dxr.leia.flip_uv         default 0 (VK Y-down apps)
	bool face_flip_x;    // debug.dxr.leia.face_flip_x     default 0
	bool face_flip_y;    // debug.dxr.leia.face_flip_y     default 0
	bool face_flip_z;    // debug.dxr.leia.face_flip_z     default 0
	bool face_swap_xy;   // debug.dxr.leia.face_swap_xy    default 0
	// debug.dxr.leia.capture_lux    default 0. Requests CNSDK's lux capture on
	// this core BEFORE face tracking is enabled, so the value travels in the
	// head-tracking ClientHello rather than as a later global write. That makes
	// it a per-client input to the service's engine-config aggregation
	// (LeiaInc/CNSDK#698) — the only knob we have that varies a Hello field,
	// which is what makes the aggregation testable from logcat
	// (LeiaInc/CNSDK#709). Read once per satellite process, so setting it
	// between two app launches gives the two clients different values.
	bool capture_lux;
	// debug.dxr.leia.noface_cache   default 1. The viewer query
	// (leia_cnsdk_get_viewer) holds a "nobody is there" answer for
	// LEIA_NOFACE_HOLD_NS and asks the core for the non-predicted face first.
	// 0 = the previous behaviour: every query asks the core, predicted face
	// first and both face getters every time.
	bool noface_cache;
	// debug.dxr.leia.listener_expiry   default 1. The frame listener's last face
	// (face fallback, listener_eyepoints / listener_roll eye tiers) is served
	// for at most LEIA_LISTENER_HIT_MAX_AGE_NS after the detection that produced
	// it, and the eye tiers honour the callback clock as well
	// (leia_listener_fresh.h). 0 = the previous behaviour: the face is dropped
	// only by the listener's 90-miss counter (~27 s with nobody in view) or by
	// the callback stopping, and the eye tiers check neither clock.
	bool listener_expiry;
};

static struct calibration_knobs g_calib = {};
static std::atomic<bool> g_calib_loaded{false};

#ifdef XRT_OS_ANDROID
static bool
get_prop_bool(const char *name, bool default_val)
{
	char buf[PROP_VALUE_MAX] = {0};
	int n = __system_property_get(name, buf);
	if (n <= 0) {
		return default_val;
	}
	/* Accept "1", "true", "yes", "on" (case-insensitive) as true.
	 * Anything else, including empty string, is false. */
	if (buf[0] == '1' || buf[0] == 't' || buf[0] == 'T' || buf[0] == 'y' || buf[0] == 'Y') {
		return true;
	}
	return false;
}
#else
static bool
get_prop_bool(const char *name, bool default_val)
{
	(void)name;
	return default_val;
}
#endif

// #558 per-app: overlay mode is decided per-session by the runtime (from the
// connecting app's manifest) and published into android_globals (service
// process), so read it there instead of a global sysprop. debug.dxr.overlay
// stays as a dev force-all override.
static bool
overlay_mode_active(void)
{
	return android_globals_get_overlay_mode() || get_prop_bool("debug.dxr.overlay", false);
}

/*!
 * DEPRECATED A/B override (runtime #1039; was the #151 opt-in).
 *
 * `debug.dxr.multiapp=1` restores the old behaviour where `leia_cnsdk_on_pause`
 * HOLDS this process's backlight bind instead of releasing it. Keep it only to
 * A/B the two behaviours on a device; nothing should depend on it.
 *
 * It exists because #151 assumed `leia_core_enable_3d(false)` "drops the global
 * backlight AND unbinds". Traced through CNSDK, that is not what happens on the
 * multi-client tier — see @ref release_lens_preference. Releasing is exactly the
 * per-window "I no longer want the lens" vote the runtime contract asks for, so
 * the hold is now wrong in BOTH directions (it takes a lens vote for a window
 * nobody can see, which re-opens runtime #563) and the default is to release.
 *
 * Read once via `__system_property_get` and cached. Default OFF.
 */
static bool
multiapp_mode_active(void)
{
	static std::atomic<int> cached{-1};
	int v = cached.load(std::memory_order_acquire);
	if (v < 0) {
		v = get_prop_bool("debug.dxr.multiapp", false) ? 1 : 0;
		cached.store(v, std::memory_order_release);
	}
	return v != 0;
}

#ifdef XRT_OS_ANDROID
// Tri-state property override: returns `derived` when the property is unset,
// otherwise the property's boolean value. Lets orientation-derived axis
// defaults be overridden per-axis via setprop for calibration, no rebuild.
static bool
prop_override(const char *name, bool derived)
{
	char buf[PROP_VALUE_MAX] = {0};
	if (__system_property_get(name, buf) <= 0) {
		return derived;
	}
	const char c = buf[0];
	if (c == '1' || c == 't' || c == 'T' || c == 'y' || c == 'Y') { return true; }
	if (c == '0' || c == 'f' || c == 'F' || c == 'n' || c == 'N') { return false; }
	return derived;
}
#else
static bool
prop_override(const char *name, bool derived)
{
	(void)name;
	return derived;
}
#endif

static void
ensure_calibration_loaded(void)
{
	if (g_calib_loaded.load(std::memory_order_acquire)) {
		return;
	}
	// Default FALSE: the Android DP is VK-only, and DisplayXR VK apps render
	// their atlas in Vulkan's Y-down convention (the projection bakes the Y
	// flip), so the interlacer must NOT flip the input again — flipping turned
	// the cube upside-down on the nubia NP02J (#499). Set to 1 to re-flip for a
	// GL-Y-up source.
	g_calib.flip_uv       = get_prop_bool("debug.dxr.leia.flip_uv",       false);
	g_calib.face_flip_x   = get_prop_bool("debug.dxr.leia.face_flip_x",   false);
	g_calib.face_flip_y   = get_prop_bool("debug.dxr.leia.face_flip_y",   false);
	g_calib.face_flip_z   = get_prop_bool("debug.dxr.leia.face_flip_z",   false);
	g_calib.face_swap_xy  = get_prop_bool("debug.dxr.leia.face_swap_xy",  false);
	g_calib.capture_lux   = get_prop_bool("debug.dxr.leia.capture_lux",   false);
	g_calib.noface_cache  = get_prop_bool("debug.dxr.leia.noface_cache",  true);
	g_calib.listener_expiry = get_prop_bool("debug.dxr.leia.listener_expiry", true);
	g_calib_loaded.store(true, std::memory_order_release);
	U_LOG_W("HW_DBG_CNSDK calibration: flip_uv=%d face_flip_xyz=%d%d%d face_swap_xy=%d capture_lux=%d",
	        (int)g_calib.flip_uv,
	        (int)g_calib.face_flip_x, (int)g_calib.face_flip_y, (int)g_calib.face_flip_z,
	        (int)g_calib.face_swap_xy, (int)g_calib.capture_lux);
	if (g_calib.noface_cache) {
		U_LOG_W("HW_FACE: viewer query holds a no-viewer answer for %lld ms and asks the core for the "
		        "non-predicted face first (debug.dxr.leia.noface_cache=0 restores a core poll on every query)",
		        (long long)(LEIA_NOFACE_HOLD_NS / 1000000));
	} else {
		U_LOG_W("HW_FACE: viewer query asks the core every time, predicted face first "
		        "(debug.dxr.leia.noface_cache=0; no no-viewer hold)");
	}
	if (g_calib.listener_expiry) {
		U_LOG_W("HW_FACE: frame-listener face served for %lld ms after its last detection "
		        "(debug.dxr.leia.listener_expiry=0 restores the 90-miss expiry)",
		        (long long)(LEIA_LISTENER_HIT_MAX_AGE_NS / 1000000));
	} else {
		U_LOG_W("HW_FACE: frame-listener face expires on 90 misses only "
		        "(debug.dxr.leia.listener_expiry=0)");
	}
}

extern "C" void
leia_cnsdk_log_calibration_knobs(void)
{
	/* Exposed via leia_cnsdk.h so the plug-in's probe() can force the
	 * knob log line to land in logcat at xrCreateInstance time, even
	 * when CNSDK init never runs (e.g. emulator hits
	 * VK_ERROR_EXTENSION_NOT_PRESENT before reaching the DP). */
	ensure_calibration_loaded();
}


/*
 *
 * Private helpers.
 *
 */

namespace {

// Wall-clock lifetime of a latched frame-listener face, measured from the last
// callback invocation (not the last HIT — see listener_frame_ns). The system
// head-tracking service delivers frames at >=30 Hz whenever it is streaming,
// and keeps delivering them with numFaces==0 while it sees nobody, so 500 ms is
// >=15 consecutive missed DELIVERIES: far beyond scheduler jitter, yet short
// enough that a wedged/evicted service can't steer the weave off a stale eye
// for a human-noticeable stretch. This timer only fires when the callback
// itself has stopped (#152 L-c); while it is alive the detection clock
// (listener_hit_ns, LEIA_LISTENER_HIT_MAX_AGE_NS) drops a face that left.
constexpr int64_t kListenerFrameStaleNs = LEIA_LISTENER_FRAME_STALE_NS;

// Frame listener callback — invoked on a CNSDK background thread for every
// head-tracking frame the service delivers (the HTS-Binder onMessage(Frame)
// stream). Cache the primary face's Kalman-filtered point so the render thread
// can read it. Must release the frame (ownership transferred in).
void
on_headtracking_frame(struct leia_headtracking_frame *frame, void *userData)
{
	struct leia_cnsdk *cnsdk = static_cast<struct leia_cnsdk *>(userData);

	// Stamp the liveness clock on EVERY invocation, hit or miss — this measures
	// "is the listener still being called at all", which is exactly the
	// condition the miss counter below cannot observe (#152 L-c).
	const int64_t frame_now_ns = (int64_t)os_monotonic_get_ns();
	if (cnsdk != nullptr) {
		cnsdk->listener_frame_ns.store(frame_now_ns, std::memory_order_relaxed);
	}

	// Read the head position. On this device the Kalman tracking_result comes
	// back empty, but the raw DETECTED faces (posePosition, mm, camera origin)
	// are populated every frame — confirmed in the service log
	// ([FaceTracker] detected face: ...posePosition={...}). Prefer detected
	// faces; fall back to the tracking result for other devices/modes.
	//
	// Since CNSDK 0.10.76 the Android (MediaPipe) detector fills eyes[] and
	// poseAngle but never posePosition, so every detected face arrives at
	// (0,0,0) and the gate below rejected every frame. An all-zero (or
	// non-finite) posePosition therefore means "not provided": the face point
	// is then the midpoint of the raw eyePoints, which are camera-space mm like
	// posePosition. NOT the tracking result: its point has the camera
	// transform already applied (CNSDK types.h), and the consumers below lift
	// camera space to display-centre, so it would get the extrinsics twice.
	bool got = false;
	bool pose_absent = false;
	float px = 0.0f, py = 0.0f, pz = 0.0f;
	// #ROLL: head roll, carried alongside the face point. The detected face's
	// poseAngle is the only rotation the service publishes on this hardware, and
	// without it a synthesized eye pair can only ever be horizontal.
	bool got_roll = false;
	float roll_rad = 0.0f;
	struct leia_headtracking_detected_faces detected = {};
	if (cnsdk != nullptr &&
	    leia_headtracking_frame_get_detected_faces(frame, &detected) ==
	        kLeiaHeadTrackingStatusSuccess &&
	    detected.numFaces > 0) {
		px = detected.faces[0].posePosition.x;
		py = detected.faces[0].posePosition.y;
		pz = detected.faces[0].posePosition.z;
		// poseAngle is "head rotation in radians, left handed" (CNSDK
		// headTracking/common/types.h). z is the roll about the view axis.
		roll_rad = detected.faces[0].poseAngle.z;
		got_roll = std::isfinite(roll_rad);
		pose_absent = !std::isfinite(px) || !std::isfinite(py) || !std::isfinite(pz) ||
		              (px == 0.0f && py == 0.0f && pz == 0.0f);
		got = !pose_absent;
	} else if (cnsdk != nullptr) {
		struct leia_headtracking_tracking_result tracked = {};
		if (leia_headtracking_frame_get_tracking_result(frame, &tracked) ==
		        kLeiaHeadTrackingStatusSuccess &&
		    tracked.num_faces > 0) {
			px = tracked.faces[0].point.pos.x;
			py = tracked.faces[0].point.pos.y;
			pz = tracked.faces[0].point.pos.z;
			roll_rad = tracked.faces[0].angle.z;
			got_roll = std::isfinite(roll_rad);
			got = true;
		}
	}

	// #ROLL: the deprojected per-EYE points, when the service publishes them.
	// This is the best roll carrier available on the listener path — real eye
	// geometry rather than a point plus an angle — so it is preferred over the
	// poseAngle above wherever both are present. Raw faces are an independent
	// getter from detected faces and can be absent while detected faces are
	// populated, hence its own validity flag.
	bool got_eyes = false;
	float lx = 0.0f, ly = 0.0f, lz = 0.0f, rx = 0.0f, ry = 0.0f, rz = 0.0f;
	struct leia_headtracking_raw_faces raw = {};
	if (cnsdk != nullptr &&
	    leia_headtracking_frame_get_raw_faces(frame, &raw) == kLeiaHeadTrackingStatusSuccess &&
	    raw.numFaces > 0) {
		lx = raw.faces[0].eyePoints[0].x;
		ly = raw.faces[0].eyePoints[0].y;
		lz = raw.faces[0].eyePoints[0].z;
		rx = raw.faces[0].eyePoints[1].x;
		ry = raw.faces[0].eyePoints[1].y;
		rz = raw.faces[0].eyePoints[1].z;
		// Same plausibility band as the face gate, plus a separation sanity
		// check: a degenerate pair (both eyes at one point, or metres apart)
		// is worse than the synthetic fallback, so reject rather than serve it.
		const float sep = sqrtf((lx - rx) * (lx - rx) + (ly - ry) * (ly - ry) + (lz - rz) * (lz - rz));
		got_eyes = std::isfinite(sep) && sep > 30.0f && sep < 100.0f && lz > 150.0f && lz < 2000.0f &&
		           rz > 150.0f && rz < 2000.0f;
		if (!got_eyes) {
			static int eyerej = 0;
			if ((eyerej++ % 120) == 0) {
				U_LOG_W("HW_EYES: rejected implausible eyePoints L=(%.0f,%.0f,%.0f) "
				        "R=(%.0f,%.0f,%.0f) sep=%.1f mm",
				        lx, ly, lz, rx, ry, rz, sep);
			}
		}
	}

	// The detected face carried no position (see above): take the eye midpoint.
	// No plausible eye pair either means a miss, the same as no face at all.
	if (pose_absent && got_eyes) {
		px = 0.5f * (lx + rx);
		py = 0.5f * (ly + ry);
		pz = 0.5f * (lz + rz);
		got = true;
	}

	// Plausibility gate: reject garbage detections (the service occasionally
	// emits a bogus face — e.g. z=66 mm, ~6.6 cm — which puts the eye camera
	// almost on the screen and wildly distorts/stretches the cube). A real face
	// sits ~150–2000 mm deep and within ~800 mm laterally; anything outside that
	// is dropped (treated as a miss, so the last good position holds).
	if (got && (pz < 150.0f || pz > 2000.0f ||
	            px < -800.0f || px > 800.0f ||
	            py < -800.0f || py > 800.0f)) {
		static int rej = 0;
		// In-app (the stereo camera feeds tracking) the listener's frames carry no
		// pose at all (0,0,0 every frame, measured): the core's own eyes drive the
		// weave then, so this fallback is expected to miss. Stay quiet.
		const bool in_app = cnsdk != nullptr && cnsdk->ext_in_app.load(std::memory_order_relaxed);
		if (!in_app && (rej++ % 60) == 0) {
			U_LOG_W("HW_FACE: rejected implausible face (%.0f,%.0f,%.0f) mm", px, py, pz);
		}
		got = false;
	}

	if (cnsdk != nullptr && got) {
		cnsdk->listener_face_x_mm.store(px, std::memory_order_relaxed);
		cnsdk->listener_face_y_mm.store(py, std::memory_order_relaxed);
		cnsdk->listener_face_z_mm.store(pz, std::memory_order_relaxed);
		// #ROLL: publish the eye pair / roll under the SAME release as the face
		// point, so a reader that sees a fresh face never pairs it with stale
		// eye geometry. Each carries its own validity flag because either can be
		// absent on a frame whose face point is fine.
		cnsdk->listener_eye_l_x_mm.store(lx, std::memory_order_relaxed);
		cnsdk->listener_eye_l_y_mm.store(ly, std::memory_order_relaxed);
		cnsdk->listener_eye_l_z_mm.store(lz, std::memory_order_relaxed);
		cnsdk->listener_eye_r_x_mm.store(rx, std::memory_order_relaxed);
		cnsdk->listener_eye_r_y_mm.store(ry, std::memory_order_relaxed);
		cnsdk->listener_eye_r_z_mm.store(rz, std::memory_order_relaxed);
		cnsdk->listener_eyes_valid.store(got_eyes, std::memory_order_relaxed);
		cnsdk->listener_roll_rad.store(roll_rad, std::memory_order_relaxed);
		cnsdk->listener_roll_valid.store(got_roll, std::memory_order_relaxed);
		cnsdk->listener_hit_ns.store(frame_now_ns, std::memory_order_relaxed);
		cnsdk->listener_face_valid.store(true, std::memory_order_release);
		cnsdk->listener_miss_count.store(0, std::memory_order_relaxed);
	} else if (cnsdk != nullptr) {
		// The service's detector drops to num_faces==0 intermittently (steep
		// camera angle / brief loss). Don't snap the view back to the default
		// on a single miss — hold the last position and only invalidate after a
		// sustained loss, so head tracking stays smooth instead of flickering
		// to the static fallback. NOT a time bound: with nobody in view the
		// callback comes about 3 times a second, so 90 misses took ~27 s. The
		// readers bound the latch by the time of the last hit instead
		// (listener_latch_valid); this counter only matters with
		// debug.dxr.leia.listener_expiry=0.
		const int misses = cnsdk->listener_miss_count.fetch_add(1, std::memory_order_relaxed) + 1;
		if (misses > 90) {
			cnsdk->listener_eyes_valid.store(false, std::memory_order_relaxed);
			cnsdk->listener_roll_valid.store(false, std::memory_order_relaxed);
			cnsdk->listener_face_valid.store(false, std::memory_order_release);
		}
	}
	leia_headtracking_frame_release(frame);
}

// Apply the current eye-tracking control mode (#522) to the CNSDK core. Safe to
// call only once the core is initialized. The licensing/availability guard keys
// off face_tracking_started: if in-app face tracking never licensed (no eye
// position will ever arrive), MANAGED's auto-2D would collapse to PERMANENT flat
// 2D — so we only engage CNSDK NoFaceMode (vendor-managed auto-2D) when MANAGED
// is selected AND tracking is actually available; otherwise we force the 3D
// light-field on (NoFaceMode off), which is also the correct MANUAL behavior
// (the vendor stands down; the app drives 2D⇄3D).
void
apply_eye_tracking_mode(struct leia_cnsdk *cnsdk)
{
	if (cnsdk == nullptr || cnsdk->core == nullptr) {
		return;
	}
	uint32_t mode = cnsdk->eye_tracking_mode.load(std::memory_order_acquire);
	bool tracking_available = cnsdk->face_tracking_started.load(std::memory_order_acquire);
	bool managed_auto_2d = (mode == 0u /*MANAGED*/) && tracking_available;

	// NoFaceMode ON => CNSDK owns grace + auto-drop-to-2D on tracking loss
	// (MANAGED). NoFaceMode OFF => force the 3D light-field regardless of face
	// (MANUAL, or MANAGED-without-license POC guard).
	leia_core_enable_no_face_mode(cnsdk->core, managed_auto_2d);
	// Honour a runtime 2D request (want_3d) instead of forcing 3D unconditionally.
	leia_core_enable_3d(cnsdk->core, cnsdk->want_3d.load(std::memory_order_acquire));
	DXR_HW_DBG("apply_eye_tracking_mode: mode=%u tracking_available=%d -> no_face_mode=%d",
	           mode, (int)tracking_available, (int)managed_auto_2d);
}

/*
 *
 * External tracking camera (see leia_cnsdk.h). Process-wide: every live core
 * is registered, and all of them follow the begin/end state.
 *
 */

/*
 *
 * The served stereo calibrations (display config "stereoCalibrations"),
 * snapshotted by the first core that reads its device config. CNSDK >= 0.10.91
 * parses them; the plug-in's pinned CNSDK floor predates the accessor, so its
 * struct is mirrored here (layout = CNSDK's abiVerification.h) and the
 * functions are looked up at run time, as for the tracking camera.
 *
 */

struct cnsdk_stereo_lens
{
	float fx, fy, cx, cy;
	int32_t distCount;
	float dist[8];
};

struct cnsdk_stereo_calibration
{
	char logicalCameraId[16];
	char lensIds[2][16];
	int32_t facing;
	int32_t width;
	int32_t height;
	cnsdk_stereo_lens lens[2];
	float R[9];
	float T_mm[3];
	char factoryBlockSha256[65];
	char timestamp[32];
	char reserved[64];
};
static_assert(offsetof(cnsdk_stereo_calibration, lensIds) == 16, "CNSDK leia_stereo_calibration layout");
static_assert(offsetof(cnsdk_stereo_calibration, facing) == 48, "CNSDK leia_stereo_calibration layout");
static_assert(offsetof(cnsdk_stereo_calibration, width) == 52, "CNSDK leia_stereo_calibration layout");
static_assert(offsetof(cnsdk_stereo_calibration, lens) == 60, "CNSDK leia_stereo_calibration layout");
static_assert(offsetof(cnsdk_stereo_calibration, R) == 164, "CNSDK leia_stereo_calibration layout");
static_assert(offsetof(cnsdk_stereo_calibration, T_mm) == 200, "CNSDK leia_stereo_calibration layout");
static_assert(offsetof(cnsdk_stereo_calibration, factoryBlockSha256) == 212, "CNSDK leia_stereo_calibration layout");
static_assert(offsetof(cnsdk_stereo_calibration, timestamp) == 277, "CNSDK leia_stereo_calibration layout");
static_assert(offsetof(cnsdk_stereo_calibration, reserved) == 309, "CNSDK leia_stereo_calibration layout");
static_assert(sizeof(cnsdk_stereo_calibration) == 376, "CNSDK leia_stereo_calibration layout");

std::mutex g_served_mu;
int g_served_state = LEIA_CNSDK_SERVED_UNKNOWN; //!< UNKNOWN until a core read its config
std::vector<leia_scam_served_stereo> g_served;

//! @p name from the loader shim this plug-in links (already mapped), else the global scope.
void *
cnsdk_sym(const char *name)
{
	void *h = dlopen("libleiaCore-loader.so", RTLD_NOW | RTLD_NOLOAD);
	void *fn = h != nullptr ? dlsym(h, name) : nullptr;
	if (h != nullptr) {
		dlclose(h); // drops the NOLOAD reference only; our DT_NEEDED keeps it mapped
	}
	return fn != nullptr ? fn : dlsym(RTLD_DEFAULT, name);
}

//! Worker, config in hand: snapshot its stereo calibrations once per process.
void
snapshot_stereo_calibrations(struct leia_device_config *cfg)
{
	{
		std::lock_guard<std::mutex> lk(g_served_mu);
		if (g_served_state != LEIA_CNSDK_SERVED_UNKNOWN) {
			return;
		}
	}
	using count_fn = int32_t (*)(struct leia_device_config const *);
	using get_fn = leia_bool (*)(struct leia_device_config const *, int32_t, cnsdk_stereo_calibration *);
	static const auto get_count = reinterpret_cast<count_fn>(cnsdk_sym("leia_device_config_get_stereo_calibration_count"));
	static const auto get_one = reinterpret_cast<get_fn>(cnsdk_sym("leia_device_config_get_stereo_calibration"));
	std::vector<leia_scam_served_stereo> all;
	int state = LEIA_CNSDK_SERVED_UNSUPPORTED;
	if (get_count != nullptr && get_one != nullptr) {
		state = LEIA_CNSDK_SERVED_NONE;
		const int32_t n = get_count(cfg);
		for (int32_t i = 0; i < n && i < 16; i++) {
			cnsdk_stereo_calibration c;
			memset(&c, 0, sizeof(c));
			if (!get_one(cfg, i, &c)) {
				continue;
			}
			leia_scam_served_stereo s;
			memset(&s, 0, sizeof(s));
			snprintf(s.logical_id, sizeof(s.logical_id), "%.15s", c.logicalCameraId);
			for (int k = 0; k < 2; k++) {
				snprintf(s.lens_ids[k], sizeof(s.lens_ids[k]), "%.15s", c.lensIds[k]);
				s.lens[k].fx = c.lens[k].fx;
				s.lens[k].fy = c.lens[k].fy;
				s.lens[k].cx = c.lens[k].cx;
				s.lens[k].cy = c.lens[k].cy;
				for (int j = 0; j < 8; j++) {
					s.lens[k].dist[j] = j < c.lens[k].distCount ? c.lens[k].dist[j] : 0.0;
				}
			}
			s.width = c.width;
			s.height = c.height;
			for (int j = 0; j < 9; j++) {
				s.R[j / 3][j % 3] = c.R[j];
			}
			for (int j = 0; j < 3; j++) {
				s.T_mm[j] = c.T_mm[j];
			}
			snprintf(s.block_sha256, sizeof(s.block_sha256), "%.64s", c.factoryBlockSha256);
			snprintf(s.timestamp, sizeof(s.timestamp), "%.31s", c.timestamp);
			all.push_back(s);
		}
	}
	std::string ids;
	for (const leia_scam_served_stereo &s : all) {
		ids += std::string(ids.empty() ? "" : ", ") + s.logical_id + (s.block_sha256[0] != '\0' ? " (user)" : " (mirror)");
	}
	U_LOG_W("CNSDK display config stereoCalibrations: %s",
	        state == LEIA_CNSDK_SERVED_UNSUPPORTED ? "no accessor (CNSDK on the device predates 0.10.91)"
	        : all.empty()                         ? "none"
	                                              : ids.c_str());
	std::lock_guard<std::mutex> lk(g_served_mu);
	g_served = all;
	g_served_state = state;
}

std::mutex g_ext_mu;                       // guards the three below
std::vector<struct leia_cnsdk *> g_ext_cores;
int g_ext_depth = 0;
struct leia_cnsdk_ext_intrinsics g_ext_intr = {};

void
ext_register(struct leia_cnsdk *cnsdk)
{
	std::lock_guard<std::mutex> lk(g_ext_mu);
	g_ext_cores.push_back(cnsdk);
}

void
ext_unregister(struct leia_cnsdk *cnsdk)
{
	std::lock_guard<std::mutex> lk(g_ext_mu);
	g_ext_cores.erase(std::remove(g_ext_cores.begin(), g_ext_cores.end(), cnsdk), g_ext_cores.end());
}

void
ext_attach_listener(struct leia_cnsdk *cnsdk);

/*!
 * Under cnsdk->ext_mu. Re-runs the worker's enable with the other runtime.
 * The weave is gated (tracking_cycling) for the few ms the core is between
 * disable and enable, the same gate the #201 watchdog uses.
 */
void
ext_switch_locked(struct leia_cnsdk *cnsdk, bool in_app)
{
	if (!cnsdk->face_tracking_started.load(std::memory_order_acquire) || cnsdk->ext_in_app == in_app) {
		return; // not started yet: the worker switches when it is
	}
	struct leia_core *core = cnsdk->core;
	const int64_t t0 = os_monotonic_get_ns();
	cnsdk->tracking_cycling.store(true, std::memory_order_release);
	std::this_thread::sleep_for(std::chrono::milliseconds(30)); // let an in-flight weave drain
	leia_core_start_face_tracking(core, false);
	leia_core_enable_face_tracking(core, false);
	if (in_app) {
		struct leia_shared_camera_sink *sink = leia_shared_camera_sink_alloc(cnsdk->lib);
		if (sink == nullptr) {
			U_LOG_W("leia ext tracking: shared camera sink alloc failed; staying in-service");
		} else {
			leia_shared_camera_sink_retain(sink); // ours; the core takes the allocation's reference
			leia_core_set_face_tracking_shared_camera_sink(core, sink);
			leia_core_set_face_tracking_runtime(core, LEIA_FACE_TRACKING_RUNTIME_IN_APP);
			cnsdk->ext_sink = sink;
			cnsdk->ext_frames = 0;
		}
	} else {
		leia_core_set_face_tracking_runtime(core, LEIA_FACE_TRACKING_RUNTIME_IN_SERVICE);
		if (cnsdk->ext_sink != nullptr) {
			leia_shared_camera_sink_release(cnsdk->ext_sink);
			cnsdk->ext_sink = nullptr;
		}
	}
	const bool en = leia_core_enable_face_tracking(core, true);
	leia_core_start_face_tracking(core, true);
	ext_attach_listener(cnsdk);
	// The start above also ends an idle tracking rest; the worker rests again
	// if nothing weaves and no external feed is active.
	cnsdk->tracking_rested.store(false, std::memory_order_release);
	const enum leia_face_tracking_runtime_type got = leia_core_get_face_tracking_runtime(core);
	cnsdk->ext_in_app = in_app && got == LEIA_FACE_TRACKING_RUNTIME_IN_APP && cnsdk->ext_sink != nullptr;
	// NEVER touch the backlight here (no apply_eye_tracking_mode, no
	// enable_3d, no enable_no_face_mode). The lens vote belongs to the
	// presenting session alone: the panel may be 3D only while a client weaves.
	// A hand-back that runs after that client paused re-voted 3D through
	// leia_core_enable_3d(want_3d) and left the panel stuck in 3D with no client
	// (measured on a Lume Pad 2, 2026-10-30: "NoFaceMode ForceSetBacklight
	// forced on" 0.5 s after the pause's "forced off"). NoFaceMode and the 3D
	// vote are core settings that survive a face-tracking disable/enable.
	cnsdk->tracking_cycling.store(false, std::memory_order_release);
	U_LOG_W("leia ext tracking: core %p -> %s (runtime=%d enable=%d sink_active=%d) in %.1f ms", (void *)cnsdk,
	        in_app ? "IN-APP (stereo camera feed)" : "IN-SERVICE", (int)got, (int)en,
	        cnsdk->ext_sink != nullptr ? (int)leia_shared_camera_sink_is_active(cnsdk->ext_sink) : -1,
	        (double)(os_monotonic_get_ns() - t0) / 1e6);
}

void
ext_attach_listener(struct leia_cnsdk *cnsdk)
{
	struct leia_headtracking_frame_listener *l =
	    leia_headtracking_frame_listener_alloc(cnsdk->lib, on_headtracking_frame, cnsdk, nullptr);
	if (l != nullptr) {
		leia_core_set_face_tracking_frame_listener(cnsdk->core, l); // the core owns it (and drops the old one)
		cnsdk->frame_listener = l;
	}
}

/*!
 * The worker, once tracking first started: join an active external feed.
 * @p joined: the core started on the feed (ext_prepare_core).
 */
void
ext_on_core_started(struct leia_cnsdk *cnsdk, bool joined)
{
	std::lock_guard<std::mutex> lk(g_ext_mu);
	const bool registered = std::find(g_ext_cores.begin(), g_ext_cores.end(), cnsdk) != g_ext_cores.end();
	if (g_ext_depth > 0 && registered) { // unregistered = being destroyed
		std::lock_guard<std::mutex> lk2(cnsdk->ext_mu);
		ext_switch_locked(cnsdk, true);
	} else if (joined && registered) {
		// The feed ended while the core that joined it early was still starting.
		std::lock_guard<std::mutex> lk2(cnsdk->ext_mu);
		ext_switch_locked(cnsdk, false);
	}
}

/*!
 * An external feed is active and a new core should start on it. On by default
 * on one device model only (leia_scam_front_gate);
 * debug.dxr.leia.scam_join_early=1/0 decides on any device. Off: the core
 * starts in-service and the worker switches it afterwards (ext_on_core_started).
 */
bool
ext_join_early(void)
{
	char model[PROP_VALUE_MAX] = {}, v[PROP_VALUE_MAX] = {};
	__system_property_get("ro.product.model", model);
	__system_property_get("debug.dxr.leia.scam_join_early", v);
	if (!leia_scam_front_gate(model, v)) {
		return false;
	}
	std::lock_guard<std::mutex> lk(g_ext_mu);
	return g_ext_depth > 0;
}

/*!
 * The worker, before tracking first starts: with an external feed active the
 * core gets the shared sink and the in-app runtime now, so its first start
 * opens no camera. Returns true when it did.
 */
bool
ext_prepare_core(struct leia_cnsdk *cnsdk)
{
	if (!ext_join_early()) {
		return false;
	}
	std::lock_guard<std::mutex> lk2(cnsdk->ext_mu);
	struct leia_shared_camera_sink *sink = leia_shared_camera_sink_alloc(cnsdk->lib);
	if (sink == nullptr) {
		return false;
	}
	leia_shared_camera_sink_retain(sink); // ours; the core takes the allocation's reference
	leia_core_set_face_tracking_shared_camera_sink(cnsdk->core, sink);
	leia_core_set_face_tracking_runtime(cnsdk->core, LEIA_FACE_TRACKING_RUNTIME_IN_APP);
	cnsdk->ext_sink = sink;
	cnsdk->ext_frames = 0;
	return true;
}

/*!
 * How long a SERVICE-context DP goes without a weave before the worker stops
 * face tracking (debug.dxr.leia.tracking_rest_ms, default 15000; 0 disables).
 *
 * Not short: a page between 3D elements stops weaving too, and every wake from
 * a stopped camera costs a cold open (~0.4 s measured on both devices,
 * 2026-11-09) during which the weave has no face.
 */
int64_t
tracking_rest_after_ns(void)
{
	int64_t ms = 15000;
#ifdef XRT_OS_ANDROID
	char buf[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.dxr.leia.tracking_rest_ms", buf) > 0 && buf[0] != '\0') {
		ms = atoll(buf);
	}
#endif
	return ms > 0 ? ms * 1000 * 1000LL : 0;
}

/*!
 * Worker thread, every tick. Out-of-process only: in-process the core's own
 * on_pause already stops tracking (measured ~20 ms after screen off) and the
 * Activity lifecycle owns it. An active external feed (the stereo camera,
 * ext_in_app) keeps tracking: the app's own capture session streams anyway.
 *
 * Returns true while tracking is rested, so the watchdog stands down (a
 * rested camera delivers no frames by design).
 */
bool
tracking_rest_tick(struct leia_cnsdk *cnsdk, int64_t now_ns)
{
	if (cnsdk->host_is_activity) {
		return false;
	}
	const int64_t last_ns = cnsdk->last_weave_ns.load(std::memory_order_acquire);
	std::lock_guard<std::mutex> lk(cnsdk->ext_mu);
	if (cnsdk->tracking_rested.load(std::memory_order_acquire)) {
		if (last_ns <= cnsdk->rested_at_ns) {
			return true;
		}
		// Woven again: restart. The weave already re-asserted the lens, so the
		// panel is 3D at once; the nominal viewer covers the cold open.
		cnsdk->tracking_rested.store(false, std::memory_order_release);
		const int64_t t0 = os_monotonic_get_ns();
		leia_core_start_face_tracking(cnsdk->core, true);
		U_LOG_W("HW_DBG_CNSDK: tracking rest: woven again — face tracking restarted (call %lld ms)",
		        (long long)((os_monotonic_get_ns() - t0) / (1000 * 1000LL)));
		return false;
	}
	const int64_t rest_after_ns = tracking_rest_after_ns();
	if (rest_after_ns == 0 || last_ns == 0 || now_ns - last_ns < rest_after_ns ||
	    cnsdk->ext_in_app.load(std::memory_order_acquire)) {
		return false;
	}
	leia_core_start_face_tracking(cnsdk->core, false);
	cnsdk->rested_at_ns = os_monotonic_get_ns();
	cnsdk->tracking_rested.store(true, std::memory_order_release);
	U_LOG_W("HW_DBG_CNSDK: tracking rest: no weave for %lld ms (service context) — face tracking "
	        "STOPPED; the next weave restarts it",
	        (long long)((now_ns - last_ns) / (1000 * 1000LL)));
	return true;
}

/*
 * The nominal viewing distance (leia_viewing_distance.h).
 */

std::once_flag g_vd_once;
float g_vd_mm = LEIA_VD_FALLBACK_MM; //!< this process's value, set once
std::string g_vd_path;               //!< the record; empty when the files directory is unknown

/*!
 * Worker, core initialized: store the device's distance for the app's next
 * start. This process keeps the value it began with.
 */
void
store_viewing_distance(struct leia_core *core)
{
	(void)leia_cnsdk_nominal_viewing_distance_m(); // resolves the path, if nobody asked yet

	// The display config's own value or the calculated one, chosen by the SDK:
	// a newer CNSDK only, so looked up at run time. An older service behind a
	// newer loader answers false.
	using get_nominal_fn = leia_bool (*)(struct leia_core *, float *);
	const auto get_nominal =
	    reinterpret_cast<get_nominal_fn>(cnsdk_sym("leia_core_get_nominal_viewing_distance"));
	float explicit_mm = 0.0f;
	if (get_nominal == nullptr || !get_nominal(core, &explicit_mm)) {
		explicit_mm = 0.0f;
	}
	float calculated_mm = 0.0f;
	if (!leia_core_get_viewing_distance(core, LEIA_VD_EYE_DISTANCE_MM, &calculated_mm)) {
		calculated_mm = 0.0f;
	}
	const float mm = leia_vd_from_sdk(explicit_mm, calculated_mm);
	const bool stored = mm > 0.0f && leia_vd_store(g_vd_path.c_str(), mm);
	U_LOG_W("nominal viewing distance: this process uses %.1f mm; the device says %.1f mm (%s), %s", g_vd_mm, mm,
	        explicit_mm > 0.0f ? "nominal getter" : "calculated", stored ? "stored for the next start" : "NOT stored");
}

void
face_tracking_worker(struct leia_cnsdk *cnsdk)
{
	using namespace std::chrono_literals;

	DXR_HW_DBG("worker: entered, waiting for leia_core_is_initialized");

	// Phase 1: wait for the async core init to complete. Poll every 50 ms;
	// honor shutdown promptly.
	int poll_count = 0;
	while (!cnsdk->shutting_down.load(std::memory_order_acquire)) {
		if (cnsdk->core != nullptr && leia_core_is_initialized(cnsdk->core)) {
			break;
		}
		if ((++poll_count % 20) == 0) {
			DXR_HW_DBG("worker: still polling for core init (~%d s elapsed)",
			           poll_count / 20);
		}
		std::this_thread::sleep_for(50ms);
	}
	if (cnsdk->shutting_down.load(std::memory_order_acquire)) {
		DXR_HW_DBG("worker: shutdown requested before core ready, exiting");
		return;
	}
	DXR_HW_DBG("worker: core initialized after %d polls", poll_count);

	// BOOTSTRAP (pre-tracking): force the 3D light-field ON until we know whether
	// face tracking licenses. NoFaceMode would otherwise auto-drop to flat 2D
	// before any face arrives. The FINAL eye-tracking-mode policy (#522) is
	// applied by apply_eye_tracking_mode() below, once face_tracking_started is
	// known: MANAGED + licensed -> NoFaceMode on; MANUAL or unlicensed -> stays
	// force-3D. A live 2D/3D A-B toggle is available via debug.dxr.leia.backlight.
	leia_core_enable_no_face_mode(cnsdk->core, false);
	leia_core_enable_3d(cnsdk->core, cnsdk->want_3d.load(std::memory_order_acquire));
	DXR_HW_DBG("worker: bootstrap force-3D (no-face mode OFF) until tracking status known");

	// Phase 2a: snapshot all device-config values we need on the render
	// thread (camera center for face-position translation; display
	// metrics for Kooima projection). CNSDK doesn't annotate device
	// config thread safety, so we keep it on this one worker thread and
	// expose only cached values to the render thread via atomics. mm→m
	// conversion happens at storage time so render-thread reads are
	// branch-free.
	// CNSDK 0.10.x: leia_device_config is opaque — read via typed property
	// getters instead of struct fields. Camera-center moved into a leia_camera
	// struct (leia_device_config_get_camera_data); the 0.10.x port deferred it
	// and left the cached value 0, which silently made the camera->display
	// translation a no-op. That was harmless for the core's predicted /
	// non-predicted faces (already display-center) but wrong for the
	// frame-listener fallback, which is raw camera-space — #152 L-c. Read it
	// for real here; it is applied ONLY to the listener value.
	struct leia_device_config *cfg = leia_core_get_device_config(cnsdk->core);
	if (cfg != NULL) {
		float display_size_mm[2] = {0.0f, 0.0f};
		int32_t panel_res_px[2] = {0, 0};
		bool got_size = leia_device_config_get_f32(
		    cfg, LEIA_DEVICE_CONFIG_PROPERTY_DISPLAY_SIZE_MM, 2, display_size_mm);
		bool got_res = leia_device_config_get_i32(
		    cfg, LEIA_DEVICE_CONFIG_PROPERTY_PANEL_RESOLUTION_PX, 2, panel_res_px);
		// #518: per-view (tile) resolution → the 3D view_scale = tile ÷ panel.
		// Both are in the device NATURAL orientation. VIEW_RESOLUTION_PX is
		// Read-Write (an app could override it) — log it so we can confirm it
		// reads the device default (e.g. 1200x1920 on the nubia NP02J).
		int32_t view_res_px[2] = {0, 0};
		bool got_view = leia_device_config_get_i32(
		    cfg, LEIA_DEVICE_CONFIG_PROPERTY_VIEW_RESOLUTION_PX, 2, view_res_px);
		if (got_size) {
			cnsdk->display_width_m_cached = display_size_mm[0] / 1000.0f;
			cnsdk->display_height_m_cached = display_size_mm[1] / 1000.0f;
		}
		if (got_res) {
			cnsdk->display_pixel_w_cached = (uint32_t)panel_res_px[0];
			cnsdk->display_pixel_h_cached = (uint32_t)panel_res_px[1];
		}
		if (got_view) {
			cnsdk->view_res_w_cached = (uint32_t)view_res_px[0];
			cnsdk->view_res_h_cached = (uint32_t)view_res_px[1];
		}
		int32_t natural_ori = -1;
		if (leia_device_config_get_i32(
		        cfg, LEIA_DEVICE_CONFIG_PROPERTY_DEVICE_NATURAL_ORIENTATION, 1, &natural_ori)) {
			cnsdk->natural_orientation.store(natural_ori, std::memory_order_relaxed);
		}

		// Camera 0 = the face-tracking camera. translation_mm is its offset from
		// the display center; rotation_deg is logged (not applied) so a device
		// whose camera is NOT display-plane-aligned shows up in triage instead
		// of silently skewing the fallback face.
		// The tracking camera: CNSDK tracks from the display config's
		// trackingCameras[0] (or debug.cnsdk.cam). get_camera_data indexes
		// cameras[], whose order differs on a phone-class config (cameras[0] =
		// "0", trackingCameras[0] = "1"), so cameras[0] is NOT the tracker.
		//  1. CNSDK >= 0.10.89 (CNSDK PR #763) answers it directly:
		//     leia_device_config_get_tracking_camera_data. The pinned headers
		//     predate it, so it is looked up at run time; an older loader has no
		//     such symbol, a newer loader over an older impl returns false.
		//  2. Else the cameras[] entry of the factory stereo "main" lens (WARN).
		//  3. Else cameras[0], as before (WARN).
		struct leia_camera cam = {};
		bool cam_ok = false;
		using get_tracking_camera_fn = leia_bool (*)(struct leia_device_config *, struct leia_camera *);
		// The plug-in is dlopen'ed RTLD_LOCAL, so ask the loader shim it links
		// (already mapped: NOLOAD) rather than the global scope.
		static const auto get_tracking_camera = []() -> get_tracking_camera_fn {
			const char *sym = "leia_device_config_get_tracking_camera_data";
			void *h = dlopen("libleiaCore-loader.so", RTLD_NOW | RTLD_NOLOAD);
			void *fn = h != nullptr ? dlsym(h, sym) : nullptr;
			if (h != nullptr) {
				dlclose(h); // drops the NOLOAD reference only; our DT_NEEDED keeps it mapped
			}
			return reinterpret_cast<get_tracking_camera_fn>(fn != nullptr ? fn : dlsym(RTLD_DEFAULT, sym));
		}();
		if (get_tracking_camera != nullptr && get_tracking_camera(cfg, &cam)) {
			cam_ok = true;
			cnsdk->tracking_camera_known = true;
			U_LOG_W("CNSDK tracking camera: id \"%.15s\" (leia_device_config_get_tracking_camera_data)", cam.id);
		} else {
			char want_id[16] = {0};
			bool have_want = false;
#ifdef XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA
			have_want = leia_stereo_camera_android_tracking_lens(want_id, sizeof(want_id));
#endif
			int cam_index = -1;
			for (int i = 0; i < 8; i++) {
				struct leia_camera ci = {};
				if (!leia_device_config_get_camera_data(cfg, &ci, i)) {
					break;
				}
				if (i == 0 || (have_want && strncmp(ci.id, want_id, sizeof(ci.id)) == 0)) {
					cam = ci;
					cam_index = i;
				}
				if (have_want && strncmp(ci.id, want_id, sizeof(ci.id)) == 0) {
					break;
				}
			}
			cam_ok = cam_index >= 0;
			if (cam_ok) {
				const bool matched = have_want && strncmp(cam.id, want_id, sizeof(cam.id)) == 0;
				cnsdk->tracking_camera_known = matched;
				U_LOG_W("CNSDK tracking camera: device-config cameras[%d] id \"%.15s\": %s%s (CNSDK exposes no "
				        "tracking-camera accessor before 0.10.89; verify against the config's trackingCameras[0])",
				        cam_index, cam.id, matched ? "the factory stereo main lens " : "cameras[0], factory main lens ",
				        have_want ? want_id : "unknown");
			}
		}
		if (cam_ok) {
			cnsdk->camera_center_x_m = cam.translation_mm.x / 1000.0f;
			cnsdk->camera_center_y_m = cam.translation_mm.y / 1000.0f;
			cnsdk->camera_center_z_m = cam.translation_mm.z / 1000.0f;
			snprintf(cnsdk->tracking_camera_id, sizeof(cnsdk->tracking_camera_id), "%.15s", cam.id);
			cnsdk->camera_extrinsics_ok = true;
			cnsdk->tracking_cam_intr = cam.intrinsics;
			cnsdk->tracking_cam_intr_ok = cnsdk->tracking_camera_known && cam.intrinsics.width > 0 &&
			                              cam.intrinsics.height > 0 && cam.intrinsics.fx > 1.0f &&
			                              cam.intrinsics.fy > 1.0f;
			U_LOG_W("CNSDK camera extrinsics: translation=(%.1f,%.1f,%.1f) mm "
			        "rotation=(%.1f,%.1f,%.1f) deg sensorOri=%d frontFacing=%d",
			        cam.translation_mm.x, cam.translation_mm.y, cam.translation_mm.z,
			        cam.rotation_deg.x, cam.rotation_deg.y, cam.rotation_deg.z,
			        (int)cam.sensorOrientation, (int)cam.frontFacing);
		} else {
			U_LOG_W("leia_device_config_get_camera_data(0) failed; frame-listener "
			        "face fallback keeps a zero camera offset (axis flip still applied)");
		}
		snapshot_stereo_calibrations(cfg);
		leia_device_config_release(cfg);
		store_viewing_distance(cnsdk->core);
		cnsdk->display_metrics_cached.store(true, std::memory_order_release);
		DXR_HW_DBG("worker: natural_orientation=%d", natural_ori);
		DXR_HW_DBG("worker: cached metrics: panel=%ux%u px, view(tile)=%ux%u px, "
		           "%.3fx%.3f m (size_ok=%d res_ok=%d view_ok=%d)",
		           cnsdk->display_pixel_w_cached, cnsdk->display_pixel_h_cached,
		           cnsdk->view_res_w_cached, cnsdk->view_res_h_cached,
		           cnsdk->display_width_m_cached, cnsdk->display_height_m_cached,
		           (int)got_size, (int)got_res, (int)got_view);
	} else {
		U_LOG_W("leia_core_get_device_config failed in worker; metrics stay default");
	}

	// A stereo-camera session that already feeds frames: start on them.
	const bool joined = ext_prepare_core(cnsdk);

	// Phase 2b: heavy enable + start. Single call, can't be interrupted —
	// destroy will block on the join until this returns.
	if (!leia_core_enable_face_tracking(cnsdk->core, true)) {
		U_LOG_W("leia_core_enable_face_tracking failed (worker)");
		return;
	}
	leia_core_start_face_tracking(cnsdk->core, true);

	// Register the frame listener for the in-service face readout. leia_core
	// takes ownership of the listener, so we don't release it ourselves.
	cnsdk->frame_listener = leia_headtracking_frame_listener_alloc(
	    cnsdk->lib, on_headtracking_frame, cnsdk, nullptr);
	if (cnsdk->frame_listener != nullptr) {
		leia_core_set_face_tracking_frame_listener(cnsdk->core, cnsdk->frame_listener);
		U_LOG_W("CNSDK frame listener registered (in-service face readout)");
	} else {
		U_LOG_W("leia_headtracking_frame_listener_alloc failed");
	}

	if (joined) {
		std::lock_guard<std::mutex> lk(cnsdk->ext_mu);
		const enum leia_face_tracking_runtime_type got = leia_core_get_face_tracking_runtime(cnsdk->core);
		cnsdk->ext_in_app = got == LEIA_FACE_TRACKING_RUNTIME_IN_APP && cnsdk->ext_sink != nullptr;
		if (!cnsdk->ext_in_app && cnsdk->ext_sink != nullptr) {
			leia_shared_camera_sink_release(cnsdk->ext_sink); // ext_on_core_started's switch allocates its own
			cnsdk->ext_sink = nullptr;
		}
		U_LOG_W("leia ext tracking: core %p started %s (runtime=%d)", (void *)cnsdk,
		        cnsdk->ext_in_app ? "IN-APP on the stereo camera's feed" : "IN-SERVICE after all", (int)got);
	}
	cnsdk->face_tracking_started.store(true, std::memory_order_release);
	U_LOG_W("CNSDK face tracking started (worker)");

	// A stereo-camera session that began before this core was up.
	ext_on_core_started(cnsdk, joined);

	// Tracking is now available (licensed): apply the eye-tracking-mode policy
	// (#522). If the runtime already selected MANUAL, or selected MANAGED, this
	// reconciles NoFaceMode accordingly (replacing the bootstrap force-3D). If no
	// explicit request arrived, the default MANAGED now engages vendor auto-2D.
	apply_eye_tracking_mode(cnsdk);

	// Phase 3 (#201): tracking watchdog. The CNSDK HTS client DROPS messages
	// sent before its binder connection to the head-tracking service is up
	// ("[HTS-Client] Failed to send message ...: not connected") and never
	// replays them on connect. When the dropped message is the frame-
	// subscription handshake, this session runs face-less for its entire
	// life — the engine tracks, other clients get frames, this one gets
	// none → viewer (0,0,0) → zero-IPD Kooima → woven MONO ("stuck in 2D").
	// 100%-reproducible on swipe-close→relaunch (the fresh process's
	// handshake always races its own connect). Detection is trivial thanks
	// to the liveness clock (#152 L-c): listener_frame_ns is stamped on
	// EVERY delivered frame, so "still 0 well after start" == subscribed
	// nothing. Remedy: cycle the core pause/resume (below) -- by then the
	// connection is up, so the replayed handshake lands.
	//
	// The watchdog runs for the WHOLE session, not just after start, and backs
	// off instead of giving up. The first version cycled 3 times ~5 s apart and
	// then stopped for good ("weaves untracked/mono until next app resume").
	// Both halves of that went wrong on a device (nubia NP02J, 2026-10-14): when
	// frames are missing because the CAMERA is failing rather than because the
	// subscription was lost, three pause/resume cycles in ~16 s each closed and
	// reopened the HTS camera while CamX was recovering, which crashed the camera
	// provider; and once it gave up, a camera that came back minutes later was
	// never used. Frames can also stop MID-session (camera HAL restart, another
	// app taking a front camera) -- the start-only check never saw that.
	//
	// Policy: frames count as flowing while one arrived within kFramesStale (the
	// service delivers at >= ~2 Hz even with no face). No frames ~2 s after start
	// -> cycle at once (the #201 race, the common case). Frames that STOP
	// mid-session -> wait kMidSessionGrace first, because the head-tracking
	// service now rebuilds a lost camera itself (CNSDK#754): first reopen
	// ~1.35 s after the loss, then retries at a 2/4/8 s... back-off capped at
	// 30 s, so an outage of N seconds recovers at the next back-off boundary
	// (measured on the NP02J: an 8 s camera block recovered 15.6 s after the
	// loss). The grace is one back-off cap so the common path never sees a
	// plug-in cycle; a cycle racing that rebuild only costs it a reopen,
	// harmless but noisy. Between cycles the delay starts at
	// kCycleBackoffFirst and doubles up to kCycleBackoffMax, reset once frames
	// flow again. A lifecycle pause stops it (the app's own resume redoes the
	// handshake) and the resume restarts the grace clock.
	constexpr int64_t kNsPerMs = 1000 * 1000LL;
	constexpr int64_t kFramesStale = 3000 * kNsPerMs;
	constexpr int64_t kStartGrace = 2000 * kNsPerMs;
	constexpr int64_t kMidSessionGrace = 30000 * kNsPerMs;
	constexpr int64_t kCycleBackoffFirst = 15000 * kNsPerMs;
	constexpr int64_t kCycleBackoffMax = 120000 * kNsPerMs;

	int64_t grace_until_ns = os_monotonic_get_ns() + kStartGrace;
	int64_t next_cycle_ns = 0;
	int64_t backoff_ns = 0;
	int attempt = 0;
	bool had_frames = false;
	bool was_paused = false;
	bool service_said = false;
	while (!cnsdk->shutting_down.load(std::memory_order_acquire)) {
		std::this_thread::sleep_for(50ms);
		if (tracking_rest_tick(cnsdk, os_monotonic_get_ns())) {
			// Rested by design: no frames, nothing to recover. Waking gives the
			// cold open the start grace, as after a lifecycle pause.
			was_paused = true;
			continue;
		}
		if (cnsdk->lifecycle_paused.load(std::memory_order_relaxed)) {
			was_paused = true;
			continue;
		}
		const int64_t now_ns = os_monotonic_get_ns();
		if (was_paused) {
			// The app's own resume replays the handshake; give it the start grace.
			was_paused = false;
			grace_until_ns = now_ns + kStartGrace;
			continue;
		}
		const int64_t last_ns = cnsdk->listener_frame_ns.load(std::memory_order_relaxed);
		if (last_ns != 0 && now_ns - last_ns < kFramesStale) {
			if (attempt > 0) {
				U_LOG_W("HW_DBG_CNSDK: tracking watchdog: frames flowing after "
				        "cycle %d — recovered", attempt);
			} else if (service_said) {
				U_LOG_W("HW_DBG_CNSDK: tracking watchdog: frames flowing again");
			}
			service_said = false;
			had_frames = true;
			attempt = 0;
			backoff_ns = 0;
			next_cycle_ns = 0;
			grace_until_ns = 0;
			continue;
		}
		if (had_frames && attempt == 0 && grace_until_ns == 0) {
			// Frames just stopped mid-session: let the service try first.
			U_LOG_W("HW_DBG_CNSDK: tracking watchdog: frames stopped mid-session; "
			        "cycling in %lld ms unless they resume",
			        (long long)(kMidSessionGrace / kNsPerMs));
			grace_until_ns = now_ns + kMidSessionGrace;
			continue;
		}
		if (now_ns < grace_until_ns || now_ns < next_cycle_ns) {
			continue;
		}
		// Activity-lifecycle API is only safe with a real Activity
		// (in-process); never in a service context. Keep the thread: it also
		// runs tracking_rest_tick(), and without that the tracking camera
		// stays on after the last weave for the rest of the session.
		if (!cnsdk->host_is_activity) {
			if (!service_said) {
				service_said = true; // once, until frames flow again
				U_LOG_W("HW_DBG_CNSDK: tracking watchdog: no frames and no Activity "
				        "(service context) — cannot cycle, the head-tracking service "
				        "must recover the camera itself");
			}
			continue;
		}
		// start_face_tracking(false/true) does NOT replay the dropped
		// subscription handshake (measured — 3 bounces, still 0 frames).
		// The core on_pause/on_resume cycle is the path the user-visible
		// minimize/refocus workaround takes, and it reliably restores the
		// frame stream. Call the CNSDK core functions directly (NOT the
		// plug-in's leia_cnsdk_on_pause wrapper) so the lens-preference
		// refcount is untouched — no visible 2D blink. tracking_cycling
		// gates process_atlas_weave for the duration: CNSDK throws if the
		// weave runs mid-teardown (observed: terminate()/__emutls SIGSEGV on
		// the repaint thread).
		attempt++;
		backoff_ns = backoff_ns == 0 ? kCycleBackoffFirst : std::min(backoff_ns * 2, kCycleBackoffMax);
		U_LOG_W("HW_DBG_CNSDK: tracking watchdog: no frames %s (leia-plugin#201); "
		        "cycling core pause/resume to replay the handshake (attempt %d, "
		        "next no sooner than %lld s)",
		        had_frames ? "since they stopped mid-session" : "after start", attempt,
		        (long long)(backoff_ns / (1000 * kNsPerMs)));
		cnsdk->tracking_cycling.store(true, std::memory_order_release);
		std::this_thread::sleep_for(100ms); // let an in-flight weave drain
		leia_core_on_pause(cnsdk->core);
		std::this_thread::sleep_for(150ms);
		leia_core_on_resume(cnsdk->core);
		cnsdk->tracking_cycling.store(false, std::memory_order_release);
		next_cycle_ns = os_monotonic_get_ns() + backoff_ns;
	}
}

} // namespace


/*
 *
 * Public API.
 *
 */

// Host-iface Android accessors captured at xrtPluginNegotiate. The plug-in's
// own statically-linked android_globals copy is never populated by the
// runtime, so we obtain the JavaVM/Activity through these host callbacks.
// NULL until set (older runtime / non-Android) -> legacy fallback below.
static void *(*g_host_get_android_vm)(void) = nullptr;
static void *(*g_host_get_android_activity)(void) = nullptr;

extern "C" void
leia_cnsdk_set_host_android_accessors(void *(*get_vm)(void), void *(*get_activity)(void))
{
	g_host_get_android_vm = get_vm;
	g_host_get_android_activity = get_activity;
}

// Optional third accessor (runtime #1037 / ADR-036 D2): a Context whose
// getClassLoader() is the RUNTIME APK's. Used ONLY as the core loader's
// Context — CNSDK derives its DexClassLoader parent from it — which is why it
// is separate from the Activity accessor above; everything Activity-typed
// (limit_orientations, permission dialogs) keeps using the Activity.
// NULL on a runtime without the slot -> previous behaviour.
static void *(*g_host_get_class_host_context)(void) = nullptr;

extern "C" void
leia_cnsdk_set_host_class_context_accessor(void *(*get_class_host_context)(void))
{
	g_host_get_class_host_context = get_class_host_context;
}

extern "C" xrt_result_t
leia_cnsdk_create(struct leia_cnsdk **out_cnsdk)
{
	DXR_HW_DBG("leia_cnsdk_create: entering");

#ifdef XRT_OS_ANDROID
	// Prefer the host-iface accessors (the runtime's populated VM globals);
	// fall back to our own android_globals only if the host didn't supply
	// them (older runtime that predates the host-iface getters).
	void *vm = g_host_get_android_vm != nullptr ? g_host_get_android_vm() : (void *)android_globals_get_vm();
	void *activity = g_host_get_android_activity != nullptr ? g_host_get_android_activity()
	                                                        : android_globals_get_activity();
	DXR_HW_DBG("leia_cnsdk_create: android vm=%p activity=%p (host_accessors=%p/%p)", vm, activity,
	           (void *)g_host_get_android_vm, (void *)g_host_get_android_activity);
#endif

	// CNSDK 0.10.x loader: load the core library first. The JavaVM + a
	// Context go into the loader request now (not the init configuration),
	// and the loader brings up the core impl that talks to the on-device
	// Leia service. (0.7.28 had no loader — leia_core_init_configuration_alloc
	// took just the version string.)
	struct leia_core_library_load_request load_req = {};
	load_req.apiVersion = CNSDK_VERSION_U64;
	load_req.loaderVersion = LEIA_CORE_LOADER_API_VERSION;
#ifdef XRT_OS_ANDROID
	struct leia_core_library_load_android android_load = {};
	android_load.vm = (JavaVM *)vm;
	// #1037: prefer the runtime's class-host Context. CNSDK builds the core
	// loader's DexClassLoader with `context.getClassLoader()` as the parent, so
	// THIS is what decides whether com.leia.sdk.internal.Plugin resolves out of
	// the RUNTIME APK (Architecture A: the plug-in runs in the app's process and
	// the app bundles no vendor AAR, ADR-025 + ADR-036 D2) or out of the host
	// app's dex (the previous coupling). NULL — an older runtime, or one that
	// could not build the Context — falls back to the Activity / Service Context,
	// which is what every shipping configuration used until now. Either way it is
	// an android.content.Context, which is all the loader needs.
	void *class_ctx = g_host_get_class_host_context != nullptr ? g_host_get_class_host_context() : nullptr;
	android_load.context = (jobject)(class_ctx != nullptr ? class_ctx : activity);
	DXR_HW_DBG("leia_cnsdk_create: core loader context=%p (%s)", (void *)android_load.context,
	           class_ctx != nullptr ? "runtime class-host" : "app activity/service context");
	load_req.android = &android_load;
#endif
	struct leia_core_library *lib = leia_core_library_load(&load_req);
	if (lib == NULL) {
		U_LOG_E("leia_core_library_load failed");
		*out_cnsdk = NULL;
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	// #ROLL: resolve the experimental per-EYE accessors up front. These are the
	// only CNSDK entry points that report an eye VECTOR rather than a bare face
	// point, and without one the DP has to synthesize a fixed horizontal pair —
	// which silently discards head ROLL and is exactly the look-around defect
	// this addresses. leia_get_experimental_api is a library-level lookup, so it
	// works here, before any core exists. A null result is not an error: every
	// consumer falls back, and the resolution is logged once so a bug report
	// says which sources this build actually had.
	leia_core_get_lookaround_eyes fn_lookaround =
	    LEIA_GET_EXPERIMENTAL_API(lib, leia_core_get_lookaround_eyes);
	leia_core_get_non_predicted_eyes fn_nonpred_eyes =
	    LEIA_GET_EXPERIMENTAL_API(lib, leia_core_get_non_predicted_eyes);
	// #1394: per-frame weave outcome (LeiaInc/CNSDK#734). Resolved BY NAME, so
	// a core that predates the fix simply yields nullptr and we keep today's
	// "every frame presented" behaviour. Same library-level lookup as above —
	// no core required.
	leia_interlacer_get_last_weave_result fn_weave_result =
	    LEIA_GET_EXPERIMENTAL_API(lib, leia_interlacer_get_last_weave_result);
	leia_interlacer_vulkan_set_overlay_2d fn_overlay_2d =
	    LEIA_GET_EXPERIMENTAL_API(lib, leia_interlacer_vulkan_set_overlay_2d);
	U_LOG_W("HW_EYES: experimental API — vulkan_set_overlay_2d=%s (2D under the lens)",
	        fn_overlay_2d != nullptr ? "OK" : "MISSING");
	// #206: the per-frame prediction horizon sink. Absent on older CNSDK.
#if defined(leia_interlacer_set_predicted_scanout_ns_VERSION)
	leia_interlacer_set_predicted_scanout_ns fn_scanout =
	    LEIA_GET_EXPERIMENTAL_API(lib, leia_interlacer_set_predicted_scanout_ns);
#else
	void *fn_scanout = nullptr; // API predates this CNSDK
#endif
	U_LOG_W("HW_EYES: experimental API — lookaround=%s non_predicted=%s predicted_scanout=%s "
	        "last_weave_result=%s",
	        fn_lookaround != nullptr ? "OK" : "MISSING",
	        fn_nonpred_eyes != nullptr ? "OK" : "MISSING",
	        fn_scanout != nullptr ? "OK" : "MISSING",
	        fn_weave_result != nullptr ? "OK" : "MISSING (core predates CNSDK#734)");

#ifdef XRT_OS_ANDROID
	// LOXR-730/733: register the host Activity for orientation tracking so the
	// core's orientation auto-detect follows the real device orientation across
	// rotations. The native (NativeActivity) path otherwise never does this;
	// Leia's own Java sample calls LeiaSDK.limitOrientations(activity,
	// legalOrientations) at startup (com.leia.sdk.test MainActivity.kt:102).
	// This matters for the weave because leia_interlacer_vulkan_do_post_process
	// takes NO orientation param — the interlacing shader reads orientation from
	// the core. If the core's orientation is stale in landscape, the landscape
	// weave ghosts (clean portrait, double-image landscape). All four
	// orientations are legal for us.
	// OrientationLimiter.configure() is a Java method typed to android.app.Activity
	// and calls setRequestedOrientation — Activity-only. Out-of-process (#510) the
	// host hands us the runtime SERVICE's Context (no Activity exists; the app owns
	// its own orientation), so calling it would trip CheckJNI ("bad arguments
	// passed to OrientationLimiter.configure(Activity,...)") and abort the service.
	// Only register the limiter when the handle is really an Activity (in-process);
	// the core's orientation auto-detect still follows rotations otherwise.
	if (activity != NULL && android_globals_is_instance_of_activity((struct _JavaVM *)vm, activity)) {
		struct leia_legal_orientations legal = {};
		legal.portrait = 1;
		legal.landscape = 1;
		legal.reversePortrait = 1;
		legal.reverseLandscape = 1;
		leia_core_limit_orientations(lib, (jobject)activity, &legal);
		DXR_HW_DBG("leia_cnsdk_create: limit_orientations(all) registered activity=%p", activity);
	} else {
		DXR_HW_DBG("leia_cnsdk_create: skipping limit_orientations (no Activity; "
		           "out-of-process service Context=%p)", activity);
	}
#endif

	struct leia_core_init_configuration *config = leia_core_init_configuration_alloc(lib, CNSDK_VERSION);

#ifdef XRT_OS_ANDROID
	// Activity handle still goes through the init configuration (permission
	// dialogs etc.); the JavaVM no longer does — it's in the loader request.
	leia_core_init_configuration_set_platform_android_handle(config, LEIA_CORE_ANDROID_HANDLE_ACTIVITY,
	                                                         (jobject)activity);
#endif

	leia_core_init_configuration_set_platform_log_level(config, kLeiaLogLevelTrace);
	leia_core_init_configuration_set_enable_validation(config, true);

	// HW-2c: use the in-SERVICE face-tracking runtime — it delegates tracking
	// to the device's Leia head-tracking service, which every 3D app shares.
	// (The old "in-app fails to license: Invalid Device" rationale is stale:
	// at CNSDK 0.10.85+ in-app initialises with no license gate, measured on a
	// Lume Pad 2 — runtime docs/roadmap/stereo-camera-android.md §11.3. The
	// stereo camera source switches a core to in-app while it holds the front
	// camera; leia_cnsdk_ext_tracking_*.) IN_SERVICE is the enum default (0),
	// set explicitly so it's unambiguous.
	leia_core_init_configuration_set_face_tracking_runtime(
	    config, LEIA_FACE_TRACKING_RUNTIME_IN_SERVICE);
	if (ext_join_early()) {
		// The stereo camera already streams and will feed this core. Left to
		// itself the core starts tracking while it initialises, in-service: the
		// vendor service then opens the tracking lens and takes it away from the
		// stereo camera. The worker starts tracking instead, on the feed.
		leia_core_init_configuration_set_face_tracking_enable(config, false);
		leia_core_init_configuration_set_face_tracking_start(config, false);
		U_LOG_W("leia ext tracking: the stereo camera is streaming: this core starts tracking on its feed, not "
		        "in-service (debug.dxr.leia.scam_join_early=0 = in-service first)");
	}

	// NOTE: tried config-time auto enable/start + check_permission(false) to
	// "start in 3D", but it regressed the device's 3D activation (lost the
	// system Present3D / mode3D=true engagement that the worker-driven path
	// triggers). Reverted — the worker enables face tracking + 3D after the
	// async core init, which is what actually flips the panel into 3D. The
	// brief 2D→3D warmup is inherent to the async service bring-up.

	struct leia_core *core = leia_core_init_async(config);
	leia_core_init_configuration_free(config);

	if (core == NULL) {
		U_LOG_E("leia_core_init_async failed");
		leia_core_library_release(lib);
		*out_cnsdk = NULL;
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	// debug.dxr.leia.capture_lux — set BEFORE the worker enables face tracking, so
	// the value rides in the head-tracking ClientHello (a per-client input to the
	// service's engine-config aggregation, LeiaInc/CNSDK#698) instead of becoming a
	// later global write. Off by default; the only effect when on is that the
	// service's engine captures ambient lux, which we do not consume.
	ensure_calibration_loaded();
	if (g_calib.capture_lux) {
		leia_core_set_face_tracking_capture_lux(core, 1);
		U_LOG_W("HW_DBG_CNSDK: debug.dxr.leia.capture_lux=1 — requested lux capture "
		        "pre-ClientHello for this core");
	}

	// Do NOT touch the core here — leia_core_init_async() only *kicks off*
	// asynchronous initialization (core.h: "while (!leia_core_is_initialized)"
	// before any use). Calling leia_core_enable_3d() now, before the core is
	// initialized, stalls the calling thread. Out-of-process (#510) this create
	// runs marshaled on the service MAIN thread so init_async can post to the
	// main Looper; blocking here would freeze that Looper, so the async init can
	// never complete (core tears down: "Release refCount=0 / Shutdown"). The
	// worker (face_tracking_worker) already polls leia_core_is_initialized and
	// then calls enable_no_face_mode + enable_3d in the correct order — let it.
	auto *cnsdk = new struct leia_cnsdk();
	cnsdk->lib = lib;
	cnsdk->core = core;
	cnsdk->fn_lookaround_eyes = fn_lookaround;
#if defined(leia_interlacer_set_predicted_scanout_ns_VERSION)
	cnsdk->fn_set_predicted_scanout = fn_scanout;
#endif
	cnsdk->fn_sink_on_image_timed = LEIA_GET_EXPERIMENTAL_API(lib, leia_shared_camera_sink_on_image_timed);
	U_LOG_W("HW_EYES: experimental API — shared_camera_sink_on_image_timed=%s (capture timing of fed tracking "
	        "frames)",
	        cnsdk->fn_sink_on_image_timed != nullptr ? "OK" : "MISSING");
	cnsdk->fn_nonpred_eyes = fn_nonpred_eyes;
	cnsdk->fn_get_last_weave_result = fn_weave_result;
	cnsdk->fn_set_overlay_2d = fn_overlay_2d;
#ifdef XRT_OS_ANDROID
	// Same gate as limit_orientations above: Activity-typed CNSDK calls
	// (leia_core_on_pause/on_resume) are only safe with a real Activity.
	cnsdk->host_is_activity =
	    activity != NULL && android_globals_is_instance_of_activity((struct _JavaVM *)vm, activity);
#endif
	ext_register(cnsdk);
	cnsdk->worker = std::thread(face_tracking_worker, cnsdk);

	DXR_HW_DBG("leia_cnsdk_create: core=%p, worker thread spawned", (void *)core);
	*out_cnsdk = cnsdk;
	return XRT_SUCCESS;
}

extern "C" void
leia_cnsdk_destroy(struct leia_cnsdk **cnsdk_ptr)
{
	if (cnsdk_ptr == NULL || *cnsdk_ptr == NULL) {
		return;
	}

	struct leia_cnsdk *cnsdk = *cnsdk_ptr;
	DXR_HW_DBG("leia_cnsdk_destroy: entering, core=%p", (void *)cnsdk->core);

	// No more external-tracking switches or feeds for this core.
	ext_unregister(cnsdk);
	{
		std::lock_guard<std::mutex> lk(cnsdk->ext_mu);
		if (cnsdk->ext_sink != nullptr) {
			leia_shared_camera_sink_release(cnsdk->ext_sink);
			cnsdk->ext_sink = nullptr;
		}
		cnsdk->ext_in_app = false;
	}

	// Signal the worker, then join with a watchdog: if it doesn't finish
	// within kWorkerJoinTimeoutMs, detach instead so destroy can return.
	// The worker might be mid-leia_core_enable_face_tracking with no
	// interruption hook — without the timeout, destroy can hang
	// indefinitely on a CNSDK deadlock (audit B10).
	//
	// Detaching leaks the std::thread but is the only option short of
	// CNSDK exposing a cancel API.
	// Release the lens preference FIRST, while the core is healthiest — the
	// arbiter's refcount outlives this process, so a vote we never give back
	// leaves the panel in 3D forever (stuck-3D-after-close, runtime #563).
	// DP destroy implies on_pause per the runtime contract (#1039). Even if
	// the worker join below times out, this has already gone out.
	release_lens_preference(cnsdk, "destroy");

	cnsdk->shutting_down.store(true, std::memory_order_release);
	if (cnsdk->worker.joinable()) {
		constexpr auto kWorkerJoinTimeoutMs = std::chrono::milliseconds(2000);
		// std::thread::join doesn't take a timeout, so use a side thread
		// that does the join and a condition variable to wait on with a
		// deadline. Cheap on the happy path (the worker is usually
		// already finished by destroy time, so join returns instantly).
		std::atomic<bool> joined{false};
		std::thread joiner([&]() {
			cnsdk->worker.join();
			joined.store(true, std::memory_order_release);
		});
		const auto deadline = std::chrono::steady_clock::now() + kWorkerJoinTimeoutMs;
		while (!joined.load(std::memory_order_acquire) &&
		       std::chrono::steady_clock::now() < deadline) {
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		if (joined.load(std::memory_order_acquire)) {
			joiner.join();
		} else {
			U_LOG_W("CNSDK worker did not exit within %lld ms; detaching",
			        (long long)kWorkerJoinTimeoutMs.count());
			cnsdk->worker.detach();
			joiner.detach();
		}
	}

	// Stop face tracking BEFORE releasing the core (#39). The worker enabled +
	// started tracking and registered a frame listener; leia_core_release joins
	// leiaCore's internal tracking/service threads, and with tracking still
	// started that join never returns — the service then hangs inside
	// multi_compositor_end_session, the IPC session_end reply is never sent and
	// the client deadlocks in xrEndSession (black screen on resume,
	// runtime#528's picker scenario). Tear down in the reverse order of the
	// worker's bring-up: listener → started → enabled.
	if (cnsdk->core != NULL && cnsdk->face_tracking_started.load(std::memory_order_acquire)) {
		leia_core_set_face_tracking_frame_listener(cnsdk->core, NULL);
		cnsdk->frame_listener = NULL; // core owned it; cleared with the listener slot
		leia_core_start_face_tracking(cnsdk->core, false);
		leia_core_enable_face_tracking(cnsdk->core, false);
		cnsdk->face_tracking_started.store(false, std::memory_order_release);
		DXR_HW_DBG("leia_cnsdk_destroy: face tracking stopped + disabled (#39)");
	}

	if (cnsdk->interlacer != NULL) {
		// CNSDK 0.10.x: single-arg interlacer release.
		leia_interlacer_release(cnsdk->interlacer);
		cnsdk->interlacer = NULL;
	}

	// leia_core_release can hang FOREVER on Android: CNSDK's FaceTracking owns an
	// LLSEyePairPredictor whose input-noise measurement thread loops `while(true)`
	// with no stop flag (libfilter llseyepairpredictor.cpp, on by default on
	// Android since CNSDK 0.10.53), and the predictor's destructor joins it. Any
	// destroy path that releases the core therefore never returns. That is fatal
	// on the one thread it always runs on here — android_main, inside
	// xrDestroySession — because NativeActivity.onDestroy is meanwhile blocking
	// the JAVA MAIN THREAD in android_app_free until android_main exits. A
	// config-change relaunch (the recents "freeform" toggle on a demo whose
	// manifest lacks screenLayout|smallestScreenSize) then wedges the app for
	// good: no new window is ever created, the WM reports an app-transition
	// timeout, and the user sees "nothing happens" (runtime freeform regression,
	// 2026-09-06; backtrace in the PR). Same watchdog shape as the worker join
	// above: release on a side thread, wait a bounded time, and on timeout
	// detach and LEAK the core + library rather than hang the process. A leaked
	// core costs one sleeping thread and its memory until the process dies;
	// nothing else in the process references it once we drop our pointers.
	bool core_released = true;
	if (cnsdk->core != NULL) {
		struct leia_core *core = cnsdk->core;
		cnsdk->core = NULL;
		// Heap-owned flag, shared with the releaser by value: if the release
		// ever does complete after we gave up and detached, the thread must not
		// write into this (long dead) stack frame.
		auto released = std::make_shared<std::atomic<bool>>(false);
		std::thread releaser([core, released]() {
			leia_core_release(core);
			released->store(true, std::memory_order_release);
		});
		constexpr auto kCoreReleaseTimeoutMs = std::chrono::milliseconds(3000);
		const auto deadline = std::chrono::steady_clock::now() + kCoreReleaseTimeoutMs;
		while (!released->load(std::memory_order_acquire) &&
		       std::chrono::steady_clock::now() < deadline) {
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		if (released->load(std::memory_order_acquire)) {
			releaser.join();
		} else {
			// Per-process trip counter: every trip leaks one parked thread that
			// still wakes at the predictor's noise-measurement rate (~1 Hz) and
			// walks its sample buffers, plus one CNSDK Plugin classloader
			// reference (numStrongReferences never decrements, so the impl .so
			// can never be unloaded). Nothing is corrupted, but a long session
			// with many relaunches degrades rather than fails — the count in
			// the log is what makes that diagnosable from a bugreport.
			static std::atomic<uint32_t> release_watchdog_trips{0};
			const uint32_t trips = release_watchdog_trips.fetch_add(1, std::memory_order_relaxed) + 1;
			U_LOG_W("HW_DBG_CNSDK: leia_core_release did not return within %lld ms "
			        "(CNSDK predictor-thread join hang, LeiaInc/CNSDK#730); detaching and "
			        "LEAKING the core so xrDestroySession can return (trip %u in this process)",
			        (long long)kCoreReleaseTimeoutMs.count(), trips);
			releaser.detach();
			core_released = false;
		}
	}

	// CNSDK 0.10.x: release the loader library last (replaces 0.7.28's
	// leia_platform_on_library_unload()). Skipped when the core is still being
	// torn down on the detached thread — unloading the library under it would
	// turn a leak into a crash.
	if (cnsdk->lib != NULL) {
		if (core_released) {
			leia_core_library_release(cnsdk->lib);
		} else {
			U_LOG_W("HW_DBG_CNSDK: keeping the CNSDK library loaded — core release still pending");
		}
		cnsdk->lib = NULL;
	}

	delete cnsdk;
	*cnsdk_ptr = NULL;
}

extern "C" bool
leia_cnsdk_is_initialized(struct leia_cnsdk *cnsdk)
{
	if (cnsdk == NULL || cnsdk->core == NULL) {
		return false;
	}
	return leia_core_is_initialized(cnsdk->core);
}

extern "C" void
leia_cnsdk_on_pause(struct leia_cnsdk *cnsdk)
{
	if (cnsdk != NULL) {
		cnsdk->lifecycle_paused.store(true, std::memory_order_relaxed);
	}
	if (cnsdk == NULL || cnsdk->core == NULL) {
		return;
	}
	if (!leia_core_is_initialized(cnsdk->core)) {
		DXR_HW_DBG("on_pause: skipped (core not initialized yet)");
		return;
	}
	// The runtime contract (runtime #1039, xrt_display_processor.h): on_pause
	// means "this session's window is not visible — stop weaving and RELEASE
	// your lens preference". It does NOT mean "force the panel to 2D": with a
	// sibling window still weaving on the same panel, commanding 2D would
	// flatten it under the sibling. Release is refcount-correct in both
	// directions — see release_lens_preference for why, and why that also keeps
	// stuck-3D-after-close (runtime #563) fixed.
	// #558 overlay mode is the exception: the avatar intentionally backgrounds
	// while still weaving the tiger on top of the launcher, so it keeps its
	// vote (the weave loop keeps forcing 3D each frame).
	if (overlay_mode_active()) {
		DXR_HW_DBG("on_pause: overlay mode — still weaving, keeping the lens preference");
		return;
	}
	// Deprecated A/B override (runtime #1039): the #151 behaviour, kept only
	// so the two can be compared on a device. Holding the bind takes a lens
	// vote for a window nobody can see, which re-opens runtime #563.
	if (multiapp_mode_active()) {
		U_LOG_W("HW_DBG_CNSDK: on_pause: debug.dxr.multiapp=1 (DEPRECATED) — holding the lens "
		        "preference instead of releasing it; release happens at destroy");
		return;
	}
	release_lens_preference(cnsdk, "on_pause");
	if (!cnsdk->host_is_activity) {
		// Out-of-process: leia_core_on_pause/on_resume are Activity-
		// lifecycle APIs (on_resume calls FaceTrackingHelper.
		// checkPermission(Activity,...) → CheckJNI abort with a Service
		// context). The release above is the part that matters.
		DXR_HW_DBG("on_pause: lens preference released (service context, no Activity)");
		return;
	}
	DXR_HW_DBG("on_pause: forwarding to leia_core_on_pause");
	leia_core_on_pause(cnsdk->core);
}

extern "C" void
leia_cnsdk_on_resume(struct leia_cnsdk *cnsdk)
{
	if (cnsdk != NULL) {
		cnsdk->lifecycle_paused.store(false, std::memory_order_relaxed);
	}
	if (cnsdk == NULL || cnsdk->core == NULL) {
		return;
	}
	if (!leia_core_is_initialized(cnsdk->core)) {
		DXR_HW_DBG("on_resume: skipped (core not initialized yet)");
		return;
	}
	// Counterpart of the release in on_pause (runtime #1039): this session's
	// window is visible again, so re-assert the lens preference NOW rather
	// than waiting for the weave loop's first frame — the vendor arbiter is a
	// refcount and the panel should come back the moment the window does.
	assert_lens_preference(cnsdk, "on_resume");
	if (!cnsdk->host_is_activity) {
		// Out-of-process: see on_pause — the Activity-lifecycle API would
		// abort the service. The re-assert above is the part that matters.
		DXR_HW_DBG("on_resume: lens preference re-asserted (service context, no Activity)");
		return;
	}
	DXR_HW_DBG("on_resume: forwarding to leia_core_on_resume");
	leia_core_on_resume(cnsdk->core);
}

extern "C" bool
leia_cnsdk_is_tracking_cycling(struct leia_cnsdk *cnsdk)
{
	return cnsdk != NULL && cnsdk->tracking_cycling.load(std::memory_order_acquire);
}

extern "C" void
leia_cnsdk_set_eye_tracking_mode(struct leia_cnsdk *cnsdk, uint32_t mode)
{
	if (cnsdk == NULL) {
		return;
	}
	cnsdk->eye_tracking_mode.store(mode, std::memory_order_release);
	DXR_HW_DBG("set_eye_tracking_mode: mode=%u (0=MANAGED,1=MANUAL)", mode);

	// Apply immediately if the core is up; otherwise the face-tracking worker
	// applies the stored mode once it knows the licensing/availability status.
	if (cnsdk->core != NULL && leia_core_is_initialized(cnsdk->core)) {
		apply_eye_tracking_mode(cnsdk);
	}
}

void
leia_cnsdk_set_display_mode_3d(struct leia_cnsdk *cnsdk, bool enable_3d)
{
	if (cnsdk == NULL) {
		return;
	}
	const bool prev = cnsdk->want_3d.exchange(enable_3d, std::memory_order_acq_rel);
	if (prev != enable_3d) {
		U_LOG_W("HW_DBG_CNSDK: runtime requested display mode -> %s", enable_3d ? "3D" : "2D");
		cnsdk->backlight_throttle = 0;
		// Apply NOW, not on the next weave: a mono rendering mode (the reason a
		// runtime asks for 2D) never weaves, so the weave-time toggle would never
		// run and the panel would keep the previous state. On the multi-client
		// backlight tier enable_3d(false) is a bind/unbind vote, synchronous on
		// the calling thread; the request arrives from the app's session thread
		// while the activity is resumed, which is what the bind requires.
		const int want = (enable_3d && get_prop_bool("debug.dxr.leia.backlight", true)) ? 1 : 0;
		if (cnsdk->core != NULL && want != cnsdk->backlight_applied.load(std::memory_order_acquire)) {
			leia_core_enable_3d(cnsdk->core, want != 0);
			cnsdk->backlight_applied.store(want, std::memory_order_release);
			U_LOG_W("HW_DBG_CNSDK: backlight -> %s (mode request)", want ? "3D ON" : "2D OFF");
		}
	}
}

bool
leia_cnsdk_get_hardware_3d_state(struct leia_cnsdk *cnsdk, bool *out_is_3d)
{
	if (cnsdk == NULL || out_is_3d == NULL) {
		return false;
	}
	const int applied = cnsdk->backlight_applied.load(std::memory_order_acquire);
	if (applied < 0) {
		return false;
	}
	*out_is_3d = applied == 1;
	return true;
}

extern "C" bool
leia_cnsdk_get_display_metrics(struct leia_cnsdk *cnsdk,
                               float *out_width_m,
                               float *out_height_m,
                               uint32_t *out_pixel_w,
                               uint32_t *out_pixel_h)
{
	// Worker thread snapshots all four values from the device config
	// once, then sets the atomic. Render thread polls the atomic and
	// reads the cached float/int fields. No per-frame get/release.
	if (cnsdk == NULL ||
	    !cnsdk->display_metrics_cached.load(std::memory_order_acquire)) {
		return false;
	}

	if (out_width_m != NULL) {
		*out_width_m = cnsdk->display_width_m_cached;
	}
	if (out_height_m != NULL) {
		*out_height_m = cnsdk->display_height_m_cached;
	}
	if (out_pixel_w != NULL) {
		*out_pixel_w = cnsdk->display_pixel_w_cached;
	}
	if (out_pixel_h != NULL) {
		*out_pixel_h = cnsdk->display_pixel_h_cached;
	}
	return true;
}

extern "C" bool
leia_cnsdk_get_view_resolution(struct leia_cnsdk *cnsdk,
                               uint32_t *out_view_w,
                               uint32_t *out_view_h,
                               int32_t *out_natural_orientation)
{
	// Per-view (tile) resolution in NATURAL orientation, cached by the worker
	// under display_metrics_cached. Used to derive the 3D view_scale (#518).
	if (cnsdk == NULL ||
	    !cnsdk->display_metrics_cached.load(std::memory_order_acquire)) {
		return false;
	}
	if (cnsdk->view_res_w_cached == 0 || cnsdk->view_res_h_cached == 0) {
		return false;
	}
	if (out_view_w != NULL) {
		*out_view_w = cnsdk->view_res_w_cached;
	}
	if (out_view_h != NULL) {
		*out_view_h = cnsdk->view_res_h_cached;
	}
	if (out_natural_orientation != NULL) {
		*out_natural_orientation = cnsdk->natural_orientation.load(std::memory_order_relaxed);
	}
	return true;
}

extern "C" bool
leia_cnsdk_ensure_face_tracking_started(struct leia_cnsdk *cnsdk)
{
	// Worker thread handles enable + start; this is now a non-blocking
	// status check.
	if (cnsdk == NULL) {
		return false;
	}
	return cnsdk->face_tracking_started.load(std::memory_order_acquire);
}

extern "C" bool
leia_cnsdk_ensure_interlacer(struct leia_cnsdk *cnsdk,
                              VkDevice device,
                              VkPhysicalDevice physDev,
                              VkFormat targetFmt,
                              VkQueue queue,
                              uint32_t queue_family)
{
	if (cnsdk == NULL || cnsdk->core == NULL) {
		return false;
	}
	if (cnsdk->interlacer != NULL) {
		return true;
	}
	// One-shot give-up: once leia_interlacer_vulkan_initialize fails
	// (typically permanently — wrong VkDevice format, no GPU memory,
	// CNSDK lib mismatch), don't keep retrying every frame.
	if (cnsdk->interlacer_init_failed) {
		return false;
	}
	if (!leia_core_is_initialized(cnsdk->core)) {
		return false;
	}

	struct leia_interlacer_init_configuration *ic = leia_interlacer_init_configuration_alloc();
	// Atlas mode: CNSDK accepts the SBS atlas VkImage+View directly per
	// frame via set_interlace_view_texture_atlas, and splits internally.
	// No per-view image management on our side; the DP shrinks
	// substantially. See feature/android-cnsdk-ci for the prior art
	// (CNSDK 0.10.56 used a different API but same architectural idea).
	leia_interlacer_init_configuration_set_use_atlas_for_views(ic, true);
	// Views format = atlas format. Atlas is rendered to UNORM by
	// comp_vk_native_renderer.c, so use UNORM here (audit B2).
	// CNSDK 0.10.x dropped the separate textureFormat param (now just
	// renderTargetFormat + depthStencilFormat).
	//
	// Queue: prefer the runtime's weave queue (CNSDK >= 0.10.77, see the weak
	// declaration at the top of this file). Without it CNSDK finds the first
	// graphics family and submits on index 0 — the APP's queue on Adreno, which
	// is the shared-GSL interleaving of runtime#1905 and the reason every CNSDK
	// submit has to be serialised against the app's by the per-queue lock layer.
	const char *queue_path = "legacy (CNSDK picks family-0/index-0)";
	if (queue != VK_NULL_HANDLE && queue_family != UINT32_MAX &&
	    &leia_interlacer_vulkan_initialize_with_queue != nullptr) {
		cnsdk->interlacer = leia_interlacer_vulkan_initialize_with_queue(
		    cnsdk->core, ic, device, physDev, queue, queue_family,
		    targetFmt, VK_FORMAT_D32_SFLOAT, LEIA_CNSDK_MAX_FRAMES_IN_FLIGHT);
		queue_path = cnsdk->interlacer != NULL
		                 ? "runtime weave queue (initialize_with_queue)"
		                 : "legacy (initialize_with_queue returned NULL: core < 0.10.77)";
	} else if (queue != VK_NULL_HANDLE) {
		queue_path = "legacy (loader has no initialize_with_queue: CNSDK < 0.10.77)";
	}
	if (cnsdk->interlacer == NULL) {
		cnsdk->interlacer = leia_interlacer_vulkan_initialize(
		    cnsdk->core, ic, device, physDev,
		    targetFmt, VK_FORMAT_D32_SFLOAT, LEIA_CNSDK_MAX_FRAMES_IN_FLIGHT);
	}
	leia_interlacer_init_configuration_free(ic);
	if (cnsdk->interlacer != NULL) {
		// Lifecycle (once per interlacer), WARN so it survives into bug reports.
		U_LOG_W("CNSDK interlacer queue: %s — runtime queue %p family %u",
		        queue_path, (void *)queue, (unsigned)queue_family);
	}

	if (cnsdk->interlacer == NULL) {
		U_LOG_W("leia_interlacer_vulkan_initialize returned NULL; giving up (no retries)");
		cnsdk->interlacer_init_failed = true;
		return false;
	}

	// Tell CNSDK the atlas is laid out 2x1 SBS horizontal. This is the
	// default but we set it explicitly so future layout changes
	// (multi-view modes) only have to touch one place.
	leia_interlacer_set_num_tiles(cnsdk->interlacer, 2, 1);
	DXR_HW_DBG("ensure_interlacer: created interlacer=%p (atlas mode, 2x1, targetFmt=%d)",
	           (void *)cnsdk->interlacer, (int)targetFmt);
	return true;
}

#ifdef XRT_OS_ANDROID
/*!
 * Orientation tripwire (runtime#1079).
 *
 * CNSDK decides the DEVICE orientation in
 * `leia/core/android/java/com/leia/sdk/OrientationHelper.java`
 * (`getRealOrientation()`): it reads
 * `context.getSystemService(WINDOW_SERVICE).getDefaultDisplay().getMetrics()`
 * and compares width vs height against `Display.getRotation()`.
 *
 * `Display.getMetrics()` is **window-adjusted** — inside an app's own process it
 * reports the app's window, not the panel. So an app in a portrait-SHAPED
 * multi-window (freeform / split-screen) window on a landscape panel — e.g.
 * 1000x1500 on a 2560x1600 landscape display — makes CNSDK conclude PORTRAIT
 * while the device is physically LANDSCAPE. The core then pushes
 * `SetDeviceOrientation(Portrait)` to the head-tracking service, whose face
 * detector runs the wrong camera/rotation and logs "could not find a face"
 * forever; with no face the weave has no viewer to steer to and the output
 * reads FLAT. The interlacer's own rotation compensation is wrong too.
 *
 * Out-of-process the runtime SERVICE's Context has no window, so its metrics are
 * the panel's — which is exactly why the OOP route was never affected and the
 * in-process route was.
 *
 * There is no client-side fix: the adjustment is applied per PROCESS (a
 * `Context.createDisplayContext()` Context was measured to make no difference on
 * an NP02J), and CNSDK exposes no orientation setter — only
 * `leia_core_get_orientation()`. The real fix belongs in CNSDK:
 * `getRealOrientation()` must use `Display.getRealMetrics()` (or
 * `WindowManager.getMaximumWindowMetrics()`), which is window-independent,
 * and/or CNSDK should expose `leia_core_set_device_orientation()`.
 *
 * Until then this tripwire turns a silent, baffling failure ("tracking just
 * doesn't work in a floating window") into one greppable WARN. It computes the
 * TRUE orientation the same way CNSDK does but from `getRealMetrics()`, and logs
 * only when the two disagree, and only when the disagreement changes.
 */
static int
true_device_orientation_android(JavaVM *vm, jobject ctx)
{
	// Returns a leia_orientation value, or -1 when it cannot be determined.
	if (vm == nullptr || ctx == nullptr) {
		return -1;
	}
	JNIEnv *env = nullptr;
	if (vm->GetEnv((void **)&env, JNI_VERSION_1_6) != JNI_OK || env == nullptr) {
		return -1;
	}

	int result = -1;
	jclass ctx_cls = env->FindClass("android/content/Context");
	jmethodID get_service =
	    ctx_cls != nullptr
	        ? env->GetMethodID(ctx_cls, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;")
	        : nullptr;
	if (get_service == nullptr) {
		env->ExceptionClear();
		return -1;
	}

	jstring svc = env->NewStringUTF("window"); // Context.WINDOW_SERVICE
	jobject wm = env->CallObjectMethod(ctx, get_service, svc);
	env->DeleteLocalRef(svc);
	if (env->ExceptionCheck()) {
		env->ExceptionClear();
		wm = nullptr;
	}
	if (wm != nullptr) {
		jclass wm_cls = env->GetObjectClass(wm);
		jmethodID get_default =
		    wm_cls != nullptr ? env->GetMethodID(wm_cls, "getDefaultDisplay", "()Landroid/view/Display;")
		                      : nullptr;
		jobject disp = get_default != nullptr ? env->CallObjectMethod(wm, get_default) : nullptr;
		if (env->ExceptionCheck()) {
			env->ExceptionClear();
			disp = nullptr;
		}
		if (disp != nullptr) {
			jclass disp_cls = env->GetObjectClass(disp);
			jclass dm_cls = env->FindClass("android/util/DisplayMetrics");
			jmethodID get_real =
			    (disp_cls != nullptr && dm_cls != nullptr)
			        ? env->GetMethodID(disp_cls, "getRealMetrics", "(Landroid/util/DisplayMetrics;)V")
			        : nullptr;
			jmethodID get_rot =
			    disp_cls != nullptr ? env->GetMethodID(disp_cls, "getRotation", "()I") : nullptr;
			jmethodID dm_ctor = dm_cls != nullptr ? env->GetMethodID(dm_cls, "<init>", "()V") : nullptr;
			if (get_real != nullptr && get_rot != nullptr && dm_ctor != nullptr) {
				jobject dm = env->NewObject(dm_cls, dm_ctor);
				env->CallVoidMethod(disp, get_real, dm);
				jfieldID w_fid = env->GetFieldID(dm_cls, "widthPixels", "I");
				jfieldID h_fid = env->GetFieldID(dm_cls, "heightPixels", "I");
				jint rot = env->CallIntMethod(disp, get_rot);
				if (!env->ExceptionCheck() && w_fid != nullptr && h_fid != nullptr) {
					jint w = env->GetIntField(dm, w_fid);
					jint h = env->GetIntField(dm, h_fid);
					// Same decision table as CNSDK's OrientationHelper, but on
					// REAL (window-independent) metrics. Surface.ROTATION_* are
					// 0/1/2/3 == 0/90/180/270 degrees.
					const bool natural_portrait = ((rot == 0 || rot == 2) && h > w) ||
					                              ((rot == 1 || rot == 3) && w > h);
					static const int kPortraitTable[4] = {
					    LEIA_ORIENTATION_PORTRAIT, LEIA_ORIENTATION_LANDSCAPE,
					    LEIA_ORIENTATION_REVERSE_PORTRAIT, LEIA_ORIENTATION_REVERSE_LANDSCAPE};
					static const int kLandscapeTable[4] = {
					    LEIA_ORIENTATION_LANDSCAPE, LEIA_ORIENTATION_PORTRAIT,
					    LEIA_ORIENTATION_REVERSE_LANDSCAPE, LEIA_ORIENTATION_REVERSE_PORTRAIT};
					if (rot >= 0 && rot < 4) {
						result = natural_portrait ? kPortraitTable[rot] : kLandscapeTable[rot];
					}
				} else {
					env->ExceptionClear();
				}
				if (dm != nullptr) {
					env->DeleteLocalRef(dm);
				}
			} else {
				env->ExceptionClear();
			}
			env->DeleteLocalRef(disp);
		}
		env->DeleteLocalRef(wm);
	}
	return result;
}

/*!
 * Panel size in pixels from `Display.getRealMetrics()`, in the device's NATURAL
 * orientation (long edge = height when the device is naturally portrait).
 *
 * Why this exists: the display-processor is asked for panel geometry during
 * `xrt_instance_create_system`, which happens ~80 ms BEFORE the CNSDK worker
 * caches the real device metrics — so the CNSDK path always missed and the DP
 * fell back to compiled-in Lume Pad 2 constants (2560x1600). On any other panel
 * the compositor then sized its atlas for a display that isn't there and
 * presented into a smaller surface, so nothing was visible: a black screen with
 * working audio. Measured on a 1080x2400 phone, 2026-08-26.
 *
 * `getRealMetrics()` is window-independent (unlike the Context's own metrics,
 * see true_device_orientation_android above), so it is correct for a floating
 * window too, and it needs no CNSDK — which is the point.
 *
 * @return true and fills the outputs, or false when they cannot be determined.
 */
static bool
android_panel_px(JavaVM *vm, jobject ctx, uint32_t *out_w, uint32_t *out_h, float *out_w_m, float *out_h_m)
{
	if (vm == nullptr || ctx == nullptr || out_w == nullptr || out_h == nullptr) {
		return false;
	}
	JNIEnv *env = nullptr;
	if (vm->GetEnv((void **)&env, JNI_VERSION_1_6) != JNI_OK || env == nullptr) {
		return false;
	}
	bool ok = false;

	jclass ctx_cls = env->FindClass("android/content/Context");
	jmethodID get_service =
	    ctx_cls != nullptr
	        ? env->GetMethodID(ctx_cls, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;")
	        : nullptr;
	if (get_service != nullptr) {
		jstring name = env->NewStringUTF("window");
		jobject wm = env->CallObjectMethod(ctx, get_service, name);
		env->DeleteLocalRef(name);
		if (wm != nullptr && !env->ExceptionCheck()) {
			jclass wm_cls = env->FindClass("android/view/WindowManager");
			jmethodID get_disp =
			    wm_cls != nullptr ? env->GetMethodID(wm_cls, "getDefaultDisplay", "()Landroid/view/Display;")
			                      : nullptr;
			jobject disp = get_disp != nullptr ? env->CallObjectMethod(wm, get_disp) : nullptr;
			if (disp != nullptr && !env->ExceptionCheck()) {
				jclass disp_cls = env->GetObjectClass(disp);
				jclass dm_cls = env->FindClass("android/util/DisplayMetrics");
				jmethodID get_real =
				    disp_cls != nullptr && dm_cls != nullptr
				        ? env->GetMethodID(disp_cls, "getRealMetrics", "(Landroid/util/DisplayMetrics;)V")
				        : nullptr;
				jmethodID get_rot =
				    disp_cls != nullptr ? env->GetMethodID(disp_cls, "getRotation", "()I") : nullptr;
				jmethodID dm_ctor = dm_cls != nullptr ? env->GetMethodID(dm_cls, "<init>", "()V") : nullptr;
				if (get_real != nullptr && get_rot != nullptr && dm_ctor != nullptr) {
					jobject dm = env->NewObject(dm_cls, dm_ctor);
					env->CallVoidMethod(disp, get_real, dm);
					jfieldID w_fid = env->GetFieldID(dm_cls, "widthPixels", "I");
					jfieldID h_fid = env->GetFieldID(dm_cls, "heightPixels", "I");
					jint rot = env->CallIntMethod(disp, get_rot);
					if (!env->ExceptionCheck() && w_fid != nullptr && h_fid != nullptr) {
						jint w = env->GetIntField(dm, w_fid);
						jint h = env->GetIntField(dm, h_fid);
						// getRealMetrics() reports the CURRENT rotation. Undo it so the
						// caller always sees the natural-orientation panel, which is what
						// CNSDK's PANEL_RESOLUTION_PX reports and what the atlas is sized
						// against.
						if (rot == 1 || rot == 3) {
							jint t = w;
							w = h;
							h = t;
						}
						if (w > 0 && h > 0) {
							*out_w = (uint32_t)w;
							*out_h = (uint32_t)h;
							// Physical size from the real DPI, so Kooima gets the panel
							// it is actually drawing on rather than a Lume Pad's.
							if (out_w_m != nullptr && out_h_m != nullptr) {
								jfieldID xdpi_fid = env->GetFieldID(dm_cls, "xdpi", "F");
								jfieldID ydpi_fid = env->GetFieldID(dm_cls, "ydpi", "F");
								if (xdpi_fid != nullptr && ydpi_fid != nullptr) {
									float xdpi = env->GetFloatField(dm, xdpi_fid);
									float ydpi = env->GetFloatField(dm, ydpi_fid);
									if (xdpi > 1.0f && ydpi > 1.0f) {
										*out_w_m = (float)w / xdpi * 0.0254f;
										*out_h_m = (float)h / ydpi * 0.0254f;
									}
								} else {
									env->ExceptionClear();
								}
							}
							ok = true;
						}
					} else {
						env->ExceptionClear();
					}
					if (dm != nullptr) {
						env->DeleteLocalRef(dm);
					}
				} else {
					env->ExceptionClear();
				}
				env->DeleteLocalRef(disp);
			}
			env->DeleteLocalRef(wm);
		} else {
			env->ExceptionClear();
		}
	}
	return ok;
}

extern "C" bool
leia_cnsdk_get_android_panel_px(uint32_t *out_w, uint32_t *out_h, float *out_w_m, float *out_h_m)
{
	void *vm = g_host_get_android_vm != nullptr ? g_host_get_android_vm() : (void *)android_globals_get_vm();
	void *ctx = g_host_get_android_activity != nullptr ? g_host_get_android_activity()
	                                                   : android_globals_get_activity();
	return android_panel_px((JavaVM *)vm, (jobject)ctx, out_w, out_h, out_w_m, out_h_m);
}

/*!
 * The host process's own files directory (Context.getFilesDir()), "" when it
 * cannot be determined. Attaches the calling thread for the call if needed.
 */
static std::string
android_files_dir(JavaVM *vm, jobject ctx)
{
	std::string dir;
	if (vm == nullptr || ctx == nullptr) {
		return dir;
	}
	JNIEnv *env = nullptr;
	bool attached = false;
	if (vm->GetEnv((void **)&env, JNI_VERSION_1_6) != JNI_OK || env == nullptr) {
		if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK || env == nullptr) {
			return dir;
		}
		attached = true;
	}
	if (env->PushLocalFrame(8) == 0) {
		jclass ctx_cls = env->GetObjectClass(ctx);
		jmethodID get_files = env->GetMethodID(ctx_cls, "getFilesDir", "()Ljava/io/File;");
		jobject file = get_files != nullptr ? env->CallObjectMethod(ctx, get_files) : nullptr;
		if (file != nullptr && !env->ExceptionCheck()) {
			jmethodID get_path =
			    env->GetMethodID(env->GetObjectClass(file), "getAbsolutePath", "()Ljava/lang/String;");
			jstring path = get_path != nullptr ? (jstring)env->CallObjectMethod(file, get_path) : nullptr;
			if (path != nullptr && !env->ExceptionCheck()) {
				const char *c = env->GetStringUTFChars(path, nullptr);
				if (c != nullptr) {
					dir = c;
					env->ReleaseStringUTFChars(path, c);
				}
			}
		}
		if (env->ExceptionCheck()) {
			env->ExceptionClear();
		}
		env->PopLocalFrame(nullptr);
	}
	if (attached) {
		vm->DetachCurrentThread();
	}
	return dir;
}

extern "C" float
leia_cnsdk_nominal_viewing_distance_m(void)
{
	std::call_once(g_vd_once, []() {
		void *vm = g_host_get_android_vm != nullptr ? g_host_get_android_vm() : (void *)android_globals_get_vm();
		void *ctx = g_host_get_android_activity != nullptr ? g_host_get_android_activity()
		                                                   : android_globals_get_activity();
		const std::string dir = android_files_dir((JavaVM *)vm, (jobject)ctx);
		if (!dir.empty()) {
			g_vd_path = dir + "/" LEIA_VD_RECORD_NAME;
		}
		char prop[PROP_VALUE_MAX] = {0};
		float override_mm = 0.0f;
		if (__system_property_get("debug.dxr.leia.nominal_mm", prop) > 0) {
			override_mm = (float)atof(prop);
		}
		const float stored_mm = leia_vd_load(g_vd_path.c_str());
		g_vd_mm = leia_vd_choose(override_mm, stored_mm);
		U_LOG_W("nominal viewing distance: %.1f mm for this process (%s)", g_vd_mm,
		        leia_vd_valid(override_mm) ? "debug.dxr.leia.nominal_mm"
		        : stored_mm > 0.0f         ? "stored by the previous start"
		                                   : "fallback, nothing stored yet");
	});
	return g_vd_mm / 1000.0f;
}


/*
 *
 * External tracking camera — public half.
 *
 */

extern "C" uint32_t
leia_cnsdk_ext_tracking_begin(const struct leia_cnsdk_ext_intrinsics *intr)
{
	// The registry lock is held across the switches (lock order: g_ext_mu ->
	// cnsdk->ext_mu, as in the worker and the feed), so leia_cnsdk_destroy,
	// which unregisters under it, can never free a core mid-switch.
	std::lock_guard<std::mutex> lk(g_ext_mu);
	if (intr != nullptr) {
		g_ext_intr = *intr;
	}
	if (g_ext_depth++ > 0) {
		return 0;
	}
	uint32_t n = 0;
	for (struct leia_cnsdk *c : g_ext_cores) {
		std::lock_guard<std::mutex> lk2(c->ext_mu);
		ext_switch_locked(c, true);
		n += c->ext_in_app.load() ? 1u : 0u;
	}
	return n;
}

extern "C" void
leia_cnsdk_ext_tracking_set_intrinsics(const struct leia_cnsdk_ext_intrinsics *intr)
{
	if (intr == nullptr) {
		return;
	}
	std::lock_guard<std::mutex> lk(g_ext_mu);
	g_ext_intr = *intr;
	for (struct leia_cnsdk *c : g_ext_cores) {
		std::lock_guard<std::mutex> lk2(c->ext_mu);
		c->ext_frames = 0; // the next feed pushes them (ext_frames % 60 == 0)
	}
}

extern "C" void
leia_cnsdk_ext_tracking_end(void)
{
	std::lock_guard<std::mutex> lk(g_ext_mu);
	if (g_ext_depth == 0 || --g_ext_depth > 0) {
		return;
	}
	for (struct leia_cnsdk *c : g_ext_cores) {
		std::lock_guard<std::mutex> lk2(c->ext_mu);
		ext_switch_locked(c, false);
	}
}

/*!
 * Under g_ext_mu + c->ext_mu: the intrinsics @p c's in-app tracker gets for
 * the fed frame. Preferred: the core's tracking camera's CONFIGURED
 * intrinsics, the ones the vendor tracking service is calibrated with, at the
 * tracker's own capture, re-expressed for our frame's field (intr.fov_ratio,
 * leia_scam_track_intrinsics_from_config); only when that camera is the lens
 * we feed. Else the factory block's values from the stereo camera source.
 * Returns true when the config path was taken. Logs a change of source.
 */
static bool
ext_intrinsics_for_core(struct leia_cnsdk *c,
                        const struct leia_cnsdk_ext_intrinsics &intr,
                        int32_t width,
                        int32_t height,
                        struct leia_camera_intrinsics *ci)
{
	ci->width = intr.width;
	ci->height = intr.height;
	ci->fx = intr.fx;
	ci->fy = intr.fy;
	ci->ppx = intr.cx;
	ci->ppy = intr.cy;
	for (int i = 0; i < 8; i++) {
		ci->distortionCoeffs[i] = intr.d[i];
	}
	ci->isMirrored = intr.mirrored ? 1 : 0;
	double k[4];
	const struct leia_camera_intrinsics &t = c->tracking_cam_intr;
	const bool cfg = intr.fov_ratio > 0.0 && c->tracking_cam_intr_ok &&
	                 strncmp(c->tracking_camera_id, intr.lens, sizeof(c->tracking_camera_id)) == 0 &&
	                 leia_scam_track_intrinsics_from_config(t.fx, t.fy, t.ppx, t.ppy, (uint32_t)t.width,
	                                                        (uint32_t)t.height, intr.fov_ratio, (uint32_t)width,
	                                                        (uint32_t)height, k);
	if (cfg) {
		ci->width = width;
		ci->height = height;
		ci->fx = (float)k[0];
		ci->fy = (float)k[1];
		ci->ppx = (float)k[2];
		ci->ppy = (float)k[3];
		for (int i = 0; i < 8; i++) {
			ci->distortionCoeffs[i] = t.distortionCoeffs[i];
		}
	}
	const int src = cfg ? 1 : 2;
	if (src != c->ext_intr_src) {
		c->ext_intr_src = src;
		if (cfg) {
			U_LOG_W("leia ext tracking: core %p in-app intrinsics from the device config's camera \"%.15s\" "
			        "(fx %.1f fy %.1f pp %.1f,%.1f at %dx%d) / field ratio %.4f -> fx %.1f fy %.1f pp %.1f,%.1f at "
			        "%dx%d (factory block said fx %.1f)",
			        (void *)c, c->tracking_camera_id, t.fx, t.fy, t.ppx, t.ppy, t.width, t.height, intr.fov_ratio,
			        ci->fx, ci->fy, ci->ppx, ci->ppy, width, height, intr.fx);
		} else {
			U_LOG_W("leia ext tracking: core %p in-app intrinsics from the FACTORY BLOCK (fx %.1f fy %.1f pp "
			        "%.1f,%.1f): no configured intrinsics for the fed lens \"%.15s\" (core's tracking camera "
			        "\"%.15s\", known=%d, intrinsics=%d, field ratio %.4f)",
			        (void *)c, intr.fx, intr.fy, intr.cx, intr.cy, intr.lens, c->tracking_camera_id,
			        (int)c->tracking_camera_known, (int)c->tracking_cam_intr_ok, intr.fov_ratio);
		}
	}
	return cfg;
}

extern "C" void
leia_cnsdk_ext_tracking_feed(const uint8_t *y, int32_t width, int32_t height, int64_t ts_boottime_ns)
{
	leia_cnsdk_ext_tracking_feed_timed(y, width, height, ts_boottime_ns, nullptr);
}

extern "C" bool
leia_cnsdk_ext_tracking_timed_available(void)
{
	std::lock_guard<std::mutex> lk(g_ext_mu);
	bool any = false;
	for (struct leia_cnsdk *c : g_ext_cores) {
		std::lock_guard<std::mutex> lk2(c->ext_mu);
		if (c->ext_in_app && c->ext_sink != nullptr) {
			if (c->fn_sink_on_image_timed == nullptr) {
				return false;
			}
			any = true;
		}
	}
	return any;
}

extern "C" void
leia_cnsdk_ext_tracking_feed_timed(const uint8_t *y,
                                   int32_t width,
                                   int32_t height,
                                   int64_t ts_boottime_ns,
                                   const struct leia_cnsdk_ext_capture_timing *timing)
{
	if (y == nullptr || width <= 0 || height <= 0) {
		return;
	}
	// Snapshot the sinks (retained), then feed without any lock: detection
	// runs inside on_image and can take hundreds of ms.
	struct fed
	{
		struct leia_shared_camera_sink *sink;
		bool push_intr;
		struct leia_camera_intrinsics ci;
		leia_shared_camera_sink_on_image_timed on_image_timed;
	};
	std::vector<fed> sinks;
	struct leia_cnsdk_ext_intrinsics intr;
	{
		std::lock_guard<std::mutex> lk(g_ext_mu);
		intr = g_ext_intr;
		for (struct leia_cnsdk *c : g_ext_cores) {
			std::lock_guard<std::mutex> lk2(c->ext_mu);
			if (c->ext_in_app && c->ext_sink != nullptr) {
				leia_shared_camera_sink_retain(c->ext_sink);
				// Intrinsics first, then every 60 frames: the sink only accepts
				// them while active, so a single early push can be lost.
				struct leia_camera_intrinsics ci = {};
				const bool cfg = ext_intrinsics_for_core(c, intr, width, height, &ci);
				sinks.push_back({c->ext_sink, (cfg || intr.valid) && (c->ext_frames++ % 60u) == 0, ci,
				                 c->fn_sink_on_image_timed});
			}
		}
	}
	struct leia_image_desc d = {};
	d.data = y;
	d.width = width;
	d.height = height;
	struct leia_timestamp ts = {};
	ts.ms = (double)ts_boottime_ns / 1e6;
	ts.space = LEIA_TIMESTAMP_SPACE_SYSTEM;
	for (const fed &f : sinks) {
		if (leia_shared_camera_sink_is_active(f.sink)) {
			if (f.push_intr) {
				leia_shared_camera_sink_on_intrinsics_change(f.sink, &f.ci);
			}
			if (timing != nullptr && f.on_image_timed != nullptr) {
				// The stamp as the HAL gives it (start of exposure of the first
				// row); the readout direction is left to the device config.
				struct leia_capture_timing ct = {};
				ct.struct_size = (uint32_t)sizeof(ct);
				ct.exposure_ns = timing->exposure_ns;
				ct.rolling_shutter_skew_ns = timing->rolling_shutter_skew_ns;
				ct.timestamp_at = 1;
				ct.readout = 0;
				f.on_image_timed(f.sink, &d, ts, &ct);
			} else {
				leia_shared_camera_sink_on_image(f.sink, &d, ts);
			}
		}
		leia_shared_camera_sink_release(f.sink);
	}
}

extern "C" bool
leia_cnsdk_get_tracking_camera_id(char *out, size_t cap)
{
	if (out == nullptr || cap == 0) {
		return false;
	}
	std::lock_guard<std::mutex> lk(g_ext_mu);
	for (struct leia_cnsdk *c : g_ext_cores) {
		if (c->display_metrics_cached.load(std::memory_order_acquire) && c->tracking_camera_known &&
		    c->tracking_camera_id[0] != '\0') {
			snprintf(out, cap, "%s", c->tracking_camera_id);
			return true;
		}
	}
	return false;
}

extern "C" int
leia_cnsdk_find_stereo_calibration(const char *logical_id, struct leia_scam_served_stereo *out)
{
	std::lock_guard<std::mutex> lk(g_served_mu);
	if (g_served_state != LEIA_CNSDK_SERVED_NONE) {
		return g_served_state; // UNKNOWN or UNSUPPORTED
	}
	// The last entry of an id wins (CNSDK applies the same rule).
	for (auto it = g_served.rbegin(); it != g_served.rend(); ++it) {
		if (logical_id != nullptr && strcmp(it->logical_id, logical_id) == 0) {
			if (out != nullptr) {
				*out = *it;
			}
			return LEIA_CNSDK_SERVED_FOUND;
		}
	}
	return LEIA_CNSDK_SERVED_NONE;
}

extern "C" bool
leia_cnsdk_get_jni(void **out_vm, void **out_ctx)
{
	if (out_vm == nullptr || out_ctx == nullptr) {
		return false;
	}
	void *vm = g_host_get_android_vm != nullptr ? g_host_get_android_vm() : (void *)android_globals_get_vm();
	void *ctx = g_host_get_class_host_context != nullptr ? g_host_get_class_host_context() : nullptr;
	if (ctx == nullptr) {
		ctx = g_host_get_android_activity != nullptr ? g_host_get_android_activity()
		                                             : android_globals_get_activity();
	}
	*out_vm = vm;
	*out_ctx = ctx;
	return vm != nullptr && ctx != nullptr;
}

/*!
 * Re-express a display-center point (meters) from the display's NATURAL
 * orientation frame into the CURRENT held orientation, then apply the residual
 * per-device calibration overrides.
 *
 * CNSDK's faces and eye points arrive in the natural-orientation frame (that's
 * the frame it weaves in); our look-around output must be in the held one.
 *
 * GetRelativeClockwiseAngle(natural, current) is how far the DEVICE FRAME
 * actively turned from natural to current. But we're re-expressing a fixed
 * point's COORDINATES from the natural frame into the current frame, which is
 * the INVERSE (passive) rotation: when a frame turns clockwise by θ, a fixed
 * point's coords in it turn counter-clockwise by θ. So we rotate by
 * GetRelativeClockwiseAngle(current, natural) = (natural - current) steps, each
 * step 90°. z (depth) is orientation-invariant.
 *
 * #ROLL: factored out of leia_cnsdk_get_primary_face so the per-eye path runs
 * the IDENTICAL transform. Applying it to BOTH eye points (rather than to a
 * centre plus a separately-rotated offset) is what keeps the eye VECTOR correct
 * through a device rotation — the vector is just the difference of two points
 * that both went through the same map.
 *
 * @param[in,out] pos    xyz in meters, rewritten in place.
 * @param[out]    steps  Optional: the 90° step count applied, for logging.
 */
//! The quarter turns orient_display_point applies now (0..3).
static int
display_orientation_steps(struct leia_cnsdk *cnsdk)
{
	const int natural = cnsdk->natural_orientation.load(std::memory_order_relaxed);
	const enum leia_orientation cur = leia_core_get_orientation(cnsdk->core);
	int steps = 0;
	if (natural >= 0 && (int)cur >= 0) {
		steps = (((natural - (int)cur) % 4) + 4) % 4; // inverse: (natural - current), × 90°
	}
	return steps;
}

static void
orient_display_point(struct leia_cnsdk *cnsdk, float pos[3], int *out_steps)
{
	const int steps = display_orientation_steps(cnsdk);
	switch (steps) {
	case 1: { float t = pos[0]; pos[0] = -pos[1]; pos[1] = t; break; }  //  90°: (-y,  x)
	case 2: { pos[0] = -pos[0]; pos[1] = -pos[1]; break; }              // 180°: (-x, -y)
	case 3: { float t = pos[0]; pos[0] = pos[1]; pos[1] = -t; break; }  // 270°: ( y, -x)
	default: break;                                                     //   0°: ( x,  y)
	}

	// Residual per-device calibration overrides (all default OFF — the rotation
	// above is the principled mapping). Applied after the rotation.
	if (prop_override("debug.dxr.leia.face_swap_xy", false)) { float t = pos[0]; pos[0] = pos[1]; pos[1] = t; }
	if (prop_override("debug.dxr.leia.face_flip_x", false))  { pos[0] = -pos[0]; }
	if (prop_override("debug.dxr.leia.face_flip_y", false))  { pos[1] = -pos[1]; }
	if (prop_override("debug.dxr.leia.face_flip_z", false))  { pos[2] = -pos[2]; }

	if (out_steps != NULL) {
		*out_steps = steps;
	}
}

//! Log once per distinct disagreement. See true_device_orientation_android().
static void
check_orientation_tripwire(struct leia_cnsdk *cnsdk)
{
	if (cnsdk == nullptr || cnsdk->core == nullptr) {
		return;
	}
	void *vm = g_host_get_android_vm != nullptr ? g_host_get_android_vm() : (void *)android_globals_get_vm();
	void *ctx = g_host_get_class_host_context != nullptr ? g_host_get_class_host_context() : nullptr;
	if (ctx == nullptr) {
		ctx = g_host_get_android_activity != nullptr ? g_host_get_android_activity()
		                                             : android_globals_get_activity();
	}
	const int truth = true_device_orientation_android((JavaVM *)vm, (jobject)ctx);
	if (truth < 0) {
		return;
	}
	const int core_says = (int)leia_core_get_orientation(cnsdk->core);

	static int last_truth = -2, last_core = -2;
	if (truth == last_truth && core_says == last_core) {
		return;
	}
	last_truth = truth;
	last_core = core_says;
	if (truth == core_says) {
		return;
	}
	U_LOG_W("ORIENTATION MISMATCH (#1079): CNSDK core reports %d but the PANEL is %d. "
	        "CNSDK derives this from Display.getMetrics(), which is window-adjusted in an "
	        "app's own process, so a portrait-shaped freeform/split window on a landscape "
	        "panel (or vice-versa) reads wrong. Consequence: the head-tracking service is "
	        "told the wrong orientation, its face detector logs 'could not find a face', and "
	        "with no viewer the weave reads FLAT. Out-of-process (debug.dxr.force_ipc 1) is "
	        "unaffected. Vendor fix: OrientationHelper.getRealOrientation() must use "
	        "Display.getRealMetrics().",
	        core_says, truth);
}
#endif // XRT_OS_ANDROID

// leia_cnsdk_face_poll_counters: every viewer query that asked the core (its
// eye getters, its face getters, or both), and the ones the core answered
// with eyes or a face. A query answered in the no-viewer hold is not a poll.
static std::atomic<uint64_t> g_face_polls{0}, g_face_hits{0};

static void
count_core_poll(bool core_hit)
{
	g_face_polls.fetch_add(1, std::memory_order_relaxed);
	if (core_hit) {
		g_face_hits.fetch_add(1, std::memory_order_relaxed);
	}
}

extern "C" void
leia_cnsdk_face_poll_counters(uint64_t *out_polls, uint64_t *out_faces)
{
	if (out_polls != nullptr) {
		*out_polls = g_face_polls.load(std::memory_order_relaxed);
	}
	if (out_faces != nullptr) {
		*out_faces = g_face_hits.load(std::memory_order_relaxed);
	}
}

/*
 * May the frame listener's latched face still be served (leia_listener_fresh.h)?
 *
 * Expires the latch when the callback has stopped (frame clock) or, unless
 * debug.dxr.leia.listener_expiry=0, when it has delivered no face for
 * LEIA_LISTENER_HIT_MAX_AGE_NS (detection clock). Only the callback can set
 * listener_face_valid, so an expired latch stays expired until the next
 * detection. Called only where the listener would actually be served (the
 * core had nothing), so a tracked viewer pays nothing for it.
 */
static bool
listener_latch_valid(struct leia_cnsdk *cnsdk)
{
	if (!cnsdk->listener_face_valid.load(std::memory_order_acquire)) {
		return false;
	}
	const int64_t now_ns = (int64_t)os_monotonic_get_ns();
	const int64_t frame_ns = cnsdk->listener_frame_ns.load(std::memory_order_relaxed);
	const int64_t hit_ns = cnsdk->listener_hit_ns.load(std::memory_order_relaxed);
	const enum leia_listener_fresh fresh =
	    leia_listener_fresh_check(frame_ns, hit_ns, now_ns, kListenerFrameStaleNs,
	                              g_calib.listener_expiry ? LEIA_LISTENER_HIT_MAX_AGE_NS : 0);
	if (fresh == LEIA_LISTENER_FRESH) {
		return true;
	}
	cnsdk->listener_face_valid.store(false, std::memory_order_release);

	if (fresh == LEIA_LISTENER_STALE_HIT) {
		// One WARN per expiry (the latch stays expired until the next
		// detection, so this is once per lost viewer), at most every 10 s.
		static std::atomic<int64_t> last_warn_ns{0};
		static std::atomic<int> unlogged{0};
		const int64_t last = last_warn_ns.load(std::memory_order_relaxed);
		if (last == 0 || now_ns - last >= 10LL * 1000 * 1000 * 1000) {
			last_warn_ns.store(now_ns, std::memory_order_relaxed);
			U_LOG_W("HW_FACE: no face from the frame listener for %lld ms (limit %lld ms) — "
			        "latched face dropped, viewer lost (%d earlier expiry(ies) not logged)",
			        (long long)((now_ns - hit_ns) / 1000000),
			        (long long)(LEIA_LISTENER_HIT_MAX_AGE_NS / 1000000),
			        unlogged.exchange(0, std::memory_order_relaxed));
		} else {
			unlogged.fetch_add(1, std::memory_order_relaxed);
		}
		return false;
	}

	// The callback itself stopped. One-shot WARN so the first expiry is
	// unmissable in a bug report; recurrences are throttled INFO (this is a
	// per-frame call site, so a repeating WARN would flood the log). NOTE: aux
	// INFO is dropped from the Android hot path, so treat the WARN as the
	// signal and the INFO as a bonus on verbose builds.
	const int64_t age_ns = now_ns - frame_ns;
	static bool warned_once = false;
	if (!warned_once) {
		warned_once = true;
		U_LOG_W("HW_FACE: frame listener stale (%lld ms, limit %lld ms) — "
		        "invalidating latched face, falling back to the nominal viewer",
		        (long long)(age_ns / 1000000), (long long)(kListenerFrameStaleNs / 1000000));
	} else {
		static int stale_dbg = 0;
		if ((stale_dbg++ % 300) == 0) {
			U_LOG_I("HW_FACE: frame listener stale again (%lld ms) — "
			        "latched face invalidated",
			        (long long)(age_ns / 1000000));
		}
	}
	return false;
}

/*
 * The face point (leia_cnsdk_get_primary_face).
 *
 * ask_core = false skips the core's getters (the query is being answered in
 * the no-viewer hold); the frame listener's latch is still read and still
 * expired, it costs no core call. pred_first = the previous order: both the
 * predicted and the non-predicted getter, every time. *out_core_hit = a core
 * getter returned a face.
 */
static bool
primary_face_impl(struct leia_cnsdk *cnsdk,
                  float *out_x,
                  float *out_y,
                  float *out_z,
                  bool ask_core,
                  bool pred_first,
                  bool *out_core_hit)
{
	*out_core_hit = false;
	if (cnsdk == NULL || cnsdk->core == NULL ||
	    !cnsdk->face_tracking_started.load(std::memory_order_acquire)) {
		return false;
	}

	// Query all three face sources. The core's predicted / non-predicted faces
	// are latency-compensated and, crucially, already in DISPLAY-CENTER mm (camera
	// extrinsics applied). The frame-listener detection is raw CAMERA-space
	// posePosition (a fallback for when the core face is empty). The diagnostic is
	// U_LOG_W (WARN) on purpose — aux INFO is dropped from the Android hot path.
#ifdef XRT_OS_ANDROID
	// #1079 tripwire: a wrong core orientation is THE reason face detection dies
	// in a floating window, so check it right where we read the face. It asks
	// the core too, so not in the no-viewer hold.
	if (ask_core) {
		check_orientation_tripwire(cnsdk);
	}
#endif

	// Expire the latch if the frame listener has gone quiet, or has seen nobody
	// for LEIA_LISTENER_HIT_MAX_AGE_NS. Only the callback can set
	// listener_face_valid, so without this the last tuple stays latched once
	// the callback stops firing (#152 L-c), or for the ~27 s the miss counter
	// takes once the face has left, and the DP keeps weaving for an eye that
	// is gone. Invalidating drops us to the no-face path (this function returns
	// false unless the core has a face), and the DP then uses the nominal
	// viewer with is_tracking = false — which is the honest answer, not the
	// stale one.
	const bool lst_ok = listener_latch_valid(cnsdk);
	float lst_pos[3] = {
	    cnsdk->listener_face_x_mm.load(std::memory_order_relaxed),
	    cnsdk->listener_face_y_mm.load(std::memory_order_relaxed),
	    cnsdk->listener_face_z_mm.load(std::memory_order_relaxed),
	};

	float pred_pos[3] = {0, 0, 0};
	float np_pos[3] = {0, 0, 0};
	struct leia_float_slice pred_slice = {pred_pos, 3};
	struct leia_float_slice np_slice = {np_pos, 3};
	// The non-predicted face is the one served (see "Source preference"
	// below); the predicted one is only its stand-in when it is empty. So ask
	// for the non-predicted face first and for the predicted one only then:
	// one core call instead of two whenever a face is there. pred_first keeps
	// the previous two calls (debug.dxr.leia.noface_cache=0).
	bool pred_ok = false;
	bool np_ok = false;
	bool pred_asked = false;
	if (ask_core) {
		if (pred_first) {
			pred_ok = leia_core_get_primary_face(cnsdk->core, pred_slice);
			pred_asked = true;
			np_ok = leia_core_get_non_predicted_primary_face(cnsdk->core, np_slice);
		} else {
			np_ok = leia_core_get_non_predicted_primary_face(cnsdk->core, np_slice);
			if (!np_ok) {
				pred_ok = leia_core_get_primary_face(cnsdk->core, pred_slice);
				pred_asked = true;
			}
		}
	}
	*out_core_hit = pred_ok || np_ok;

	// pred=-1: the predicted face was not asked for (the non-predicted one answered).
	static int dbg = 0;
	if (ask_core && (dbg++ % 60) == 0) {
		U_LOG_W("HW_FACE: listener=%d(%.0f,%.0f,%.0f) pred=%d(%.0f,%.0f,%.0f) nonpred=%d(%.0f,%.0f,%.0f)",
		        (int)lst_ok, lst_pos[0], lst_pos[1], lst_pos[2],
		        pred_asked ? (int)pred_ok : -1, pred_pos[0], pred_pos[1], pred_pos[2],
		        (int)np_ok, np_pos[0], np_pos[1], np_pos[2]);
	}

	// Source preference. This face drives the app's LOOK-AROUND (the runtime's
	// Kooima off-axis projection / rendered parallax), which must follow the
	// user's ACTUAL head — so use the NON-PREDICTED face. The PREDICTED face is
	// latency-compensated for the lenticular and is consumed INTERNALLY by CNSDK
	// for weaving (interlacer.cpp:527 GetPrimaryFace()); using it for rendering
	// would over-compensate the geometry. Both the non-predicted and predicted
	// faces are returned in DISPLAY-CENTER millimeters with the camera extrinsics
	// already applied (same frame as showFacePosition()'s dot). The raw
	// frame-listener detection is the head-tracking service's `posePosition`,
	// which is CAMERA-space (origin at the camera, sensor axes, Y image-down);
	// using it directly skips the extrinsics (the offset + inverted-Y we saw), so
	// it is only a last resort when the core face is genuinely empty.
	// Everything below this point works in DISPLAY-CENTER millimeters. The
	// core's faces already are; the listener's is not, so it gets lifted here
	// rather than downstream (#152 L-c) — mixing the two frames further down
	// was the coordinate-frame bug: the listener value used to flow straight
	// into the shared conversion, which subtracted a camera center that the
	// 0.10.x port had left permanently 0, so the extrinsics were simply never
	// applied and the fallback face carried the camera's offset and an
	// upside-down Y.
	float position[3];
	bool used_nonpred = false;
	if (np_ok) {
		position[0] = np_pos[0]; position[1] = np_pos[1]; position[2] = np_pos[2];
		used_nonpred = true;
	} else if (pred_ok) {
		position[0] = pred_pos[0]; position[1] = pred_pos[1]; position[2] = pred_pos[2];
	} else if (lst_ok) {
		// Camera space -> display-center space. posePosition has its origin at
		// the camera with image axes (Y points DOWN the image), so: flip Y into
		// the display's Y-up convention, then translate by the camera's own
		// offset from the display center. camera_center_*_m is 0 (and
		// camera_extrinsics_ok false) if the device config had no camera 0 — the
		// axis flip is a fixed convention and still applies, the translation
		// just degrades to the pre-fix behaviour. leia_camera::rotation_deg is
		// NOT applied: for a display-plane-mounted front camera it is ~0, and it
		// is logged once at snapshot time so a device where it isn't shows up.
		//
		// We do NOT drop this fallback: under
		// LEIA_FACE_TRACKING_RUNTIME_IN_SERVICE the core's own faces stay empty
		// on this hardware (see the pred=0 note at the top of this file), so the
		// listener is the ONLY face source there — refusing it would kill head
		// tracking outright on the NP02J.
		position[0] = lst_pos[0] + cnsdk->camera_center_x_m * 1000.0f;
		position[1] = -lst_pos[1] + cnsdk->camera_center_y_m * 1000.0f;
		position[2] = lst_pos[2] + cnsdk->camera_center_z_m * 1000.0f;

		static bool listener_fallback_warned = false;
		if (!listener_fallback_warned) {
			listener_fallback_warned = true;
			U_LOG_W("HW_FACE: core face empty — using the frame-listener fallback "
			        "(camera-space -> display-center, extrinsics_ok=%d, "
			        "offset=(%.1f,%.1f,%.1f) mm)",
			        (int)cnsdk->camera_extrinsics_ok,
			        cnsdk->camera_center_x_m * 1000.0f,
			        cnsdk->camera_center_y_m * 1000.0f,
			        cnsdk->camera_center_z_m * 1000.0f);
		}
	} else {
		return false;
	}

	// Display-center millimeters -> meters. NO camera-center subtraction here:
	// every source above is already display-center by construction (#152 L-c).
	float pos_x_m = position[0] / 1000.0f;
	float pos_y_m = position[1] / 1000.0f;
	float pos_z_m = position[2] / 1000.0f;

	// Re-express into the CURRENT held orientation + apply the calibration
	// overrides. Shared with the per-eye path so an eye pair and the face point
	// can never disagree about the frame they are in (#ROLL).
	int steps = 0;
	float pos[3] = {pos_x_m, pos_y_m, pos_z_m};
	orient_display_point(cnsdk, pos, &steps);
	pos_x_m = pos[0];
	pos_y_m = pos[1];
	pos_z_m = pos[2];

	static int oridbg = 0;
	if ((oridbg++ % 120) == 0) {
		U_LOG_W("HW_ORI: natural=%d current=%d steps=%d -> face=(%.3f,%.3f,%.3f)m",
		        cnsdk->natural_orientation.load(std::memory_order_relaxed),
		        (int)leia_core_get_orientation(cnsdk->core), steps, pos_x_m, pos_y_m, pos_z_m);
	}

	(void)used_nonpred;

	if (out_x != NULL) { *out_x = pos_x_m; }
	if (out_y != NULL) { *out_y = pos_y_m; }
	if (out_z != NULL) { *out_z = pos_z_m; }
	return true;
}

extern "C" bool
leia_cnsdk_get_primary_face(struct leia_cnsdk *cnsdk,
                            float *out_x,
                            float *out_y,
                            float *out_z)
{
	if (cnsdk == NULL || cnsdk->core == NULL ||
	    !cnsdk->face_tracking_started.load(std::memory_order_acquire)) {
		return false;
	}
	ensure_calibration_loaded();
	bool core_hit = false;
	const bool ok = primary_face_impl(cnsdk, out_x, out_y, out_z, true, !g_calib.noface_cache, &core_hit);
	count_core_poll(core_hit);
	return ok;
}

/*
 * #ROLL: per-EYE readout.
 *
 * leia_cnsdk_get_primary_face returns a POINT, so the DP had to synthesize the
 * eye pair as point ± (IPD/2, 0, 0) — a constant horizontal vector. That is
 * correct only for a perfectly upright head: roll the head and the true eyes
 * rotate about the face centre, so the rendered pair keeps the full horizontal
 * disparity (should be d·cosθ) and drops the vertical disparity entirely
 * (should be d·sinθ). The runtime's Kooima builds a genuine per-eye off-axis
 * frustum from whatever points it is handed, so the whole defect is here.
 *
 * Sources, in preference order — each returns the eye pair in display-center
 * millimetres, in the NATURAL orientation frame (the same contract as the face
 * accessors), and the caller orients both points together:
 *   1. leia_core_get_lookaround_eyes    — experimental; the pair the Unity /
 *      LeiaViewer path consumes (libleiaSDK-jni exports getLookaroundEyes over
 *      this entry point), i.e. the reference implementation of "correct".
 *   2. leia_core_get_non_predicted_eyes — experimental; the per-eye twin of the
 *      non-predicted face this file already prefers for look-around.
 *   3. listener eyePoints               — deprojected per-eye points from the
 *      frame listener, camera-space (lifted here exactly as the face is).
 *   4. listener face + poseAngle roll   — a point plus a roll angle: synthesize
 *      the pair, but ORIENT the IPD vector instead of forcing it horizontal.
 * Falls through to `false` if none is available, and the DP then keeps today's
 * fixed-horizontal behaviour.
 *
 * Sources 1–2 matter on hardware where the core's own accessors are live;
 * 3–4 matter on the NP02J, where LEIA_FACE_TRACKING_RUNTIME_IN_SERVICE leaves
 * the core's faces empty and the listener is the only source at all (see the
 * pred=0 note earlier in this file). Without 3–4 this fix would be a no-op on
 * exactly the device it was reported against.
 */
extern "C" bool
leia_cnsdk_use_lookaround_eyes(void)
{
	// Re-read periodically rather than latching at first use: this is the A/B
	// switch for the roll fix, and the whole point is to flip it against a LIVE
	// scene and watch the same head movement change. Latching it would force a
	// service restart per flip, which loses the side-by-side. Throttled to every
	// 30th call (~0.5 s at 60 Hz) so the property read stays off the hot path,
	// and only a CHANGE is logged.
	static std::atomic<int> cached{-1};
	static std::atomic<int> throttle{0};
	int v = cached.load(std::memory_order_acquire);
	if (v < 0 || (throttle.fetch_add(1, std::memory_order_relaxed) % 30) == 0) {
		const int fresh = get_prop_bool("debug.dxr.leia.lookaround_eyes", true) ? 1 : 0;
		if (fresh != v) {
			U_LOG_W("HW_EYES: per-eye look-around %s (debug.dxr.leia.lookaround_eyes)",
			        fresh ? "ENABLED" : "DISABLED — using the legacy fixed-horizontal pair");
			cached.store(fresh, std::memory_order_release);
		}
		v = fresh;
	}
	return v != 0;
}

/*
 * The eye pair (leia_cnsdk_get_primary_eyes).
 *
 * ask_core = false skips tiers 1 + 2 (the query is being answered in the
 * no-viewer hold); for everything below them that is the same as the core
 * returning no pair. *out_core_hit = a core getter returned a pair, whether or
 * not the unit / separation gates then served it.
 */
static bool
primary_eyes_impl(
    struct leia_cnsdk *cnsdk, float out_left[3], float out_right[3], bool ask_core, bool *out_core_hit)
{
	*out_core_hit = false;
	if (cnsdk == NULL || cnsdk->core == NULL || out_left == NULL || out_right == NULL ||
	    !cnsdk->face_tracking_started.load(std::memory_order_acquire)) {
		return false;
	}

	float l[3] = {0, 0, 0};
	float r[3] = {0, 0, 0};
	const char *src = NULL;
	// Tier 3's raw eyePoints[2] carry no documented L/R order (field-measured
	// mirrored on NP02J: roll=-176.6 deg with a level head = the pair swapped),
	// so that tier is re-ordered by display X after orientation. Not applied to
	// the measured lookaround pair, whose labeling is the SDK's contract — and
	// which a >90-degree roll would legitimately "invert".
	bool tier3_order_by_x = false;

	// --- 1 + 2: the experimental core accessors --------------------------------
	struct leia_float_slice ls = {l, 3};
	struct leia_float_slice rs = {r, 3};
	if (!ask_core) {
		// No-viewer hold: no core call. Same as "no pair" for what follows.
	} else if (cnsdk->fn_lookaround_eyes != nullptr && cnsdk->fn_lookaround_eyes(cnsdk->core, ls, rs)) {
		src = "lookaround";
	} else if (cnsdk->fn_nonpred_eyes != nullptr && cnsdk->fn_nonpred_eyes(cnsdk->core, ls, rs)) {
		src = "non_predicted";
	}
	*out_core_hit = src != NULL;

	// Unit auto-detect. core.h documents neither mm nor metres for these two,
	// and guessing wrong is a 1000x IPD error — instantly visible but easy to
	// misdiagnose. Decide from the measured separation (a human IPD is ~50-75,
	// so mm reads ~65 and metres reads ~0.065). Everything below is millimetres.
	//
	// NOT decided from one frame. Measured on the NP02J, the reported separation
	// is noisy during acquisition — 6.5 and 30.5 were both observed on single
	// frames whose steady state is 61 — and a transient landing in the METRES
	// band (two momentarily-coincident eye points) would latch a 1000x error for
	// the whole session. So require several CONSECUTIVE frames to agree on the
	// same band before latching; a disagreeing sample resets the run. Until the
	// unit is settled the pair is refused and the caller falls through to the
	// next source, which is the honest state rather than a guessed scale.
	if (src != NULL) {
		const float sep = sqrtf((l[0] - r[0]) * (l[0] - r[0]) + (l[1] - r[1]) * (l[1] - r[1]) +
		                        (l[2] - r[2]) * (l[2] - r[2]));
		if (cnsdk->eyes_unit == 0 && std::isfinite(sep)) {
			const int band = (sep > 30.0f && sep < 100.0f)     ? 1   // mm
			                 : (sep > 0.030f && sep < 0.100f) ? 2   // meters
			                                                  : 0;
			if (band != 0 && band == cnsdk->eyes_unit_candidate) {
				if (++cnsdk->eyes_unit_run >= 10) {
					cnsdk->eyes_unit = band;
					U_LOG_W("HW_EYES: %s eyes report in %s (separation %.4f, "
					        "%d consecutive agreeing samples) — latched",
					        src, band == 1 ? "MILLIMETRES" : "METRES", sep,
					        cnsdk->eyes_unit_run);
				}
			} else {
				cnsdk->eyes_unit_candidate = band;
				cnsdk->eyes_unit_run = band != 0 ? 1 : 0;
			}
		}
		if (cnsdk->eyes_unit == 0) {
			static int unitrej = 0;
			if ((unitrej++ % 120) == 0) {
				U_LOG_W("HW_EYES: %s eyes separation %.4f — units not settled yet, "
				        "falling through to the next source",
				        src, sep);
			}
			src = NULL;
		} else {
			if (cnsdk->eyes_unit == 2) {
				for (int i = 0; i < 3; i++) { l[i] *= 1000.0f; r[i] *= 1000.0f; }
			}
			// Per-frame gate, applied AFTER the unit is known. The same
			// acquisition noise that made single-sample latching unsafe can
			// still emit an occasional degenerate pair mid-session; serving one
			// collapses the stereo for a frame. Reject it and let the next
			// source answer instead.
			const float sep_mm = cnsdk->eyes_unit == 2 ? sep * 1000.0f : sep;
			if (!(sep_mm > 30.0f && sep_mm < 100.0f)) {
				static int seprej = 0;
				if ((seprej++ % 120) == 0) {
					U_LOG_W("HW_EYES: %s eyes transient separation %.1f mm — rejecting "
					        "this frame",
					        src, sep_mm);
				}
				src = NULL;
			} else {
				// Good frame: remember it for the holdover below.
				for (int i = 0; i < 3; i++) {
					cnsdk->eyes_held_l[i] = l[i];
					cnsdk->eyes_held_r[i] = r[i];
				}
				cnsdk->eyes_held_ns = os_monotonic_get_ns();
			}
		}
	}

	// --- 2b: holdover (#211). A bad or absent tier-1/2 frame within the
	// freshness window repeats the last good pair instead of demoting the
	// tier — a one-frame-old correct geometry beats a per-frame pop to the
	// horizontal-synthesized pair and back. Only active once the unit has
	// latched (there is no held pair before that, and the settling phase
	// falling through to the lower tiers is the designed behaviour).
	if (src == NULL && cnsdk->eyes_unit != 0 && cnsdk->eyes_held_ns != 0 &&
	    (os_monotonic_get_ns() - cnsdk->eyes_held_ns) <= 100 * 1000 * 1000) {
		for (int i = 0; i < 3; i++) {
			l[i] = cnsdk->eyes_held_l[i];
			r[i] = cnsdk->eyes_held_r[i];
		}
		src = "held";
	}

	// The listener tiers below serve the listener's latch: expire it first, as
	// the face fallback does (listener_latch_valid). Asked only when no core
	// pair answered. debug.dxr.leia.listener_expiry=0: the raw flag, as before.
	const bool lst_ok =
	    src == NULL && (g_calib.listener_expiry ? listener_latch_valid(cnsdk)
	                                            : cnsdk->listener_face_valid.load(std::memory_order_acquire));

	// --- 3: the frame listener's deprojected eye points ------------------------
	// Camera space -> display-center, the SAME lift the face fallback applies
	// (flip the image-down Y, then translate by the camera's own offset). Kept
	// bit-identical to that path on purpose: any divergence would show up as the
	// eye pair and the face centre disagreeing, which is worse than either.
	if (src == NULL && lst_ok && cnsdk->listener_eyes_valid.load(std::memory_order_relaxed)) {
		l[0] = cnsdk->listener_eye_l_x_mm.load(std::memory_order_relaxed) +
		       cnsdk->camera_center_x_m * 1000.0f;
		l[1] = -cnsdk->listener_eye_l_y_mm.load(std::memory_order_relaxed) +
		       cnsdk->camera_center_y_m * 1000.0f;
		l[2] = cnsdk->listener_eye_l_z_mm.load(std::memory_order_relaxed) +
		       cnsdk->camera_center_z_m * 1000.0f;
		r[0] = cnsdk->listener_eye_r_x_mm.load(std::memory_order_relaxed) +
		       cnsdk->camera_center_x_m * 1000.0f;
		r[1] = -cnsdk->listener_eye_r_y_mm.load(std::memory_order_relaxed) +
		       cnsdk->camera_center_y_m * 1000.0f;
		r[2] = cnsdk->listener_eye_r_z_mm.load(std::memory_order_relaxed) +
		       cnsdk->camera_center_z_m * 1000.0f;
		src = "listener_eyepoints";
		tier3_order_by_x = true;
	}

	// --- 4: listener face point + head roll ------------------------------------
	// Not a real eye measurement, but it carries the one thing the current code
	// throws away. Orient a nominal IPD vector by the reported roll instead of
	// pinning it to +X.
	//
	// Sign: poseAngle is left-handed and camera-space, and we flip the camera's
	// image-down Y into display Y-up above — a handedness flip about the view
	// axis, which negates the roll. debug.dxr.leia.roll_sign inverts it again if
	// a device disagrees, and the applied angle is logged so it can be read off
	// rather than guessed at.
	// The synthetic OFFSET must NOT be rotated by orient_display_point: the
	// detector's poseAngle.z is already display-relative (measured on NP02J:
	// a level head in LANDSCAPE reports poseAngle.z ~ 0, while the camera
	// frame is portrait-natural), so constructing the offset in camera space
	// and then orienting the pair applied the display rotation TWICE —
	// field-measured as roll=105.5 deg (= 15.5 applied + 90 landscape) on a
	// level head. Only the face CENTRE is a camera-space point; the pair is
	// therefore assembled AFTER orientation: centre oriented like every other
	// camera point, offset applied directly in display space.
	float tier4_dx_mm = 0.0f, tier4_dy_mm = 0.0f;
	bool tier4_display_offset = false;
	if (src == NULL && lst_ok && cnsdk->listener_roll_valid.load(std::memory_order_relaxed)) {
		const float fx = cnsdk->listener_face_x_mm.load(std::memory_order_relaxed) +
		                 cnsdk->camera_center_x_m * 1000.0f;
		const float fy = -cnsdk->listener_face_y_mm.load(std::memory_order_relaxed) +
		                 cnsdk->camera_center_y_m * 1000.0f;
		const float fz = cnsdk->listener_face_z_mm.load(std::memory_order_relaxed) +
		                 cnsdk->camera_center_z_m * 1000.0f;
		const float sign = prop_override("debug.dxr.leia.roll_sign", false) ? 1.0f : -1.0f;
		const float detector_roll = sign * cnsdk->listener_roll_rad.load(std::memory_order_relaxed);
		// The detector roll is display-relative on some devices only: add the
		// quarter turn measured against served eye pairs in this orientation
		// (leia_roll_frame.h). setprop debug.dxr.leia.roll_snap 0 = the old
		// behaviour (detector roll as is).
		const float roll = prop_override("debug.dxr.leia.roll_snap", true)
		                       ? leia_roll_frame_apply(&cnsdk->roll_frame, detector_roll,
		                                               display_orientation_steps(cnsdk))
		                       : detector_roll;
		const float half_ipd_mm = 32.5f;
		tier4_dx_mm = half_ipd_mm * cosf(roll);
		tier4_dy_mm = half_ipd_mm * sinf(roll);
		tier4_display_offset = true;
		// Both slots carry the CENTRE; the offset lands after orientation.
		l[0] = fx; l[1] = fy; l[2] = fz;
		r[0] = fx; r[1] = fy; r[2] = fz;
		src = "listener_roll";

		static int rolldbg = 0;
		if ((rolldbg++ % 120) == 0) {
			U_LOG_W("HW_EYES: synthesized from face + roll %.1f deg (sign %+.0f, display-space offset)",
			        roll * 57.2958f, sign);
		}
	}

	if (src == NULL) {
		return false;
	}

	// mm -> m, then orient BOTH points through the identical map. Rotating the
	// two points (rather than a centre plus an offset) is what carries the eye
	// vector correctly through a device rotation.
	for (int i = 0; i < 3; i++) {
		out_left[i] = l[i] / 1000.0f;
		out_right[i] = r[i] / 1000.0f;
	}
	orient_display_point(cnsdk, out_left, NULL);
	orient_display_point(cnsdk, out_right, NULL);
	if (tier3_order_by_x && out_right[0] < out_left[0]) {
		for (int i = 0; i < 3; i++) {
			const float t = out_left[i];
			out_left[i] = out_right[i];
			out_right[i] = t;
		}
	}
	// A MEASURED pair (every tier but the roll fallback): teach the fallback
	// which quarter turn its detector roll is off by in this orientation.
	if (!tier4_display_offset && cnsdk->listener_roll_valid.load(std::memory_order_relaxed)) {
		const float sign = prop_override("debug.dxr.leia.roll_sign", false) ? 1.0f : -1.0f;
		const float measured = atan2f(out_right[1] - out_left[1], out_right[0] - out_left[0]);
		const float detector = sign * cnsdk->listener_roll_rad.load(std::memory_order_relaxed);
		const int steps = display_orientation_steps(cnsdk);
		if (leia_roll_frame_observe(&cnsdk->roll_frame, measured, detector, steps)) {
			// One line per latch (an orientation change or a different offset).
			U_LOG_W("HW_EYES: roll fallback offset latched: %d x 90 deg in orientation step %d "
			        "(measured pair %.1f deg, detector roll %.1f deg)",
			        cnsdk->roll_frame.quarter, steps, measured * 57.2958f, detector * 57.2958f);
		}
	}
	if (tier4_display_offset) {
		out_left[0] -= tier4_dx_mm / 1000.0f;
		out_left[1] -= tier4_dy_mm / 1000.0f;
		out_right[0] += tier4_dx_mm / 1000.0f;
		out_right[1] += tier4_dy_mm / 1000.0f;
	}

	// L/R assignment is CNSDK's, and "left" could mean the viewer's left eye or
	// the left one as the camera sees it — a mirror flip that would invert the
	// stereo. The runtime's convention is eyes[0] = viewer's left = more negative
	// display X, so assert that here and let a device that disagrees be fixed
	// without a rebuild.
	if (prop_override("debug.dxr.leia.eyes_swap_lr", false)) {
		for (int i = 0; i < 3; i++) {
			const float t = out_left[i];
			out_left[i] = out_right[i];
			out_right[i] = t;
		}
	}

	static int eyedbg = 0;
	if ((eyedbg++ % 120) == 0) {
		const float dx = out_right[0] - out_left[0];
		const float dy = out_right[1] - out_left[1];
		U_LOG_W("HW_EYES: src=%s L=(%.3f,%.3f,%.3f) R=(%.3f,%.3f,%.3f) roll=%.1f deg", src,
		        out_left[0], out_left[1], out_left[2], out_right[0], out_right[1], out_right[2],
		        atan2f(dy, dx) * 57.2958f);
	}
	return true;
}

extern "C" bool
leia_cnsdk_get_primary_eyes(struct leia_cnsdk *cnsdk, float out_left[3], float out_right[3])
{
	if (cnsdk == NULL || cnsdk->core == NULL || out_left == NULL || out_right == NULL ||
	    !cnsdk->face_tracking_started.load(std::memory_order_acquire)) {
		return false;
	}
	ensure_calibration_loaded();
	bool core_hit = false;
	const bool ok = primary_eyes_impl(cnsdk, out_left, out_right, true, &core_hit);
	count_core_poll(core_hit);
	return ok;
}

/*
 * The display processor's viewer query: the eye pair, else the face point,
 * with the no-viewer hold (leia_noface_hold.h) in front of the core.
 *
 * With nobody at the panel one query used to cost four core calls that all
 * come back empty (look-around eyes, non-predicted eyes, predicted face,
 * non-predicted face), and the runtime asks several times per woven frame.
 * A query that asked the core, got nothing from any getter and had no other
 * source either now starts a hold of LEIA_NOFACE_HOLD_NS; until it ends the
 * queries skip the core. They still read the frame listener's latch and the
 * held pair (no core call), so nothing but the core's own getters is delayed.
 *
 * Never held: a viewer. With a face the core computes the eyes at call time,
 * so every query that finds one asks again. Not started either when a core
 * getter returned a pair that was then refused (unit not settled, transient
 * separation): the unit latch needs those samples at the rate they come.
 *
 * What the hold leaves as it was:
 *  - the unit latch (eyes_unit_*) counts samples the core RETURNED. A query in
 *    the hold is, for the latch, a query where the core returned no pair:
 *    it neither resets nor advances the run, exactly as before;
 *  - the 100 ms holdover (eyes_held_*) is written only by a good core pair.
 *    The hold starts only from a query that the holdover did NOT answer, so
 *    the held pair is already older than 100 ms (or was never there) when a
 *    hold begins: tracking is declared lost by the same query as before;
 *  - regained tracking is seen by the first query after the hold ends, at
 *    most LEIA_NOFACE_HOLD_NS later than before;
 *  - the weave's own eye read inside the interlacer is not this function.
 */
extern "C" enum leia_cnsdk_viewer
leia_cnsdk_get_viewer(
    struct leia_cnsdk *cnsdk, bool want_eyes, float out_left[3], float out_right[3], float out_face[3])
{
	if (cnsdk == NULL || cnsdk->core == NULL || out_left == NULL || out_right == NULL || out_face == NULL ||
	    !cnsdk->face_tracking_started.load(std::memory_order_acquire)) {
		return LEIA_CNSDK_VIEWER_NONE;
	}
	ensure_calibration_loaded();
	const bool hold_on = g_calib.noface_cache;
	const int64_t hold_ns = hold_on ? LEIA_NOFACE_HOLD_NS : 0;
	const int64_t until_ns = cnsdk->noface_until_ns.load(std::memory_order_relaxed);
	const int64_t now_ns = (int64_t)os_monotonic_get_ns();
	const bool ask_core = !leia_noface_hold_active(until_ns, now_ns, hold_ns);

	bool eyes_hit = false;
	bool face_hit = false;
	enum leia_cnsdk_viewer got = LEIA_CNSDK_VIEWER_NONE;
	if (want_eyes && primary_eyes_impl(cnsdk, out_left, out_right, ask_core, &eyes_hit)) {
		got = LEIA_CNSDK_VIEWER_EYES;
	} else if (primary_face_impl(cnsdk, &out_face[0], &out_face[1], &out_face[2], ask_core, !hold_on,
	                             &face_hit)) {
		got = LEIA_CNSDK_VIEWER_FACE;
	}

	if (ask_core) {
		count_core_poll(eyes_hit || face_hit);
	}
	const int64_t next_ns = leia_noface_hold_next(until_ns, now_ns, ask_core, !(eyes_hit || face_hit),
	                                              got != LEIA_CNSDK_VIEWER_NONE, hold_ns);
	if (next_ns != until_ns) {
		cnsdk->noface_until_ns.store(next_ns, std::memory_order_relaxed);
	}
	return got;
}

// Live 2D/3D A-B toggle: `adb shell setprop debug.dxr.leia.backlight 0|1`.
//   1 (default) → 3D light-field backlight ON.
//   0           → flat 2D (backlight off; the SAME weaved image is shown, so
//                 the user can compare 2D vs 3D and confirm the weave works).
// Re-read every ~30 frames; only call CNSDK when the value actually changes.
static void
apply_backlight_toggle(struct leia_cnsdk *cnsdk)
{
	if (cnsdk == NULL || cnsdk->core == NULL) {
		return;
	}
	if ((cnsdk->backlight_throttle++ % 30) != 0) {
		return;
	}
	int want = get_prop_bool("debug.dxr.leia.backlight", true) ? 1 : 0;
	// The runtime's request_display_mode (a 2D rendering mode, the idle splash of
	// the media player, #64) wins over the default; the prop stays an A/B override
	// that can only force 2D, never re-light a panel the runtime asked to be flat.
	if (!cnsdk->want_3d.load(std::memory_order_acquire)) {
		want = 0;
	}

	// #558 overlay mode: the avatar runs as a backgrounded system overlay over the
	// 2D launcher, so face tracking is lost — MANAGED NoFaceMode would drop the
	// WEAVE to flat 2D (lens may be on but the tiger looks flat) and on_pause would
	// release the lens preference. Force the light-field 3D + NoFaceMode OFF every
	// weave so the tiger stays 3D regardless of face/foreground state. Gated on
	// overlay mode — per-session, from the runtime (the app's manifest flag).
	if (overlay_mode_active()) {
		want = 1;
		leia_core_enable_no_face_mode(cnsdk->core, false);
	}

	// Compare against the instance's APPLIED state: pause/destroy release the
	// preference out-of-band, so a weave after a resume re-asserts it.
	if (want != cnsdk->backlight_applied.load(std::memory_order_acquire)) {
		leia_core_enable_3d(cnsdk->core, want != 0);
		cnsdk->backlight_applied.store(want, std::memory_order_release);
		U_LOG_W("HW_DBG_CNSDK: backlight -> %s (weave)", want ? "3D ON" : "2D OFF");
	}
}

/*!
 * RELEASE this instance's lens preference (runtime #1039). Called from on_pause
 * (window not visible / session end) and destroy (client teardown).
 *
 * ## Why this is a release and not a "force the panel to 2D"
 *
 * The switchable 3D lens is display-global, but on this hardware it is arbitrated
 * by `BacklightMultiClientControlService` as a binder BIND-REFCOUNT: `onBind` /
 * `onRebind` request `MODE_3D`, `onUnbind` — which Android delivers only when the
 * LAST client has disconnected — requests `MODE_2D`. So the service is the OR of
 * every client's vote.
 *
 * `leia_core_enable_3d(false)` on that tier is a pure UNBIND. CNSDK
 * `device::SetBacklightMode` (androidDevice.cpp) takes the multi-client branch
 * first and RETURNS from it — `BaseServiceConnection::Connect(env, false)` →
 * Java `connect(false)` → `context.unbindService(this)`. It never reaches the
 * legacy `BacklightControlService::requestBacklightMode("MODE_2D")` nor
 * `LeiaManagerUtility::SetBacklightMode(false)`, both of which WOULD command the
 * panel globally. (#151's premise that enable_3d(false) "does both at once" was
 * wrong; the `setBacklightMode:false` seen in its trace came from the SERVICE
 * reacting to its refcount hitting zero, not from this process.)
 *
 * That makes one call correct in both directions:
 *   - multi-window: a hidden window drops to refcount N-1, the panel stays 3D
 *     for the sibling that is still weaving;
 *   - last app out: refcount 0, the service itself flattens the panel — which is
 *     stuck-3D-after-close (runtime #563), fixed for free.
 *
 * VENDOR GAP: on a device with no multi-client service, CNSDK falls back to the
 * legacy service / `LeiaManagerUtility`, and there the same call DOES force a
 * global `MODE_2D`. There is no "unbind only" on those tiers, so a release
 * degrades to a global command. Tracked as limitations L2/L3 in the runtime's
 * `docs/roadmap/android-concurrent-multi-app.md` (runtime #1038); multi-window
 * weaving is only claimed on the multi-client tier.
 */
static void
release_lens_preference(struct leia_cnsdk *cnsdk, const char *reason)
{
	if (cnsdk == NULL || cnsdk->core == NULL || !leia_core_is_initialized(cnsdk->core)) {
		return;
	}
	if (cnsdk->backlight_applied.load(std::memory_order_acquire) == 0) {
		return; // already released
	}
	leia_core_enable_3d(cnsdk->core, false);
	cnsdk->backlight_applied.store(0, std::memory_order_release);
	U_LOG_W("HW_DBG_CNSDK: lens preference RELEASED (unbind, refcount--) (%s)", reason);
}

/*!
 * Re-ASSERT this instance's lens preference — the counterpart of
 * @ref release_lens_preference. On the multi-client tier this is a re-bind
 * (refcount++), and the service switches the panel to 3D on the first vote.
 */
static void
assert_lens_preference(struct leia_cnsdk *cnsdk, const char *reason)
{
	if (cnsdk == NULL || cnsdk->core == NULL || !leia_core_is_initialized(cnsdk->core)) {
		return;
	}
	// Re-assert what the RUNTIME wants, not 3D unconditionally: a session whose
	// rendering mode is flat (idle splash) must come back from the picker or a
	// background stint still flat.
	const int want = cnsdk->want_3d.load(std::memory_order_acquire) ? 1 : 0;
	if (cnsdk->backlight_applied.load(std::memory_order_acquire) == want) {
		return; // already asserted
	}
	leia_core_enable_3d(cnsdk->core, want != 0);
	cnsdk->backlight_applied.store(want, std::memory_order_release);
	U_LOG_W("HW_DBG_CNSDK: lens preference ASSERTED (bind, refcount++) (%s)", reason);
}

extern "C" void
leia_cnsdk_set_window_screen_rect(
    struct leia_cnsdk *cnsdk, int32_t x, int32_t y, uint32_t w, uint32_t h, int32_t display_id)
{
	if (cnsdk == NULL) {
		return;
	}
	const bool had = cnsdk->have_window_rect.load(std::memory_order_acquire);
	if (had && cnsdk->window_screen_x.load(std::memory_order_relaxed) == x &&
	    cnsdk->window_screen_y.load(std::memory_order_relaxed) == y &&
	    cnsdk->window_screen_w.load(std::memory_order_relaxed) == (int32_t)w &&
	    cnsdk->window_screen_h.load(std::memory_order_relaxed) == (int32_t)h &&
	    cnsdk->window_display_id.load(std::memory_order_relaxed) == display_id) {
		return; // unchanged — skip the vendor call entirely
	}
	cnsdk->window_screen_x.store(x, std::memory_order_relaxed);
	cnsdk->window_screen_y.store(y, std::memory_order_relaxed);
	cnsdk->window_screen_w.store((int32_t)w, std::memory_order_relaxed);
	cnsdk->window_screen_h.store((int32_t)h, std::memory_order_relaxed);
	cnsdk->window_display_id.store(display_id, std::memory_order_relaxed);
	cnsdk->have_window_rect.store(true, std::memory_order_release);
	// Lifecycle event (a window moved or resized), never per frame.
	U_LOG_W("HW_DBG_CNSDK: window screen rect %d,%d %ux%u display %d (#150/#1033)", x, y, w, h, display_id);
}

extern "C" void
leia_cnsdk_set_panel_size(struct leia_cnsdk *cnsdk, uint32_t panel_w, uint32_t panel_h, int32_t display_id)
{
	if (cnsdk == NULL || panel_w == 0 || panel_h == 0) {
		return;
	}
	(void)display_id;
	const uint32_t pw_old = cnsdk->panel_now_w.exchange(panel_w, std::memory_order_relaxed);
	const uint32_t ph_old = cnsdk->panel_now_h.exchange(panel_h, std::memory_order_relaxed);
	if (pw_old != panel_w || ph_old != panel_h) {
		// Lifecycle event (first report, or a rotation), never per frame.
		U_LOG_W("HW_DBG_CNSDK: panel size (current orientation) %ux%u", panel_w, panel_h);
	}
}

extern "C" void
leia_cnsdk_set_predicted_scanout(struct leia_cnsdk *cnsdk, uint64_t weave_to_scanout_ns)
{
	if (cnsdk == NULL) {
		return;
	}
	// Stored raw, with the instant it was given: the horizon counts from the
	// caller's weave start, which is this call (the runtime makes it right
	// before the weave). The conversion to CNSDK's absolute monotonic target
	// happens at the weave (see leia_cnsdk_weave), not here.
	cnsdk->weave_to_scanout_at_ns.store(os_monotonic_get_ns(), std::memory_order_relaxed);
	cnsdk->weave_to_scanout_ns.store(weave_to_scanout_ns, std::memory_order_relaxed);
}

extern "C" bool
leia_cnsdk_weave(struct leia_cnsdk *cnsdk,
                 VkDevice device,
                 VkPhysicalDevice physDev,
                 VkImage atlas_image,
                 VkImageView atlas_view,
                 uint32_t atlas_width,
                 uint32_t atlas_height,
                 VkFormat targetFmt,
                 uint32_t w,
                 uint32_t h,
                 VkFramebuffer fb,
                 VkImage targetImage,
                 int32_t vp_x,
                 int32_t vp_y,
                 uint32_t vp_w,
                 uint32_t vp_h,
                 VkSemaphore wait_sem,
                 VkSemaphore signal_sem,
                 uint32_t frame_slot)
{
	(void)device; (void)physDev; (void)targetFmt;

	if (cnsdk == NULL || cnsdk->interlacer == NULL) {
		return false;
	}

	// Idle tracking rest: the worker stops tracking after a run with no weave
	// and restarts it once this moves again.
	cnsdk->last_weave_ns.store(os_monotonic_get_ns(), std::memory_order_release);

	// Live 2D/3D A-B toggle for verifying the weave on the panel.
	apply_backlight_toggle(cnsdk);

	DXR_ATRACE("dxr_cnsdk:weave");
	// Calibration knob (B18): flip_input_uv_vertical defaults to true
	// because we assume CNSDK uses GL convention (Y-up) and Vulkan NDC
	// is Y-down. If Lume Pad shows text upside-down, flip via
	// `adb shell setprop debug.dxr.leia.flip_uv 0`.
	ensure_calibration_loaded();
	leia_interlacer_set_flip_input_uv_vertical(cnsdk->interlacer, g_calib.flip_uv);

	// Atlas mode: hand CNSDK the SBS atlas VkImage+View each frame; it
	// splits internally per the 2x1 layout set in ensure_interlacer.
	// CNSDK 0.10.x renamed set_interlace_view_texture_atlas →
	// set_source_views(texture, view, viewIndex, layer); with atlas-for-views
	// enabled, viewIndex 0 / layer 0 designates the whole atlas.
	// (set_shader_debug_mode was removed in 0.10.x.)
	leia_interlacer_vulkan_set_source_views(
	    cnsdk->interlacer, atlas_image, atlas_view, /*viewIndex=*/0, /*layer=*/0);
	leia_interlacer_set_source_views_size(
	    cnsdk->interlacer, (int32_t)atlas_width, (int32_t)atlas_height,
	    /*isHorizontalViews=*/true);

	// XR_DXR_display_zones (#568): confine the interlace to the canvas sub-rect
	// (e.g. the avatar's bottom-75% band). CNSDK splits placement and phase into
	// TWO decoupled knobs:
	//   * set_viewport(posX,posY,w,h)         — where the output lands in the
	//                                            render-target (pixel placement).
	//   * set_viewport_screen_position(x,y)   — the origin ON THE SCREEN that the
	//                                            lenticular interlace PHASE is
	//                                            referenced to (default 0,0).
	// The render-target viewport alone does NOT re-reference the phase, so a band
	// drawn 25% down weaves at the full-panel phase → the 3D registers shifted
	// (#53). Set BOTH: the viewport for placement, the screen position so the
	// phase tracks the band's panel origin. This is the CNSDK analog of the
	// desktop SR SDK auto-folding vpX/vpY from the single D3D viewport. Set both
	// explicitly each frame (band OR full target) so a prior frame's offset never
	// leaks. A/B: `setprop debug.dxr.leia.zonephase 0` reverts to the (shifted)
	// pre-#53 phase for on-device comparison; 1 (default) applies the fix.
	const bool zonephase = prop_override("debug.dxr.leia.zonephase", true);
	// Per-window base origin (#150 / runtime#1033): where THIS window sits on the
	// panel, in current-orientation screen pixels. Zone rects are relative to the
	// render target, i.e. to the window — so the screen position the phase is
	// referenced to is window origin + zone offset. Until the runtime reports a
	// rect (older runtime, single full-screen window) the base is (0,0) and every
	// line below is bit-identical to the pre-#150 behaviour.
	//
	// NOTE this is why the old "reset to (0,0) on a full-target frame" is gone: a
	// full-target frame in a MOVED window is exactly the case that needs a real
	// origin, and zeroing it there is what collapsed the 3D in the right-hand
	// window of a side-by-side pair.
	const bool have_win = cnsdk->have_window_rect.load(std::memory_order_acquire);
	const int32_t win_x = have_win ? cnsdk->window_screen_x.load(std::memory_order_relaxed) : 0;
	const int32_t win_y = have_win ? cnsdk->window_screen_y.load(std::memory_order_relaxed) : 0;
	if (vp_w > 0u && vp_h > 0u) {
		leia_interlacer_set_viewport(cnsdk->interlacer, vp_x, vp_y,
		                             (int32_t)vp_w, (int32_t)vp_h);
		const int32_t sp_x = win_x + (zonephase ? vp_x : 0);
		const int32_t sp_y = win_y + (zonephase ? vp_y : 0);
		leia_interlacer_set_viewport_screen_position(cnsdk->interlacer, sp_x, sp_y);
		/*
		 * #206: publish the ABSOLUTE predicted scanout time for THIS weave.
		 *
		 * The runtime gives us a DURATION (the measured weave->scanout
		 * residual). CNSDK wants an absolute CLOCK_MONOTONIC target, and
		 * computes `delay = target - now` itself at the moment it fetches the
		 * face. So the conversion must happen HERE, at the weave — not when
		 * the runtime handed the duration over. Any latency between the two
		 * would be subtracted from the horizon, and a shortened horizon looks
		 * like a BETTER measurement while making prediction worse: the same
		 * failure shape as predicting 40 ms ahead of a 29 ms reality.
		 *
		 * Delta form also means we need not reconcile clock domains: CNSDK's
		 * face timestamps are CLOCK_BOOTTIME (~2h49m from CLOCK_MONOTONIC on
		 * this pad), but the offset cancels in its own subtraction, so we
		 * publish plain monotonic.
		 *
		 * 0 = the runtime has no trusted measurement; publish nothing and let
		 * CNSDK keep facePredictLatencyMs.
		 */

		// #53 diagnostic: re-log whenever the band/phase changes (covers the live
		// `debug.dxr.leia.zonephase` A/B toggle) — one WARN per distinct state.
		static int32_t last_vpx = INT32_MIN, last_vpy = INT32_MIN;
		static int32_t last_spx = INT32_MIN, last_spy = INT32_MIN;
		if (vp_x != last_vpx || vp_y != last_vpy || sp_x != last_spx || sp_y != last_spy) {
			last_vpx = vp_x; last_vpy = vp_y; last_spx = sp_x; last_spy = sp_y;
			U_LOG_W("HW_DBG_CNSDK: weave band %d,%d %ux%u screen-pos %d,%d (zonephase=%d) target %ux%u (#53)",
			        vp_x, vp_y, vp_w, vp_h, sp_x, sp_y, (int)zonephase, w, h);
		}
	} else {
		// Screen-position origin: what CNSDK actually wants, and the one case
		// that still needs compensating.
		//
		// `leia_interlacer_set_viewport_screen_position` is documented to take
		// ANDROID TOP-LEFT screen pixels in the CURRENT orientation, and CNSDK
		// performs the bottom-origin conversion ITSELF — interlacer.cpp,
		// "Convert to the shader space (GL convention)":
		//     viewportOrigin.y = displayResNatural.y - viewportSize.y - viewportOrigin.y
		// A published window rect must therefore be passed THROUGH unmodified.
		// The zone branch above does exactly that (`sp_y = win_y + vp_y`, no
		// inverse) and was eyeball-verified correct in freeform/inset windows
		// (runtime#1074).
		//
		// #227: the pre-applied inverse below is consequently a DOUBLE conversion
		// wherever the rect is truthful. Its one legitimate job is compensating a
		// client that publishes NO rect while actually sitting under a top inset:
		// we then default to (0,0), CNSDK anchors the pattern at the panel top,
		// and the window really is `panel_h - h` rows lower — the "two bugs
		// cancelling" case #165/#173 found on the browser's pre-geometry-feed
		// builds. Keying the compensation on `win_y != 0` (browser#128, v2.6.6)
		// narrowed it but kept it firing on a client that TRUTHFULLY reports y=0
		// for a window shorter than the panel: a genuinely top-anchored window got
		// anchored at the BOTTOM instead, a (panel_h - h)-row vertical offset =
		// horizontal phase error on the slanted lenticular. Fullscreen and
		// full-height windows never showed it (the `h < panel_h_now` guard below),
		// which is why it survived this long.
		//
		// So the rule is about the PRESENCE of a rect, not its value: a published
		// rect is authoritative whatever its y, zero included. The inverse
		// survives only for rect-less clients — older runtimes, and out-of-process
		// clients whose rect never crosses IPC (runtime#1090). Since runtime#1372
		// the hosted MonadoView publishes its own rect too, so every in-process
		// client is on the trusted path.
		//
		// A/B: `setprop debug.dxr.leia.origin_compat 0` switches the RECT-LESS
		// path off as well — a client with no rect is then taken at its default
		// (0,0) face value. 1 (the default) keeps the compensation there. Neither
		// value affects a client that publishes a rect; that path is now trusted
		// unconditionally.
		int32_t sp_y = win_y;
		const bool trust_origin =
		    have_win || !prop_override("debug.dxr.leia.origin_compat", true);
		if (trust_origin) {
			static int32_t trust_last = INT32_MIN;
			if (win_y != trust_last) {
				trust_last = win_y;
				U_LOG_W("HW_DBG_CNSDK: #128 trusting reported origin y=%d (no inverse)", win_y);
			}
		} else {
			uint32_t pw = 0, ph = 0;
			if (leia_cnsdk_get_display_metrics(cnsdk, NULL, NULL, &pw, &ph) && pw != 0 && ph != 0) {
				const uint32_t panel_long = pw > ph ? pw : ph;
				const uint32_t panel_short = pw > ph ? ph : pw;
				/*
				 * #173 follow-up: "which panel dimension is the height" is a
				 * property of the PANEL's current orientation, NOT of the
				 * window's aspect. Testing `h > w` asks the window, so a
				 * portrait-SHAPED window on a landscape panel (NP02J: a
				 * 1200x1600 window on a 2560x1600 panel) picked panel_long
				 * 2560 and produced sp_y = 2560-1600-0 = 960 where the correct
				 * value is 1600-1600-0 = 0. A 960-row vertical offset on a
				 * SLANTED lenticular is a horizontal phase error, and it landed
				 * on half a period: exactly inverted eyes. Fullscreen apps
				 * (2560x1600, w > h) classified correctly and were unaffected,
				 * which is why only windowed apps showed it.
				 */
				/*
				 * CNSDK's metrics are ORIENTATION-INDEPENDENT (it reports the
				 * native portrait panel, 1600x2560 on NP02J, even when the
				 * device is in landscape), so neither pw/ph nor the window's
				 * aspect can tell us which dimension is "height" right now.
				 *
				 * The window's own screen rect can: it must FIT the panel. A
				 * window whose right edge exceeds panel_short cannot be on a
				 * portrait panel, so the panel is landscape (and vice versa).
				 * Avatar on NP02J is the case that exposed this: x=680 w=1200
				 * -> right edge 1880 > 1600, so landscape, panel_h_now = 1600,
				 * sp_y = 1600-1600-0 = 0. The window-aspect test said
				 * "portrait" (1600 > 1200) and produced 960 instead.
				 */
				const uint32_t rt_panel_h = cnsdk->panel_now_h.load(std::memory_order_relaxed);
				uint32_t panel_h_now;
				if (rt_panel_h != 0) {
					// Ground truth: the runtime reports the panel in the
					// display's CURRENT orientation. Always prefer it.
					panel_h_now = rt_panel_h;
				} else if (win_x + (int32_t)w > (int32_t)panel_short) {
					panel_h_now = panel_short; // too wide to be a portrait panel
				} else if (win_y + (int32_t)h > (int32_t)panel_short) {
					panel_h_now = panel_long; // too tall to be a landscape panel
				} else {
					// Older runtime with no panel-size slot AND a window small
					// enough to fit either orientation. Nothing here can
					// disambiguate, so keep the historical behaviour rather
					// than invent a new guess.
					panel_h_now = (h > w) ? panel_long : panel_short;
				}
				static bool pm_logged = false;
				if (!pm_logged) {
					pm_logged = true;
					U_LOG_W("HW_DBG_CNSDK: #205fix cnsdk panel %ux%u (orientation-blind) win %ux%u at "
					        "%d,%d -> panel_h_now %u (source: %s)",
					        pw, ph, w, h, win_x, win_y, panel_h_now,
					        rt_panel_h != 0 ? "runtime panel size" : "window-fit inference");
				}
				if (h < panel_h_now) {
					sp_y = (int32_t)panel_h_now - (int32_t)h - win_y;
					static int32_t sp_last = INT32_MIN;
					if (sp_y != sp_last) {
						sp_last = sp_y;
						U_LOG_W("HW_DBG_CNSDK: #165/#173 %s window y %d -> bottom-origin %d "
						        "(panel_h_now %u, vp_h %u)",
						        (h > w) ? "portrait" : "landscape", win_y, sp_y,
						        panel_h_now, h);
					}
				}
			}
		}
		leia_interlacer_set_viewport(cnsdk->interlacer, 0, 0, (int32_t)w, (int32_t)h);
		leia_interlacer_set_viewport_screen_position(cnsdk->interlacer, win_x, sp_y);
		// One WARN per distinct window phase — the line the side-by-side PoC greps
		// to prove each satellite weaves at its own origin. Never per frame.
		static int32_t last_wx = INT32_MIN, last_wy = INT32_MIN;
		if (win_x != last_wx || win_y != last_wy) {
			last_wx = win_x; last_wy = win_y;
			U_LOG_W("HW_DBG_CNSDK: weave full-target screen-pos %d,%d target %ux%u (#150)",
			        win_x, win_y, w, h);
		}
	}

	{
		/*
		 * Compute and report the horizon INDEPENDENTLY of whether the
		 * CNSDK sink exists. The publisher half of this chain (runtime
		 * measures -> plug-in converts at weave time) is verifiable on a
		 * STOCK core, where `fn_set_predicted_scanout` is null because the
		 * experimental API is not in a shipping CNSDK yet.
		 *
		 * Gating the log on the sink made "the chain is broken" and "the
		 * chain works but the core has no sink" produce identical output —
		 * nothing — which is the silent-failure shape this whole feature
		 * exists to remove. Now the log always names which case it is.
		 */
		const uint64_t residual_ns =
		    cnsdk->weave_to_scanout_ns.load(std::memory_order_relaxed);
		if (residual_ns != 0) {
			// The horizon counts from the instant the runtime handed it over
			// (its weave start), not from here: the two are 0.1-1 ms apart and
			// that gap varies, which showed up as jitter in the spacing of
			// consecutive targets (CNSDK reads the refresh rate off that
			// spacing). A hand-over older than 50 ms is not this weave's:
			// count from now, as before.
			const int64_t now_ns = (int64_t)os_monotonic_get_ns();
			const int64_t at_ns = cnsdk->weave_to_scanout_at_ns.load(std::memory_order_relaxed);
			const int64_t from_ns = at_ns != 0 && now_ns - at_ns >= 0 && now_ns - at_ns < 50000000LL ? at_ns : now_ns;
			const int64_t target_ns = from_ns + (int64_t)residual_ns;
#if defined(leia_interlacer_set_predicted_scanout_ns_VERSION)
			if (cnsdk->fn_set_predicted_scanout != nullptr) {
				cnsdk->fn_set_predicted_scanout(cnsdk->interlacer, target_ns);
			}
#endif
			// One WARN when the horizon has moved 3 ms or more from the last
			// one logged, and at most one every 5 s: lifecycle-rate, never per
			// frame (a horizon that sits on a millisecond boundary logged on
			// most frames; one that alternates 21 / 24 ms with the weave's
			// start in the period logged 3-8 lines a second).
			static int64_t s_last_ms = INT64_MIN, s_last_log_ns = 0;
			const int64_t ms = (int64_t)(residual_ns / 1000000ULL);
			if (s_last_ms == INT64_MIN ||
			    ((ms - s_last_ms >= 3 || s_last_ms - ms >= 3) && now_ns - s_last_log_ns >= 5000000000LL)) {
				s_last_ms = ms;
				s_last_log_ns = now_ns;
				U_LOG_W("#206: weave-time horizon %lld ms (target %lld) -> %s",
				        (long long)ms, (long long)target_ns,
#if defined(leia_interlacer_set_predicted_scanout_ns_VERSION)
				        cnsdk->fn_set_predicted_scanout != nullptr
#else
				        false
#endif
				            ? "PUBLISHED to CNSDK"
				            : "sink ABSENT (stock core; publisher half verified)");
			}
		}
	}

	DXR_HW_DBG_ONCE("weave: first do_post_process atlas=%ux%u target=%ux%u",
	                atlas_width, atlas_height, w, h);
	// runtime#1073 L11 — hand CNSDK the caller's GPU dependencies instead of
	// pre-synchronising on the CPU.
	//
	//   wait_sem   → `imageAvailableSemaphore`. CNSDK stores it and attaches it
	//                to the submit whose command buffer samples the source views
	//                (interlacer.cpp DoPostProcess → ApplyInterlacing →
	//                CRendererVulkan::Apply2DEffect, applied at `currentPass ==
	//                0`). Our single-layer atlas setup takes exactly that path:
	//                `mLayerCount == 1` skips layer compositing, so the interlace
	//                pass IS pass 0 and the wait is honoured on the submit that
	//                reads the atlas. Verified against CNSDK main.
	//   signal_sem → `renderFinishedSemaphore`, signalled by the final pass
	//                (interlace when the debug GUI is hidden, which is always
	//                here). Lets the post-weave alpha gate order itself after the
	//                weave without a device-wide idle.
	//
	// Both are optional: NULL keeps the pre-L11 "caller already synchronised"
	// behaviour, which is what the fallback paths still use.
	//
	// currentFrame = the caller's in-flight slot (runtime#2905). CNSDK waits for
	// that slot's previous weave before rewriting the slot's uniforms, descriptor
	// set and command buffer; a constant 0 made every weave wait for the one
	// before it, one weave in flight however deep the caller's ring was.
	if (frame_slot >= LEIA_CNSDK_MAX_FRAMES_IN_FLIGHT) {
		frame_slot = 0;
	}
	leia_interlacer_vulkan_do_post_process(
	    cnsdk->interlacer, w, h, false, fb, targetImage, NULL,
	    wait_sem, signal_sem, (int32_t)frame_slot);

	/*
	 * #1394 — read CNSDK's verdict for THIS frame, right here.
	 *
	 * The flag is reset at the top of every Vulkan DoPostProcess, so it is only
	 * meaningful in the window between `do_post_process` returning and the next
	 * weave starting, on this thread. Anywhere else it is a different frame's
	 * answer.
	 *
	 * We do NOT retry, and we deliberately leave the #206 horizon publish above
	 * where it is: the interlacer consumes the horizon DURING the weave, and a
	 * horizon consumed by a dropped frame leaves no lasting state behind
	 * (confirmed with the CNSDK side). What must not happen is the frame being
	 * PRESENTED — that is what the DP forwards to the compositor.
	 */
	cnsdk->last_weave_dropped = false;
	if (cnsdk->fn_get_last_weave_result != nullptr) {
		const bool weave_ok = cnsdk->fn_get_last_weave_result(cnsdk->interlacer) != 0;
		const int64_t now_ns = (int64_t)os_monotonic_get_ns();
		const int64_t log_period_ns = 5LL * 1000LL * 1000LL * 1000LL;
		if (!weave_ok) {
			cnsdk->last_weave_dropped = true;
			cnsdk->weave_drop_total++;
			/*
			 * Log the START of a run, not every drop and not on a clock.
			 *
			 * A pure time throttle hides exactly the evidence it carries:
			 * measured on the pad, a second failure 689 ms after the first
			 * produced no line at all, and the pairing between a vendor
			 * failure and the frame it cost became unreadable. Every
			 * measured occurrence so far has run length 1, so a run-keyed
			 * line is one line per occurrence.
			 *
			 * The case a throttle does defend against is drop/good
			 * alternation at frame rate, where every drop starts a run — so
			 * the first kDropVerboseRuns runs log unconditionally and the
			 * rest fall back to one line per 5 s. The line count therefore
			 * tracks RUNS, not drops; the totals are in the line.
			 */
			if (cnsdk->weave_drop_run == 0) {
				cnsdk->weave_drop_runs++;
				const bool verbose = cnsdk->weave_drop_runs <= kDropVerboseRuns;
				if (verbose || now_ns - cnsdk->weave_drop_last_log_ns > log_period_ns) {
					cnsdk->weave_drop_last_log_ns = now_ns;
					/*
					 * The help text must NOT quote the vendor's own log
					 * literals: a bare grep for them over a logcat then
					 * matches our line too and double-counts the cause
					 * (29 phantom timeouts in the first hardware arm).
					 */
					U_LOG_W("#1394: CNSDK DROPPED a weave — frame discarded, not "
					        "presented (run %llu, %llu dropped in total). See the "
					        "LeiaSDK [Weave] line above for the cause.%s",
					        (unsigned long long)cnsdk->weave_drop_runs,
					        (unsigned long long)cnsdk->weave_drop_total,
					        cnsdk->weave_drop_runs == kDropVerboseRuns
					            ? " Further lines are rate-limited to one per 5 s."
					            : "");
				}
			}
			cnsdk->weave_drop_run++;
		} else if (cnsdk->weave_drop_run != 0) {
			const unsigned long long k = (unsigned long long)cnsdk->weave_drop_run;
			cnsdk->weave_drop_run = 0;
			/*
			 * WARN and not INFO: the compositor drops aux INFO from the frame
			 * path, so an INFO would be in the source and absent from the one
			 * log a bug report carries. This is the line that makes a single
			 * drop observable per occurrence.
			 *
			 * Carries the SAME verbose-then-throttle budget as the run-start
			 * line, on the same run counter, so the two stay PAIRED. Without it,
			 * drop/good alternation at frame rate would make this per-frame,
			 * which the logging rules forbid outright.
			 */
			if (cnsdk->weave_drop_runs <= kDropVerboseRuns ||
			    now_ns - cnsdk->weave_drop_last_rec_ns > log_period_ns) {
				cnsdk->weave_drop_last_rec_ns = now_ns;
				U_LOG_W("#1394: weave recovered after %llu dropped frame(s) (run %llu)", k,
				        (unsigned long long)cnsdk->weave_drop_runs);
			}
		}
	}
	return true;
}

extern "C" bool
leia_cnsdk_overlay_2d_available(struct leia_cnsdk *cnsdk)
{
	return cnsdk != nullptr && cnsdk->fn_set_overlay_2d != nullptr;
}

bool
leia_cnsdk_set_overlay_2d(struct leia_cnsdk *cnsdk,
                          VkImageView view,
                          VkFormat format,
                          uint32_t width,
                          uint32_t height,
                          float strength,
                          bool layer_unchanged)
{
	if (cnsdk == nullptr || cnsdk->fn_set_overlay_2d == nullptr || cnsdk->interlacer == nullptr) {
		return false;
	}
	return cnsdk->fn_set_overlay_2d(cnsdk->interlacer, view, (VkFormatInt)format, (int32_t)width, (int32_t)height,
	                                strength, layer_unchanged ? 1 : 0) != 0;
}

bool
leia_cnsdk_last_weave_dropped(struct leia_cnsdk *cnsdk)
{
	// Plain read: written by leia_cnsdk_weave on the weave thread and read by
	// the DP on that same thread, between the two weaves. No cross-thread
	// visibility to establish, so no atomic.
	return cnsdk != NULL && cnsdk->last_weave_dropped;
}
