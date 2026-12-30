// Copyright 2025, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Leia 3D display HMD device.
 *
 * Creates an xrt_device representing a Leia light field display.
 * When SR SDK is available (Windows), queries the hardware for
 * pixel dimensions, refresh rate, and physical size.  Otherwise
 * falls back to sensible defaults.
 *
 * @author David Fattal
 * @ingroup drv_leia
 */

#include "leia_interface.h"
#ifdef XRT_HAVE_LEIA_SR_D3D11
/* The ONE process-wide geometry resolver (readiness-gated, cached, publishes
 * late geometry into the live device) -- see leia_sr_ready.h. Guarded because
 * this file is shared with the Linux arm (src/drv_leia_linux), which has its
 * own probe path and no SR SDK. */
#include "leia_sr_ready.h"
#endif

#include "xrt/xrt_device.h"

/*
 * The "Multi-viewer" 3D entry (leia_multi_viewer.h): Windows only, and
 * only against runtime headers with the declared-list contract (runtime
 * ADR-066 C1, v2.70.7+; XRT_RENDERING_MODE_FLAG_START_UP_ONLY landed with the
 * CONFIGURED_3D_MODE property used below). Everywhere else the device is the
 * two modes it always was, with no property interface.
 */
#include "leia_multi_viewer.h" /* the entry names (macros + an inline: the Linux / macOS arms do not link its .c) */
#if defined(_WIN32) && defined(XRT_RENDERING_MODE_FLAG_START_UP_ONLY)
#define LEIA_HMD_HAS_3D_ENTRIES 1
#endif

#include "os/os_time.h"

#include "math/m_api.h"
#include "math/m_mathinclude.h"

#include "util/u_debug.h"
#include "util/u_device.h"
#include "util/u_distortion_mesh.h"
#include "util/u_logging.h"
#include "util/u_misc.h"
#include "util/u_var.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


/*
 *
 * Structs and helpers.
 *
 */

/*!
 * Leia 3D display device.
 * @implements xrt_device
 * @ingroup drv_leia
 */
struct leia_hmd
{
	struct xrt_device base;

	//! Stationary pose (looking at the display from nominal distance).
	struct xrt_pose pose;

	//! Optional external device providing pose (e.g. qwerty HMD).
	//! When set, get_tracked_pose delegates to this device.
	struct xrt_device *pose_source;

	//! Physical display dimensions in meters.
	float display_width_m;
	float display_height_m;

	//! Nominal viewer distance in meters.
	float nominal_z_m;

	//! How many rendering-mode entries this device DECLARED (2 or 3). The
	//! runtime presents two of them and keeps the rest behind
	//! rendering_mode_count, so this is the count to walk the table with.
	uint32_t entry_count;

	enum u_logging_level log_level;
};

static inline struct leia_hmd *
leia_hmd(struct xrt_device *xdev)
{
	return (struct leia_hmd *)xdev;
}


/*
 *
 * xrt_device interface methods.
 *
 */

static xrt_result_t
leia_hmd_get_tracked_pose(struct xrt_device *xdev,
                          enum xrt_input_name name,
                          int64_t at_timestamp_ns,
                          struct xrt_space_relation *out_relation)
{
	struct leia_hmd *hmd = leia_hmd(xdev);

