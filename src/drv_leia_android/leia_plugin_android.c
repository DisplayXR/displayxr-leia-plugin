// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Android variant of the Leia plug-in entry point.
 *
 * Mirrors @ref leia_plugin.c (Windows/SR) but wraps CNSDK instead of
 * the SR SDK. Builds into `libdxrp050_leia_cnsdk.so`, shipped in the
 * runtime APK's `jniLibs/<ABI>/` and discovered by the runtime's
 * `target_plugin_loader.c` Android branch (PR #309 / commit c96c93ce8).
 *
 * Differences from the Windows plug-in:
 *   - No `probe()` registry/EDID check — the CNSDK device is the only
 *     thing this plug-in supports, so probe always succeeds.
 *   - Only `create_dp_vk` is non-NULL (Android has no D3D/Metal/GL
 *     compositor path today, and CNSDK is Vulkan-only).
 *   - `get_display_info` returns Lume Pad 2 defaults; CNSDK-derived
 *     metrics surface lazily via the DP's `get_display_dimensions` /
 *     `get_display_pixel_info` calls once the async core init completes.
 *
 * @author leaiss
 * @ingroup drv_leia_android
 */

#include "xrt/xrt_plugin.h"
#include "vk/vk_helpers.h" // sizeof(struct vk_bundle) fingerprint (#1243)
#include "xrt/xrt_results.h"
#include "xrt/xrt_device.h"

#include "util/u_device.h"
#include "util/u_logging.h"

#include "leia_cnsdk.h"
#include "leia_display_processor_cnsdk.h"
#include "leia_stereo_camera_android.h"

#if defined(XRT_PLUGIN_HOST_HAS_ANDROID_CAMERA_ACCESS) && defined(XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA)
#include "leia_camera_access_gate.h"
_Static_assert(LEIA_CAG_UNKNOWN == XRT_PLUGIN_ANDROID_CAMERA_ACCESS_UNKNOWN, "camera access answers");
_Static_assert(LEIA_CAG_ALLOWED == XRT_PLUGIN_ANDROID_CAMERA_ACCESS_ALLOWED, "camera access answers");
_Static_assert(LEIA_CAG_WAITING == XRT_PLUGIN_ANDROID_CAMERA_ACCESS_WAITING, "camera access answers");
_Static_assert(LEIA_CAG_DENIED == XRT_PLUGIN_ANDROID_CAMERA_ACCESS_DENIED, "camera access answers");
#endif

#include <math.h>
#include <stddef.h>


/*
 *
 * Minimal HMD device (no SR SDK probe — Lume Pad 2 hardcoded defaults).
 *
 */

struct leia_android_hmd
{
	struct xrt_device base;
};

// #518: per-view (tile) 3D scale baseline for the Lume Pad 2 / nubia NP02J golden
// config: panel 1600x2560, tile (VIEW_RESOLUTION_PX) 1200x1920 -> 0.75 on BOTH
// axes. The rendering modes + display_info are set at xrCreateInstance, BEFORE the
// async CNSDK device config is available, so a fixed baseline is needed; the worker
// reads the live VIEW_RESOLUTION_PX and logs it so the baseline can be confirmed
// on-device.
//
// The baseline is carried as a RATIO, not as the golden tile's pixel dims. The tile
// is device-intrinsic, so tile pixels from one panel are meaningless on another: on
// the 1080x2400 LPD-20W phone the old tile-pixel math produced 0.80x1.00 and sized
// the atlas from a tile belonging to a different display. The ratio is orientation-
// symmetric, so it also needs no natural-orientation correction.
#define LEIA_BASELINE_TILE_RATIO 0.75f

static void
leia_android_hmd_destroy(struct xrt_device *xdev)
{
	struct leia_android_hmd *hmd = (struct leia_android_hmd *)xdev;
	u_device_free(&hmd->base);
}

static xrt_result_t
leia_android_hmd_get_tracked_pose(struct xrt_device *xdev,
                                  enum xrt_input_name name,
                                  int64_t at_timestamp_ns,
                                  struct xrt_space_relation *out_relation)
{
	(void)xdev;
	(void)name;
	(void)at_timestamp_ns;
	out_relation->pose.orientation = (struct xrt_quat){0.0f, 0.0f, 0.0f, 1.0f};
	out_relation->pose.position = (struct xrt_vec3){0.0f, 0.0f, 0.0f};
	out_relation->relation_flags = (enum xrt_space_relation_flags)(
	    XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_POSITION_VALID_BIT);
	return XRT_SUCCESS;
}

static struct xrt_device *
leia_android_hmd_create(void)
{
	enum u_device_alloc_flags flags =
	    (enum u_device_alloc_flags)(U_DEVICE_ALLOC_HMD | U_DEVICE_ALLOC_TRACKING_NONE);
	struct leia_android_hmd *hmd = U_DEVICE_ALLOCATE(struct leia_android_hmd, flags, 1, 0);

	hmd->base.update_inputs = u_device_noop_update_inputs;
	hmd->base.get_tracked_pose = leia_android_hmd_get_tracked_pose;
	hmd->base.get_view_poses = u_device_get_view_poses;
	hmd->base.get_visibility_mask = u_device_get_visibility_mask;
	hmd->base.destroy = leia_android_hmd_destroy;
	hmd->base.name = XRT_DEVICE_GENERIC_HMD;
	hmd->base.device_type = XRT_DEVICE_TYPE_HMD;

	// Declare the head-pose input (U_DEVICE_ALLOCATE reserved one input slot and
	// defaults it active). Out-of-process (#510) the IPC server gates
	// get_tracked_pose on find_input() matching this name in shared memory — an
	// unnamed input returns XRT_ERROR_IPC_FAILURE, which spins the client and
	// stalls rendering (black). In-process this is invisible because oxr calls
	// get_tracked_pose directly. Mirrors sim_display_device.c.
	hmd->base.inputs[0].name = XRT_INPUT_GENERIC_HEAD_POSE;

	// Panel geometry. CNSDK is NOT up yet at xrCreateInstance (its core init is
	// async and completes ~80 ms later, on this same thread, so we cannot wait),
	// so ask Android directly -- Display.getRealMetrics() is window-independent
	// and needs no SDK. The Lume Pad 2 numbers below remain only as a last
	// resort.
	//
	// Getting this wrong is not cosmetic: the compositor sizes the atlas from
	// these dims and then presents into the real surface, so on any panel that
	// is not a Lume Pad 2 everything lands outside the visible area -- a black
	// screen with working audio. Measured on a 1080x2400 phone, 2026-08-26.
	//
	// display_* are reported LONG-EDGE-FIRST (the Lume Pad baseline is natural
	// portrait 1600x2560 but reported 2560x1600), so normalise to (max, min).
	uint32_t nat_w = 0, nat_h = 0;
	float nat_w_m = 0.0f, nat_h_m = 0.0f;
	uint32_t panel_w = 2560, panel_h = 1600;
	float panel_w_m = 0.235f, panel_h_m = 0.147f;
	if (leia_cnsdk_get_android_panel_px(&nat_w, &nat_h, &nat_w_m, &nat_h_m) && nat_w > 0 && nat_h > 0) {
		const bool swap = nat_h > nat_w;
		panel_w = swap ? nat_h : nat_w;
		panel_h = swap ? nat_w : nat_h;
		if (nat_w_m > 0.0f && nat_h_m > 0.0f) {
			panel_w_m = swap ? nat_h_m : nat_w_m;
			panel_h_m = swap ? nat_w_m : nat_h_m;
		}
		U_LOG_W("Leia Android: panel from Display.getRealMetrics() = %ux%u px, %.4fx%.4f m",
		        panel_w, panel_h, (double)panel_w_m, (double)panel_h_m);
	} else {
		U_LOG_W("Leia Android: getRealMetrics() unavailable — falling back to Lume Pad 2 defaults");
	}

	struct u_device_simple_info info = {
	    .display.w_pixels = panel_w,
	    .display.h_pixels = panel_h,
	    .display.w_meters = panel_w_m,
	    .display.h_meters = panel_h_m,
	    .lens_horizontal_separation_meters = 0.063f,
	    .lens_vertical_position_meters = 0.0735f,
	    .fov = {85.0f * (float)M_PI / 180.0f,
	            85.0f * (float)M_PI / 180.0f},
	};
	u_device_setup_split_side_by_side(&hmd->base, &info);

	// #518: advertise 2 rendering modes (mirrors the Windows DP, src/drv_leia/
	// leia_device.c). Mode 0 = 2D (full res, mono); mode 1 = Leia 3D (2x1 SBS,
	// per-view scale = tile ÷ panel). Both are orientation-independent and set
	// XRT_RENDERING_MODE_FLAG_CAN_ROTATE so the runtime sizes the worst-case atlas
	// across BOTH orientations (the app swapchain is never recreated on rotation).
	// The 3D scale uses the device baseline (panel/tile are fixed per device); the
	// worker logs the live VIEW_RESOLUTION_PX to confirm it.
	float scale3d_x = LEIA_BASELINE_TILE_RATIO, scale3d_y = LEIA_BASELINE_TILE_RATIO;

	hmd->base.rendering_mode_count = 2;

	// Mode 0: 2D (mono, full resolution, 1x1 tile). UNTRACKED (runtime ADR-066),
	// and the DP reports no eyes for a 1x1 atlas so the view does not follow
	// the head either (see drv_leia/leia_device.c). Rotatable.
	hmd->base.rendering_modes[0].mode_index = 0;
	snprintf(hmd->base.rendering_modes[0].mode_name, XRT_DEVICE_NAME_LEN, "2D");
	hmd->base.rendering_modes[0].view_count = 1;
	hmd->base.rendering_modes[0].view_scale_x = 1.0f;
	hmd->base.rendering_modes[0].view_scale_y = 1.0f;
	hmd->base.rendering_modes[0].hardware_display_3d = false;
	hmd->base.rendering_modes[0].tile_columns = 1;
	hmd->base.rendering_modes[0].tile_rows = 1;
	hmd->base.rendering_modes[0].mode_flags = XRT_RENDERING_MODE_FLAG_CAN_ROTATE;

	// Mode 1: Leia 3D (two views, 2x1 SBS atlas, scale from device config). Tracked.
	hmd->base.rendering_modes[1].mode_index = 1;
	snprintf(hmd->base.rendering_modes[1].mode_name, XRT_DEVICE_NAME_LEN, "LeiaSR");
	hmd->base.rendering_modes[1].view_count = 2;
	hmd->base.rendering_modes[1].view_scale_x = scale3d_x;
	hmd->base.rendering_modes[1].view_scale_y = scale3d_y;
	hmd->base.rendering_modes[1].hardware_display_3d = true;
	hmd->base.rendering_modes[1].tile_columns = 2;
	hmd->base.rendering_modes[1].tile_rows = 1;
	hmd->base.rendering_modes[1].mode_flags =
	    XRT_RENDERING_MODE_FLAG_HAS_TRACKING | XRT_RENDERING_MODE_FLAG_CAN_ROTATE;

	hmd->base.hmd->active_rendering_mode_index = 1; // default to Leia 3D

	U_LOG_W("Leia Android: rendering modes — 0:2D(1x1) 1:LeiaSR(2x1, scale %.3fx%.3f)",
	        (double)scale3d_x, (double)scale3d_y);

	snprintf(hmd->base.str, XRT_DEVICE_NAME_LEN, "Leia CNSDK (Android)");
	snprintf(hmd->base.serial, XRT_DEVICE_NAME_LEN, "lume-pad-cnsdk");

	return &hmd->base;
}


/*
 *
 * Vtable callbacks.
 *
 */

static xrt_result_t
leia_plugin_android_probe(struct xrt_plugin_instance **out_inst)
{
	// CNSDK device probe runs async on a worker thread; the plug-in
	// can't synchronously confirm hardware presence at xrCreateInstance
	// time. POC pattern: always claim the slot on Android. The
	// downstream leia_dp_factory_cnsdk path bails cleanly if CNSDK
	// fails to initialize later.

	// Log the debug.dxr.leia.* calibration knobs at xrCreateInstance
	// time. Idempotent — the function caches after first call. We log
	// here (not from CNSDK init) so the values show up in logcat even
	// on emulators that never reach DP creation due to missing Vulkan
	// extensions. See docs/cnsdk-android-calibration.md.
	leia_cnsdk_log_calibration_knobs();

	*out_inst = NULL;
	return XRT_SUCCESS;
}

static xrt_result_t
leia_plugin_android_create_device(struct xrt_plugin_instance *inst, struct xrt_device **out_dev)
{
	(void)inst;
	struct xrt_device *xdev = leia_android_hmd_create();
	if (xdev == NULL) {
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}
	*out_dev = xdev;
	return XRT_SUCCESS;
}

static void
leia_plugin_android_destroy(struct xrt_plugin_instance *inst)
{
	(void)inst;
}

static bool
leia_plugin_android_get_display_info(struct xrt_plugin_instance *inst,
                                     struct xrt_device *xdev,
                                     struct xrt_plugin_display_info *out_info)
{
	(void)inst;
	(void)xdev;

	// Lume Pad 2 defaults. CNSDK device-config is async — the DP's
	// get_display_dimensions / get_display_pixel_info read it lazily,
	// so these baseline values keep the runtime usable while the
	// CNSDK core is still booting.
	// Ask Android for the real panel; the Lume Pad 2 numbers are the last resort.
	// This is the value the runtime sizes the ATLAS from, so a wrong answer here
	// puts every rendered pixel outside the visible surface (black screen, audio
	// fine). getRealMetrics() is window-independent and needs no CNSDK, which
	// matters because the CNSDK core is still booting at this point.
	uint32_t di_nat_w = 0, di_nat_h = 0;
	float di_nat_w_m = 0.0f, di_nat_h_m = 0.0f;
	out_info->display_pixel_width = 2560;
	out_info->display_pixel_height = 1600;
	out_info->display_width_m = 0.235f;
	out_info->display_height_m = 0.147f;
	if (leia_cnsdk_get_android_panel_px(&di_nat_w, &di_nat_h, &di_nat_w_m, &di_nat_h_m) && di_nat_w > 0 &&
	    di_nat_h > 0) {
		// Reported long-edge-first, matching the Lume Pad baseline convention.
		const bool di_swap = di_nat_h > di_nat_w;
		out_info->display_pixel_width = di_swap ? di_nat_h : di_nat_w;
		out_info->display_pixel_height = di_swap ? di_nat_w : di_nat_h;
		if (di_nat_w_m > 0.0f && di_nat_h_m > 0.0f) {
			out_info->display_width_m = di_swap ? di_nat_h_m : di_nat_w_m;
			out_info->display_height_m = di_swap ? di_nat_w_m : di_nat_h_m;
		}
	}
	// #518: 3D per-view scale = tile ÷ panel (device baseline, see
	// LEIA_BASELINE_TILE_RATIO). Replaces the old hardcoded 1.0x1.0, which
	// over-rendered each eye. target_instance.c prefers this iface-supplied value.
	out_info->recommended_view_scale_x = LEIA_BASELINE_TILE_RATIO;
	out_info->recommended_view_scale_y = LEIA_BASELINE_TILE_RATIO;
	out_info->nominal_viewer_x_m = 0.0f;
	out_info->nominal_viewer_y_m = 0.0f;
	out_info->nominal_viewer_z_m = 0.50f;

	// MANAGED vs MANUAL is about WHO owns the tracking-loss lifecycle, not pose
	// injection (docs/specs/vendor/eye-tracking-modes.md). CNSDK can do both on
	// Android: MANAGED = NoFaceMode on (vendor runs grace + auto-2D + comfort
	// animation); MANUAL = NoFaceMode off + immediate isTracking (the app drives
	// 2D⇄3D via xrRequestDisplayRenderingModeDXR). Advertise both; default MANAGED.
	out_info->supported_eye_tracking_modes = 3u; // MANAGED_BIT | MANUAL_BIT
	out_info->default_eye_tracking_mode = 0u;    // MANAGED

	// Panel refresh for the runtime's null-compositor frame pacer (the DP owns
	// present/weave on Android, so there's no swapchain vblank to source). 60 Hz
	// = the nubia's current display mode (baseline, like the dims above); without
	// it the null compositor falls back to a 20 FPS placeholder. struct_size
	// guards an older runtime whose struct predates this append-only field.
	if (out_info->struct_size >=
	    offsetof(struct xrt_plugin_display_info, refresh_mhz) + sizeof(out_info->refresh_mhz)) {
		out_info->refresh_mhz = 60000u;
	}

	return true;
}


/*
 *
 * Vtable.
 *
 */

// Baked in by CMake from `git describe` (#47) so consumers (loader log,
// displayxr-cli, the Android diagnostics dashboard) can spot stale builds —
// the .so is hand-dropped into the runtime's untracked jniLibs.
#ifndef DXR_PLUGIN_GIT_DESC
#define DXR_PLUGIN_GIT_DESC "unknown"
#endif

/*
 * CI artifact-level ABI witness (.github/workflows/build-android.yml).
 *
 * XRT_PLUGIN_API_VERSION_CURRENT is an integer constant: it compiles to an
 * immediate inside xrtPluginNegotiate and cannot be recovered from the .so.
 * The runtime's scripts/check_plugin_abi.py is a text tool over CMakeLists +
 * headers and cannot inspect a binary either. So bake the two compile-time
 * facts that matter into .rodata as a literal, where `llvm-strings | grep -x`
 * reads them back OUT OF THE SHIPPED BINARY.
 *
 * This exists because the failure mode here is silent-compile, not
 * fail-compile: every Android-relevant runtime feature sits behind an #ifdef
 * or a struct_size gate (the ADR-020 append-only contract working as
 * designed), so an under-pinned runtime yields a GREEN BUILD and a plug-in
 * missing capability — which shows up on device as a black screen. Twin of the
 * "v2 (C99)" marker assertion build-windows.yml makes with dumpbin.
 *
 * static + hidden visibility, so it never enters .dynsym and the single-export
 * assertion still passes.
 *
 * `used` alone is NOT enough and this was verified the hard way: it stops the
 * COMPILER discarding an unreferenced symbol, but the NDK toolchain appends
 * -Wl,--gc-sections for RELEASE / RELWITHDEBINFO / MINSIZEREL
 * (android-legacy.toolchain.cmake), and the LINKER then collects the section.
 * A debug build keeps the marker and a release build silently drops it, which
 * is the worst shape of bug for a CI assertion. `retain` emits SHF_GNU_RETAIN
 * (clang >= 13; NDK 26 ships clang 17) which --gc-sections honours.
 */
#define DXR_ABI_STR2(x) #x
#define DXR_ABI_STR(x) DXR_ABI_STR2(x)
__attribute__((used, retain)) static const char dxr_plugin_abi_marker[] =
    "DXR_PLUGIN_ABI=" DXR_ABI_STR(XRT_PLUGIN_API_VERSION_CURRENT)
#ifdef XRT_PLUGIN_HOST_HAS_CLASS_HOST_CONTEXT
    ";CLASS_HOST_CTX=1";
#else
    ";CLASS_HOST_CTX=0";
#endif

static struct xrt_plugin_iface g_leia_android_iface = {
    .struct_size = sizeof(struct xrt_plugin_iface),
    .reserved_0 = 0,

    .id = "leia-cnsdk",
    .display_name = "DXR Leia CNSDK Plug-in (Android)",
    .vendor = "Leia Inc.",
    .version = DXR_PLUGIN_GIT_DESC,

    .probe = leia_plugin_android_probe,
    .create_device = leia_plugin_android_create_device,

    .create_dp_vk = leia_dp_factory_cnsdk,
    /* #1243/#1244: vk_bundle ABI fingerprint — loader refuses mismatched pairings. */
    .vk_bundle_abi_size = (uint32_t)sizeof(struct vk_bundle),
    .vk_bundle_fn_table_offset = (uint32_t)offsetof(struct vk_bundle, vkGetInstanceProcAddr),
    .create_dp_d3d11 = NULL,
    .create_dp_d3d12 = NULL,
    .create_dp_gl = NULL,
    .create_dp_metal = NULL,

    .destroy = leia_plugin_android_destroy,

    .get_display_info = leia_plugin_android_get_display_info,

    .set_pose_source = NULL, // CNSDK pose comes from face tracking, not an external source

    // probe_displays (v1.9.0 / ADR-015 / #69): deliberately omitted on Android.
    // It exists for per-monitor claim discovery on desktop multi-display setups
    // (the Windows arm in drv_leia/leia_plugin.c implements it over EDID
    // enumeration). Android is a single fixed-panel device with no monitor
    // enumeration, so we leave it NULL — struct_size still spans the full v2
    // iface, so the runtime's struct_size gate sees the slot, finds it NULL, and
    // falls back to query_source_claims()'s synthesized primary claim off a
    // successful binary probe(). Validated end-to-end via android-smoketest.sh.
    .probe_displays = NULL,

#ifdef XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA
    /*
     * Stereo camera source (runtime ADR-043, XR_DXR_stereo_camera): the front
     * (and rear) logical stereo pair over NDK Camera2, SBS NV12, factory
     * calibration from the camera characteristics. Opening the front pair
     * hands this process's head tracking to the in-app runtime fed from the
     * same camera, and back on close. See leia_stereo_camera_android.cpp.
     * All six or none (the runtime checks).
     */
    .stereo_camera_enumerate = leia_stereo_camera_android_enumerate,
    .stereo_camera_get_calibration = leia_stereo_camera_android_get_calibration,
    .stereo_camera_open = leia_stereo_camera_android_open,
    .stereo_camera_wait_frame = leia_stereo_camera_android_wait_frame,
    .stereo_camera_release_frame = leia_stereo_camera_android_release_frame,
    .stereo_camera_close = leia_stereo_camera_android_close,
#endif
#ifdef XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_MODES
    /*
     * Stereo camera spec v8 (runtime #2803): capture modes (the default's
     * horizontal field of view only), controls + per-frame capture state,
     * stills. Each group only against runtime headers that announce it; an
     * older runtime's struct_size stops before them and keeps the v7 camera.
     */
    .stereo_camera_enumerate_modes = leia_stereo_camera_android_enumerate_modes,
    .stereo_camera_set_mode = leia_stereo_camera_android_set_mode,
#endif
#ifdef XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_CONTROLS
    .stereo_camera_get_control_caps = leia_stereo_camera_android_get_control_caps,
    .stereo_camera_set_controls = leia_stereo_camera_android_set_controls,
    .stereo_camera_get_capture_result = leia_stereo_camera_android_get_capture_result,
#endif
#ifdef XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_STILL
    .stereo_camera_request_still = leia_stereo_camera_android_request_still,
    .stereo_camera_poll_still = leia_stereo_camera_android_poll_still,
    .stereo_camera_release_still = leia_stereo_camera_android_release_still,
#endif
#ifdef XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_CALIB_GENERATION
    /*
     * A calibration that changes after the pair was listed (the served
     * display-config record read late, a calibration app's Save / Repair):
     * the runtime polls this and re-reads stereo_camera_get_calibration.
     */
    .stereo_camera_get_calibration_generation = leia_stereo_camera_android_get_calibration_generation,
#endif
#ifdef XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_GPU_FRAMES
    /*
     * Stereo camera spec v9 (runtime XR_DXR_stereo_camera §5.10, §9c): GPU
     * frames. Stage 1: the rear pair only (the front pair's caps offer none:
     * its tracking feed would stop). A camera opens in CPU delivery; only the
     * runtime switches it. All four or none (the runtime checks).
     */
    .stereo_camera_get_gpu_caps = leia_stereo_camera_android_get_gpu_caps,
    .stereo_camera_set_delivery = leia_stereo_camera_android_set_delivery,
    .stereo_camera_take_gpu_frame = leia_stereo_camera_android_take_gpu_frame,
    .stereo_camera_release_gpu_frame = leia_stereo_camera_android_release_gpu_frame,
#endif
#ifdef XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_FRAME_MOTION
    /*
     * Per-frame capture gap + late-eye rotation (phase 2): the front pair's
     * lenses run free, and this says how far apart in time a delivered pair's
     * eyes are and how the device turned in between.
     */
    .stereo_camera_get_frame_motion = leia_stereo_camera_android_get_frame_motion,
#endif
};


/*
 *
 * Entry point.
 *
 */

XRT_PLUGIN_EXPORT xrt_result_t
xrtPluginNegotiate(uint32_t runtime_api_version,
                   const struct xrt_plugin_host_iface *host,
                   struct xrt_plugin_iface **out_iface,
                   uint32_t *out_plugin_api_version)
{
	// Capture the host's Android JavaVM/Activity accessors for CNSDK init.
	// Our statically-linked aux_android copy of the VM globals is never
	// populated by the runtime (hidden-visibility binds locally), so CNSDK
	// must get the JavaVM/Activity through the host iface. These named
	// fields were carved from the formerly zero-initialized reserved[]
	// block (struct_size unchanged), so reading them is safe on any
	// runtime; the values are NULL on non-Android / older runtimes, in
	// which case leia_cnsdk falls back to its own android_globals.
	if (host != NULL) {
		leia_cnsdk_set_host_android_accessors(host->get_android_vm, host->get_android_activity);
#ifdef XRT_PLUGIN_HOST_HAS_CLASS_HOST_CONTEXT
		// runtime #1037 / ADR-036 D2: the Context whose classloader is the
		// runtime APK's, so the CNSDK core loader resolves com.leia.* Java
		// glue the app does not ship. Also carved from reserved[], so the
		// value is simply NULL on a runtime that predates it — and the
		// #ifdef keeps this compiling against runtime headers that predate
		// the field (DXR_RUNTIME_GIT_TAG may still point at such a tag).
		leia_cnsdk_set_host_class_context_accessor(host->get_android_class_host_context);
#endif
#if defined(XRT_PLUGIN_HOST_HAS_ANDROID_CAMERA_ACCESS) && defined(XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA)
		// "May this process open a camera now?": the stereo camera holds its
		// open while the platform would refuse it (leia_camera_access_gate.h).
		// Carved from reserved[] like the slots above: NULL on an older
		// runtime, which keeps the refusal retry loop exactly as before.
		if (host->struct_size >= offsetof(struct xrt_plugin_host_iface, android_camera_access) +
		                             sizeof(host->android_camera_access)) {
			leia_stereo_camera_android_set_camera_access(host->android_camera_access);
		}
#endif
	}

	*out_plugin_api_version = XRT_PLUGIN_API_VERSION_CURRENT;

	if (runtime_api_version != XRT_PLUGIN_API_VERSION_CURRENT) {
		*out_iface = NULL;
		return XRT_ERROR_PROBER_NOT_SUPPORTED;
	}

	*out_iface = &g_leia_android_iface;
	return XRT_SUCCESS;
}