	if (name != XRT_INPUT_GENERIC_HEAD_POSE) {
		U_LOG_E("Unknown input name: 0x%08x", name);
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	// Delegate to external pose source (e.g. qwerty HMD for WASD/mouse).
	if (hmd->pose_source != NULL) {
		struct xrt_space_relation src_rel;
		hmd->pose_source->get_tracked_pose(hmd->pose_source, name, at_timestamp_ns, &src_rel);

		out_relation->pose = src_rel.pose;
		out_relation->relation_flags = (enum xrt_space_relation_flags)(
		    XRT_SPACE_RELATION_ORIENTATION_VALID_BIT |
		    XRT_SPACE_RELATION_POSITION_VALID_BIT |
		    XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT |
		    XRT_SPACE_RELATION_POSITION_TRACKED_BIT);
		return XRT_SUCCESS;
	}

	// Static pose: viewer at nominal position in front of the display.
	out_relation->pose = hmd->pose;
	out_relation->relation_flags = (enum xrt_space_relation_flags)(
	    XRT_SPACE_RELATION_ORIENTATION_VALID_BIT |
	    XRT_SPACE_RELATION_POSITION_VALID_BIT |
	    XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT |
	    XRT_SPACE_RELATION_POSITION_TRACKED_BIT);

	return XRT_SUCCESS;
}

static void
leia_hmd_destroy(struct xrt_device *xdev)
{
	struct leia_hmd *hmd = leia_hmd(xdev);

#ifdef XRT_HAVE_LEIA_SR_D3D11
	/* Stop late geometry publishes from reaching a freed device. */
	leiasr_ready_hmd_unregister(xdev);
#endif
	u_var_remove_root(hmd);
	u_device_free(&hmd->base);
}

void
leia_hmd_set_pose_source(struct xrt_device *leia_dev, struct xrt_device *source)
{
	struct leia_hmd *hmd = leia_hmd(leia_dev);
	hmd->pose_source = source;
}


/*
 *
 * Creation function.
 *
 */

//! #187: SR-side verification spin for the live geometry query. This is NOT the
//! startup wait -- that is the ONE shared readiness budget in leia_sr_ready.cpp
//! (DXR_LEIA_SR_READY_TIMEOUT_S), which the resolver spends BEFORE creating any
//! SR context; this bound only covers the fresh-handle isValid/location spin on
//! an already-identified panel, and is clamped to what is left of the budget.
#define LEIA_DEVICE_SR_QUERY_TIMEOUT_S 2.0

//! Fallback per-view scale when nothing can tell us better: the 2x1 SBS half.
//! Also what every shipping SR panel evaluates to, since the SDK defaults
//! recommendedViewsTexture{Width,Height} to physicalResolution/2 and no
//! product screen.ini overrides it.
#define LEIA_DEFAULT_VIEW_SCALE 0.5f


/*
 *
 * Per-view scale -- ONE derivation, two consumers.
 *
 */

/*
 * The per-view scale reaches apps through two entirely separate paths:
 *
 *   - xrt_rendering_mode::view_scale_x/y (the MODE TABLE below), which sizes
 *     the mode's tiles, the worst-case atlas and the compositor's tile grid
 *     (u_tiling_compute_mode / u_tiling_compute_canvas_view), and is what
 *     XrDisplayRenderingModeInfoDXR reports;
 *   - xrt_plugin_display_info::recommended_view_scale_x/y (the SCALAR that
 *     leia_plugin_get_display_info fills), which sizes
 *     XrViewConfigurationView.recommended* at xrCreateInstance.
 *
 * They MUST agree: if they disagree, an app is sized per view from one number
 * and tiled from the other, and the declared atlas can be too small to hold two
 * real tiles. The mode table used to carry a hardcoded 0.5f "overridden by SR
 * SDK" placeholder that nothing ever overrode -- correct only because the SR
 * default happens to be exactly one half.
 *
 * So the pair is derived HERE, once, and both call sites read it back. The
 * derivation is cached, so the probe-cache fast path in leia_hmd_create() (which
 * skips the live geometry query) still gets the SR-derived pair rather than a
 * second, hardcoded one.
 */
static bool g_view_scale_valid = false;
static bool g_view_scale_fallback_logged = false;
static float g_view_scale_x = LEIA_DEFAULT_VIEW_SCALE;
static float g_view_scale_y = LEIA_DEFAULT_VIEW_SCALE;

void
leia_view_scale_set_from_dims(uint32_t view_w, uint32_t view_h, uint32_t native_w, uint32_t native_h)
{
	if (g_view_scale_valid) {
		/* FIRST writer wins, on purpose. By the time a second caller arrives
		 * the value may already be published in the device's mode table, and
		 * a fresher number that disagrees with what the app was sized from is
		 * strictly worse than a slightly staler one that agrees. */
		return;
	}
	if (view_w == 0 || view_h == 0 || native_w == 0 || native_h == 0) {
		return; /* Not a usable answer — leave the fallback in place. */
	}
	g_view_scale_x = (float)view_w / (float)native_w;
	g_view_scale_y = (float)view_h / (float)native_h;
	g_view_scale_valid = true;
	U_LOG_W("Leia per-view scale %.4f x %.4f (derived from the backend's recommended view dimensions %ux%u "
	        "of %ux%u)",
	        (double)g_view_scale_x, (double)g_view_scale_y, view_w, view_h, native_w, native_h);
}

void
leia_view_scale_get(float *out_scale_x, float *out_scale_y)
{
	if (!g_view_scale_valid) {
#ifdef XRT_HAVE_LEIA_SR_D3D11
		/* Through the ONE resolver: readiness-gated (no SR context while the
		 * panel is unidentified), bounded by the shared startup budget, and
		 * its publish seeds this derivation. */
		(void)leiasr_geometry_resolve(LEIA_DEVICE_SR_QUERY_TIMEOUT_S, "view scale");
#endif
		if (!g_view_scale_valid && !g_view_scale_fallback_logged) {
			g_view_scale_fallback_logged = true;
			U_LOG_W("Leia per-view scale %.4f x %.4f (fallback — no backend answer yet; NOT latched, a "
			        "later SR answer replaces it)",
			        (double)g_view_scale_x, (double)g_view_scale_y);
		}
		/* NOT latched on the fallback path (it used to be): the fallback is
		 * only the answer until the SR platform identifies the panel, and a
		 * latched fallback is exactly the boot race this file used to lose.
		 * Re-querying stays cheap because the resolver returns at once while
		 * the panel is unidentified and the startup budget is spent. */
	}

	if (out_scale_x != NULL) {
		*out_scale_x = g_view_scale_x;
	}
	if (out_scale_y != NULL) {
		*out_scale_y = g_view_scale_y;
	}
}

/*
 *
 * Geometry -> device fields. ONE writer, used at create AND for the late
 * in-place update (leia_hmd_apply_geometry), so the two can never disagree.
 *
 */

struct leia_hmd_geom
{
	int pixel_w;
	int pixel_h;
	float display_w_m;
	float display_h_m;
	float nominal_z_m;
};

//! The hardcoded 15.6" 4K fallback — only ever the answer until SR identifies
//! the panel (or forever on a box without the SR SDK).
static const struct leia_hmd_geom leia_hmd_geom_defaults = {3840, 2160, 0.344f, 0.194f, 0.65f};

/*!
 * Write geometry into a device: physical size, nominal distance, the static
 * pose, per-view eye offsets, screens/views/FOV (through
 * u_device_setup_split_side_by_side) and the blend modes that helper resets.
 * Requires hmd->base.hmd->view_count to be set.
 */
static bool
leia_hmd_setup_geometry(struct leia_hmd *hmd, const struct leia_hmd_geom *g)
{
	hmd->display_width_m = g->display_w_m;
	hmd->display_height_m = g->display_h_m;
	hmd->nominal_z_m = g->nominal_z_m;

	// Static pose: centered, at nominal viewing distance.
	hmd->pose.orientation.w = 1.0f;
	hmd->pose.position.z = -g->nominal_z_m; // Negative Z = looking at display

	// Display geometry using helper struct.
	struct u_device_simple_info info;
	info.display.w_pixels = g->pixel_w;
	info.display.h_pixels = g->pixel_h;
	info.display.w_meters = g->display_w_m;
	info.display.h_meters = g->display_h_m;
	const float leia_ipd_m = 0.063f; // ~63mm IPD
	info.lens_horizontal_separation_meters = leia_ipd_m;
	info.lens_vertical_position_meters = g->display_h_m / 2.0f;

	// Per-view eye-box offsets (display-local space). Leia is currently
	// stereo (view_count=2); future N-view lenticular modes can extend this
	// via the SR SDK lookaround filter — see #246 Phase 4.
	{
		const float half_ipd = leia_ipd_m / 2.0f;
		hmd->base.hmd->view_eye_offsets[0] = (struct xrt_vec3){-half_ipd, 0.0f, g->nominal_z_m};
		hmd->base.hmd->view_eye_offsets[1] = (struct xrt_vec3){half_ipd, 0.0f, g->nominal_z_m};
		for (uint32_t v = 2; v < XRT_MAX_VIEWS; v++) {
			hmd->base.hmd->view_eye_offsets[v] = (struct xrt_vec3){0.0f, 0.0f, g->nominal_z_m};
		}
	}

	// Compute FOV from display geometry and viewing distance.
	float half_fov_h = atanf((g->display_w_m / 2.0f) / g->nominal_z_m);
	float half_fov_v = atanf((g->display_h_m / 2.0f) / g->nominal_z_m);
	info.fov[0] = half_fov_h * 2.0f;
	info.fov[1] = half_fov_h * 2.0f;

	(void)half_fov_v; // Used implicitly by u_device_setup_split_side_by_side

	if (!u_device_setup_split_side_by_side(&hmd->base, &info)) {
		return false;
	}

	// Advertise ALPHA_BLEND alongside the default OPAQUE that the device
	// helper installed (it resets the list every time, hence here and not at
	// create). The Leia DPs deliver alpha-correct output two ways:
	//   - Standalone (XR_DXR_win32_window_binding + transparentBackgroundEnabled):
	//     WGC compose-under-bg + post-weave alpha-gate on D3D11/D3D12/VK.
	//   - Workspace (IPC): service compositor honours
	//     XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT per layer.
	// Advertising ALPHA_BLEND lets well-behaved apps discover transparency
	// support via the standard xrEnumerateEnvironmentBlendModes path instead
	// of relying on extension detection alone.
	hmd->base.hmd->blend_modes[hmd->base.hmd->blend_mode_count++] = XRT_BLEND_MODE_ALPHA_BLEND;

	return true;
}

bool
leia_hmd_apply_geometry(struct xrt_device *xdev, const struct leiasr_geometry *geom)
{
	if (xdev == NULL || geom == NULL || !geom->valid || geom->pixel_w == 0 || geom->pixel_h == 0 ||
	    geom->width_m <= 0.0f || geom->height_m <= 0.0f) {
		return false;
	}
	struct leia_hmd *hmd = leia_hmd(xdev);

	struct leia_hmd_geom g;
	g.pixel_w = (int)geom->pixel_w;
	g.pixel_h = (int)geom->pixel_h;
	g.display_w_m = geom->width_m;
	g.display_h_m = geom->height_m;
	g.nominal_z_m = geom->nominal_z_m > 0.0f ? geom->nominal_z_m : hmd->nominal_z_m;

	/* The ONE view-scale derivation: seed it (first writer wins) and read the
	 * statics back directly — NOT through leia_view_scale_get(), whose slow
	 * path re-enters the resolver that is calling us under its lock. */
	leia_view_scale_set_from_dims(geom->view_w, geom->view_h, geom->pixel_w, geom->pixel_h);
	const float sx = g_view_scale_x;
	const float sy = g_view_scale_y;

	/* Every 3D mode carries the same per-view scale. */
	struct xrt_rendering_mode *m3d = &hmd->base.rendering_modes[LEIA_MODE_3D];
	const bool same_geom = hmd->base.hmd->screens[0].w_pixels == g.pixel_w &&
	                       hmd->base.hmd->screens[0].h_pixels == g.pixel_h &&
	                       fabsf(hmd->display_width_m - g.display_w_m) < 1e-6f &&
	                       fabsf(hmd->display_height_m - g.display_h_m) < 1e-6f &&
	                       fabsf(hmd->nominal_z_m - g.nominal_z_m) < 1e-6f;
	const bool same_scale = m3d->view_scale_x == sx && m3d->view_scale_y == sy;
	if (same_geom && same_scale) {
		return false;
	}

	if (!same_geom && !leia_hmd_setup_geometry(hmd, &g)) {
		U_LOG_E("Failed to re-apply Leia display geometry to the live device");
		return false;
	}
	/* Over the DECLARED entries: the runtime presents two and keeps the other
	 * 3D entry behind rendering_mode_count (it may also have swapped the two
	 * 3D entries; both carry the same scale, so the order does not matter). */
	const uint32_t n = hmd->entry_count > hmd->base.rendering_mode_count ? hmd->entry_count
	                                                                       : hmd->base.rendering_mode_count;
	for (uint32_t i = LEIA_MODE_3D; i < n && i < XRT_MAX_RENDERING_MODES; i++) {
		hmd->base.rendering_modes[i].view_scale_x = sx;
		hmd->base.rendering_modes[i].view_scale_y = sy;
	}
	return true;
}

void
leia_hmd_fill_rendering_modes(struct xrt_rendering_mode *out_modes, uint32_t entry_count)
{
	if (out_modes == NULL) {
		return;
	}
	const uint32_t n = entry_count >= 3 ? 3u : 2u;
	memset(out_modes, 0, n * sizeof(out_modes[0]));

	// Entry 0: 2D (mono, full resolution, 1×1 tile). UNTRACKED (runtime ADR-066:
	// mode 0 is scale 1x1 with no tracking; sim_display's 2D entry is the same).
	// The flag and the eyes agree: every DP reports "no tracker answer" for a
	// 1x1 atlas (the get_predicted_eye_positions of each DP), so the runtime
	// frames 2D for the nominal viewer and the flat image does not follow the
	// head. (The flag used to be set because the 2D view DID follow the live
	// eye while isTracking was forced false, and apps showed "face lost" to a
	// tracked viewer; now neither follows the head.)
	out_modes[0].mode_index = LEIA_MODE_2D;
	snprintf(out_modes[0].mode_name, XRT_DEVICE_NAME_LEN, "%s", LEIA_MV_NAME_2D);
	out_modes[0].view_count = 1;
	out_modes[0].view_scale_x = 1.0f;
	out_modes[0].view_scale_y = 1.0f;
	out_modes[0].hardware_display_3d = false;
	out_modes[0].tile_columns = 1;
	out_modes[0].tile_rows = 1;
	out_modes[0].mode_flags = 0;

	// Entry 1: "LeiaSR", or "Default (primary viewer)" in a three-entry list
	// (two views, 2×1 tile atlas, scale from the ONE derivation in
	// leia_view_scale_get() — the same pair leia_plugin_get_display_info() reports
	// as recommended_view_scale_x/y, never a second hardcoded number).
	// Consumes live SR eye tracking → HAS_TRACKING (#441 ABI v3).
	// Entry 2 (Windows, when offered): "Multi-viewer". The same atlas —
	// views, scale, tiles, lens and tracking — woven for every tracked viewer,
	// so the runtime switches between the two live (no START_UP_ONLY flag).
	for (uint32_t i = LEIA_MODE_3D; i < n; i++) {
		out_modes[i].mode_index = i;
		snprintf(out_modes[i].mode_name, XRT_DEVICE_NAME_LEN, "%s", leia_multi_viewer_entry_name(i, n));
		out_modes[i].view_count = 2;
		leia_view_scale_get(&out_modes[i].view_scale_x, &out_modes[i].view_scale_y);
		out_modes[i].hardware_display_3d = true;
		out_modes[i].tile_columns = 2;
		out_modes[i].tile_rows = 1;
		out_modes[i].mode_flags = XRT_RENDERING_MODE_FLAG_HAS_TRACKING;
	}
}

#ifdef LEIA_HMD_HAS_3D_ENTRIES
/*
 *
 * Generic property interface. Installed only on a device that declares the
 * "Multi-viewer" entry: the runtime then names, in this table's own
 * numbering, the entry its 3D slot is mapped to (runtime ADR-066 C1).
 *
 */

static xrt_result_t
leia_hmd_set_property(struct xrt_device *xdev, enum xrt_device_property_id property, int32_t value)
{
	struct leia_hmd *hmd = leia_hmd(xdev);
	if (property != XRT_DEVICE_PROPERTY_OUTPUT_MODE) {
		return XRT_ERROR_NOT_IMPLEMENTED;
	}
	if (value < 0 || (uint32_t)value >= hmd->entry_count) {
		return XRT_ERROR_NOT_IMPLEMENTED;
	}
	// The active mode index stays the runtime's to write, as it always was
	// for this device. Which 3D ENTRY is drawn is what the weavers need: the
	// 2D entry keeps the last one (the lens is off there).
	leia_multi_viewer_set_head_entry((uint32_t)value);
	return XRT_SUCCESS;
}

static xrt_result_t
leia_hmd_get_property(struct xrt_device *xdev, enum xrt_device_property_id property, int32_t *out_value)
{
	if (out_value == NULL) {
		return XRT_ERROR_NOT_IMPLEMENTED;
	}
	if (property == XRT_DEVICE_PROPERTY_OUTPUT_MODE) {
		// The entry in effect, in this table's numbering.
		*out_value = xdev->hmd->active_rendering_mode_index == 0 ? (int32_t)LEIA_MODE_2D
		                                                         : (int32_t)leia_multi_viewer_head_entry();
		return XRT_SUCCESS;
	}
	if (property == XRT_DEVICE_PROPERTY_CONFIGURED_3D_MODE) {
		// The plug-in's own default 3D entry NOW (MULTI_VIEWER, read again on
		// every call): the runtime polls this and remaps its 3D slot live. A
		// stored per-screen choice wins over it, in the runtime.
		*out_value = (int32_t)leia_multi_viewer_configured_entry();
		return XRT_SUCCESS;
	}
	return XRT_ERROR_NOT_IMPLEMENTED;
}
#endif // LEIA_HMD_HAS_3D_ENTRIES

struct xrt_device *
leia_hmd_create(void)
{
	// Default values — used when the SR SDK is not available, or has not
	// identified the panel yet (then updated in place once it has).
	struct leia_hmd_geom g = leia_hmd_geom_defaults;
	float refresh_hz = 60.0f;

	/*
	 * Where the real geometry comes from.
	 *
	 * #187: the probe cache below is populated ONLY by leiasr_probe_display(),
	 * which leia_plugin_probe() calls only when the EDID table MISSES. A panel
	 * that is IN the table -- the common case -- therefore left this cache empty
	 * and the device kept the hardcoded 4K defaults above forever. Harmless on a
	 * 3840x2160 panel, where they happen to be right; on an 8K panel the device
	 * reported half the size in both axes, which also roughly halves the FOV
	 * derived from it below (atan(0.172/0.65)=14.8deg vs 28.2deg).
	 *
	 * So: prefer the cache when it has something, then the ONE live geometry
	 * resolver (leia_sr_ready.h) -- readiness-gated, so it never returns the
	 * SDK's "default display" placeholders, and bounded by the shared startup
	 * budget -- and only then the hardcoded defaults. Those defaults are NOT
	 * final: the device registers with the resolver below, and a late SR
	 * identification updates it in place through leia_hmd_apply_geometry().
	 */
	const char *geom_src = "hardcoded defaults";
	{
		struct leiasr_probe_result probe;
		if (leiasr_get_probe_results(&probe) && probe.hw_found) {
			g.pixel_w = (int)probe.pixel_w;
			g.pixel_h = (int)probe.pixel_h;
			if (probe.refresh_hz > 0.0f) {
				refresh_hz = probe.refresh_hz;
			}
			g.display_w_m = probe.display_w_m;
			g.display_h_m = probe.display_h_m;
			if (probe.nominal_z_m > 0.0f) {
				g.nominal_z_m = probe.nominal_z_m;
			}
			geom_src = "SR probe cache";
		}
#ifdef XRT_HAVE_LEIA_SR_D3D11
		else {
			struct leiasr_geometry sg = {0};
			if (leiasr_geometry_resolve(LEIA_DEVICE_SR_QUERY_TIMEOUT_S, "create_device") &&
			    leiasr_geometry_get(&sg)) {
				g.pixel_w = (int)sg.pixel_w;
				g.pixel_h = (int)sg.pixel_h;
				if (sg.refresh_hz > 0.0f) {
					refresh_hz = sg.refresh_hz;
				}
				g.display_w_m = sg.width_m;
				g.display_h_m = sg.height_m;
				if (sg.nominal_z_m > 0.0f) {
					g.nominal_z_m = sg.nominal_z_m;
				}
				geom_src = "live SR query";
			} else {
				geom_src = "hardcoded defaults — SR has not identified the panel yet; "
				           "the device will be updated in place once it does";
			}
		}
#endif
	}

	enum u_device_alloc_flags flags =
	    (enum u_device_alloc_flags)(U_DEVICE_ALLOC_HMD | U_DEVICE_ALLOC_TRACKING_NONE);
	struct leia_hmd *hmd = U_DEVICE_ALLOCATE(struct leia_hmd, flags, 1, 0);

	hmd->log_level = U_LOGGING_INFO;

	// xrt_device methods.
	hmd->base.update_inputs = u_device_noop_update_inputs;
	hmd->base.get_tracked_pose = leia_hmd_get_tracked_pose;
	hmd->base.get_view_poses = u_device_get_view_poses;
	hmd->base.get_visibility_mask = u_device_get_visibility_mask;
	hmd->base.destroy = leia_hmd_destroy;
	hmd->base.name = XRT_DEVICE_GENERIC_HMD;
	hmd->base.device_type = XRT_DEVICE_TYPE_HMD;

	// Pose is delegated to the qwerty HMD (via pose_source), which already
	// includes the Y=1.6 standing height.  Mark our tracking origin as
	// OTHER so u_builder_setup_tracking_origins does NOT add a redundant
	// Y=1.6 offset — that would double-count the height and place
	// controllers (which share the qwerty origin) 1.6 m below the head.
	hmd->base.tracking_origin->type = XRT_TRACKING_TYPE_OTHER;

	hmd->base.hmd->view_count = 2;

	snprintf(hmd->base.str, XRT_DEVICE_NAME_LEN, "Leia 3D Display");
	snprintf(hmd->base.serial, XRT_DEVICE_NAME_LEN, "leia_display_0");

	// Rendering modes: mode 0 = 2D and mode 1 = "LeiaSR" on every platform. On
	// Windows a third entry, "Multi-viewer" (#446), follows when the
	// installed LeiaSR runtime weaves for several viewers (decided by
	// leia_plugin.c right before this call) and the runtime headers carry the
	// declared-list contract (runtime ADR-066 C1), and mode 1 is then named
	// "Default (primary viewer)" (leia_multi_viewer_entry_name()). Apps still
	// see two modes, and the runtime maps its 3D slot to the entry the screen's "3D mode"
	// names. Otherwise multi-viewer weaving is only the MULTI_VIEWER setting
	// (leia_multi_viewer.h), as it has been since the two-mode contract
	// (displayxr-runtime#2766).
	uint32_t entry_count = 2;
#ifdef LEIA_HMD_HAS_3D_ENTRIES
	if (leia_multi_viewer_declared_entries() > LEIA_MV_ENTRY_MULTI_VIEWER) {
		entry_count = 3;
		// The runtime tells the device which entry its 3D slot is
		// (OUTPUT_MODE) and asks for the default (CONFIGURED_3D_MODE).
		hmd->base.set_property = leia_hmd_set_property;
		hmd->base.get_property = leia_hmd_get_property;
	}
#endif
	hmd->entry_count = entry_count;
	hmd->base.rendering_mode_count = entry_count;
	leia_hmd_fill_rendering_modes(hmd->base.rendering_modes, entry_count);

	// Start in the 3D slot. The runtime, not this device, decides the mode an
	// app starts in (runtime ADR-065 Amendment 1, runtime #2857): it starts every
	// app in slot 1 and maps slot 1 to the screen's chosen 3D entry from
	// CONFIGURED_3D_MODE / the stored choice, so the index written here never
	// picks between "Default (primary viewer)" and "Multi-viewer".
	hmd->base.hmd->active_rendering_mode_index = LEIA_MODE_3D;

	// Head pose input.
	hmd->base.inputs[0].name = XRT_INPUT_GENERIC_HEAD_POSE;

	// Geometry: physical size, pose, eye offsets, screens/views/FOV, blend modes.
	if (!leia_hmd_setup_geometry(hmd, &g)) {
		U_LOG_E("Failed to setup Leia display device info");
		leia_hmd_destroy(&hmd->base);
		return NULL;
	}

	// No distortion for Leia display.
	u_distortion_mesh_set_none(&hmd->base);

	// Debug variables.
	u_var_add_root(hmd, "Leia 3D Display", true);
	u_var_add_pose(hmd, &hmd->pose, "pose");
	u_var_add_f32(hmd, &hmd->display_width_m, "display_width_m");
	u_var_add_f32(hmd, &hmd->display_height_m, "display_height_m");
	u_var_add_f32(hmd, &hmd->nominal_z_m, "nominal_z_m");
	u_var_add_log_level(hmd, &hmd->log_level, "log_level");

	U_LOG_W("Created Leia 3D display: %dx%d px, %.4fx%.4f m, nominal Z=%.2f m, %.1f Hz (geometry from %s)",
	        g.pixel_w, g.pixel_h, g.display_w_m, g.display_h_m, g.nominal_z_m, refresh_hz, geom_src);

	(void)refresh_hz; // Logged above; will be used for frame timing later.

#ifdef XRT_HAVE_LEIA_SR_D3D11
	// Register as the live head device so a late SR identification (the
	// watcher, a weaver coming up, a runtime get_display_info) updates it in
	// place. Applies already-published geometry immediately if any exists.
	leiasr_ready_hmd_register(&hmd->base);
#endif

	return &hmd->base;
}
