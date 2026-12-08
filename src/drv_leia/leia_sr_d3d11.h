// Copyright 2024-2025, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Leia SR D3D11 weaver wrapper for native D3D11 compositor.
 * @author David Fattal
 * @ingroup drv_leia
 */

#pragma once

#include "xrt/xrt_results.h"
#include "leia_types.h"
#include "leia_sr_liveness.h" // enum leia_sr_backend_state — the poll below returns it
#include "leia_sr_presence.h" // enum leia_sr_presence — per-display user presence (SR event 20)

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Forward declaration for the D3D11 SR weaver holder.
 */
struct leiasr_d3d11;

struct leia_win_screen_origin; // leia_sr_multi_win.h

/*!
 * Create a D3D11 SR weaver instance.
 *
 * The weaver expects a side-by-side stereo texture where:
 * - Left view is in the left half (x: 0 to view_width)
 * - Right view is in the right half (x: view_width to 2*view_width)
 *
 * @param max_time Maximum time in seconds to wait for SR to become ready.
 * @param d3d11_device The D3D11 device (ID3D11Device*).
 * @param d3d11_context The D3D11 immediate context (ID3D11DeviceContext*).
 * @param hwnd Window handle (HWND), NULL for fullscreen.
 * @param view_width Width of one view (half of stereo texture width).
 * @param view_height Height of the views.
 * @param[out] out Pointer to receive the created instance.
 *
 * @return XRT_SUCCESS on success.
 *
 * @ingroup drv_leia
 */
xrt_result_t
leiasr_d3d11_create(double max_time,
                    void *d3d11_device,
                    void *d3d11_context,
                    void *hwnd,
                    uint32_t view_width,
                    uint32_t view_height,
                    struct leiasr_d3d11 **out);

/*!
 * #144: like leiasr_d3d11_create but returns IMMEDIATELY with a pending
 * handle; a detached worker runs the real SDK creation (SR-service retry
 * loops, correction-texture disk I/O, senses start — seconds) and publishes
 * atomically. Until then every entry point degrades exactly as a NULL
 * weaver would (weave/eye-pos return false, the DP flat-blits), and
 * leiasr_d3d11_request_display_mode records the lens wish for application
 * at publish. Enables ID3D11Multithread protection on the immediate context
 * (v1 construction and both arms' destructors touch it off-thread).
 *
 * @ingroup drv_leia
 */
xrt_result_t
leiasr_d3d11_create_async(double max_time,
                          void *d3d11_device,
                          void *d3d11_context,
                          void *hwnd,
                          uint32_t view_width,
                          uint32_t view_height,
                          struct leiasr_d3d11 **out);

/*!
 * Multi-screen M6: create the weaver for ONE screen (create_dp_d3d11_for_screen).
 * Like the two creates above, plus: the weaver is bound to @p display_id (0 =
 * unknown: EXTERNAL routing on the active display) with EXTERNAL routing, keeps
 * the SDK's drag snap only when @p hwnd is real, phases from
 * @ref leiasr_d3d11_set_present_origin when @p hwnd is NULL, and pins a
 * simulated viewer when the bound display is not the runtime's active
 * (tracked) one. @p async selects the #144 worker create. @p origin is the
 * binding's desktop origin (NULL = unbound): it is what
 * @ref leiasr_d3d11_get_display_pixel_info reports, not the SR location.
 */
xrt_result_t
leiasr_d3d11_create_for_screen(double max_time,
                               void *d3d11_device,
                               void *d3d11_context,
                               void *hwnd,
                               uint64_t display_id,
                               const struct leia_win_screen_origin *origin,
                               bool async,
                               struct leiasr_d3d11 **out);

/*!
 * Multi-screen M6: where the window's client area sits on this weaver's
 * screen (device px, relative to the screen's top-left; may be negative).
 * Applied before every weave on a windowless EXTERNAL weaver; ignored by a
 * weaver that has the real window (the SDK derives its phase from it).
 */
void
leiasr_d3d11_set_present_origin(struct leiasr_d3d11 *leiasr, int32_t panel_x, int32_t panel_y);

/*!
 * runtime ADR-060 R2 (L4): does this weaver take its phase from
 * @ref leiasr_d3d11_set_present_origin (EXTERNAL routing, no window)?
 * @p out_known is false while an async create is still pending — the plan is
 * not settled yet; the caller then predicts from the probe's routing caps.
 */
bool
leiasr_d3d11_phases_from_present_origin(struct leiasr_d3d11 *leiasr, bool *out_known);

/*!
 * Destroy a D3D11 SR weaver instance.
 *
 * @param leiasr The instance to destroy (can be NULL).
 *
 * @ingroup drv_leia
 */
void
leiasr_d3d11_destroy(struct leiasr_d3d11 **leiasr_ptr);

/*!
 * #144: non-blocking destroy — SDK teardown (weaver destroy, SRContext
 * teardown, a context Flush) runs on a detached reaper thread, so callers
 * on the service critical path (DP destroy under render_mutex on close /
 * deactivate) return immediately. A still-pending async create is cancelled
 * and cleaned up by its own worker.
 *
 * @ingroup drv_leia
 */
void
leiasr_d3d11_destroy_async(struct leiasr_d3d11 **leiasr_ptr);

/*!
 * #144: block until an async create publishes (or fails/cancels), bounded.
 * For one-shot capability queries that must see the real weaver (e.g. the
 * in-process compositors' create-time zone-caps probe).
 *
 * #567: only the weaver's FIRST call waits, and only while no create attempt
 * has failed (leiasr_caps_query_may_wait); every other call answers at once.
 * A caller that re-asks per frame (the service's weave path) never blocks.
 *
 * @return true if the weaver is ready and usable.
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d11_wait_ready(struct leiasr_d3d11 *leiasr, uint32_t timeout_ms);

/*!
 * Set the input stereo texture for weaving.
 *
 * @param leiasr The D3D11 weaver instance.
 * @param stereo_srv Shader resource view of the side-by-side stereo texture (ID3D11ShaderResourceView*).
 * @param view_width Width of one view.
 * @param view_height Height of the views.
 * @param format DXGI format of the texture.
 *
 * @ingroup drv_leia
 */
void
leiasr_d3d11_set_input_texture(struct leiasr_d3d11 *leiasr,
                               void *stereo_srv,
                               uint32_t view_width,
                               uint32_t view_height,
                               uint32_t format);

/*!
 * Perform weaving from the stereo texture to the current render target.
 *
 * Before calling this function, ensure:
 * - The output render target is bound via OMSetRenderTargets
 * - The viewport and scissor rect are set
 * - The input texture has been set via leiasr_d3d11_set_input_texture
 *
 * @param leiasr The D3D11 weaver instance.
 *
 * @ingroup drv_leia
 */
/*!
 * Runtime timing feedback (set_frame_timing): measured weave→scanout of the
 * last completed frame (0 = unknown) + display refresh period (0 = unknown).
 */
void
leiasr_d3d11_set_predicted_scanout(struct leiasr_d3d11 *leiasr, uint64_t predicted_weave_to_scanout_ns);

void
leiasr_d3d11_set_frame_timing(struct leiasr_d3d11 *leiasr,
                              uint64_t weave_to_scanout_ns,
                              uint64_t frame_period_ns);

void
leiasr_d3d11_weave(struct leiasr_d3d11 *leiasr);

/*!
 * Get predicted eye positions from the weaver's LookaroundFilter.
 *
 * @param leiasr The D3D11 weaver instance.
 * @param[out] out_left_eye Left eye position in meters (x, y, z).
 * @param[out] out_right_eye Right eye position in meters (x, y, z).
 *
 * @return true if valid eye positions are available.
 *
 * @ingroup drv_leia
 */
/*!
 * This weaver's own display's user presence (SR event 20, LeiaSR q4 line):
 * UNKNOWN unless the SR runtime offers the per-display event and this
 * display's camera has reported a face since the weaver came up.
 * Lock-free; any thread.
 *
 * @ingroup drv_leia
 */
enum leia_sr_presence
leiasr_d3d11_get_user_presence(struct leiasr_d3d11 *leiasr);

/*!
 * The runtime's MANAGED (0) / MANUAL (1) eye-tracking mode for this DP's
 * weavers (XR_DXR_display_info; docs/specs/vendor/eye-tracking-modes.md).
 * Stored; applied to the current weaver, and to every later one, at the next
 * presence read. MANUAL needs an SR runtime with srWeaverSetTrackingLossMode
 * (leia_sr_api_tracking_loss_mode_available); otherwise the weaver stays
 * MANAGED and says so in the log. Any thread.
 */
void
leiasr_d3d11_set_tracking_loss_mode(struct leiasr_d3d11 *leiasr, uint32_t mode);

/*!
 * The runtime's keep-tracking request (set_keep_tracking: a 3D share is fed
 * from this session). Stored; applied at the next presence read
 * (leia_sr_v2_sync_keep_tracking). Any thread.
 */
void
leiasr_d3d11_set_keep_tracking(struct leiasr_d3d11 *leiasr, bool keep);

bool
leiasr_d3d11_get_predicted_eye_positions(struct leiasr_d3d11 *leiasr,
                                         float out_left_eye[3],
                                         float out_right_eye[3]);

/*!
 * Eye positions (metres) predicted for @p target_ns, a time on the
 * `os_monotonic_get_ns()` clock at which the frame's scan-out starts, through
 * srWeaverPredictEyePositionsAt. False when the SDK or the installed SR
 * runtime has no such call, the clock is not the documented one, or the call
 * fails: the caller then keeps the weaver's own predicted eyes. Any thread.
 *
 * The SR call answers "now" for a time in the past and stops at 150 ms ahead,
 * both silently; each is logged here once, so a broken target does not pass
 * for a working one.
 */
bool
leiasr_d3d11_predict_eye_positions_at(struct leiasr_d3d11 *leiasr,
                                      uint64_t target_ns,
                                      float out_left_eye[3],
                                      float out_right_eye[3]);

/*!
 * Configure sRGB conversion in the weaver shader.
 *
 * @param leiasr The D3D11 weaver instance.
 * @param read_srgb Convert from sRGB to linear when reading input.
 * @param write_srgb Convert from linear to sRGB when writing output.
 *
 * @ingroup drv_leia
 */
void
leiasr_d3d11_set_srgb_conversion(struct leiasr_d3d11 *leiasr,
                                 bool read_srgb,
                                 bool write_srgb);

/*!
 * Set the weaver latency in frames.
 *
 * @param leiasr The D3D11 weaver instance.
 * @param latency_frames Number of frames of latency to predict for.
 *
 * @ingroup drv_leia
 */
void
leiasr_d3d11_set_latency_in_frames(struct leiasr_d3d11 *leiasr,
                                   uint64_t latency_frames);

/*!
 * Check if the weaver is ready to use.
 *
 * @param leiasr The D3D11 weaver instance.
 * @return true if the weaver is ready.
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d11_is_ready(struct leiasr_d3d11 *leiasr);

/*!
 * Can this weaver composite a 2D over-layer (LeiaSR ST-5788)? Probes the SR
 * runtime once per weaver (srWeaverSetComposeOrder(2D_OVER), sticky) and
 * caches the answer. False on the v1 weaver, a not-ready weaver, an SR runtime
 * without the capability, or a build without DXR_LEIA_HAS_SR_COMPOSE.
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d11_compose_available(struct leiasr_d3d11 *leiasr);

/*!
 * Does the weaver write the FILTERED 2D-layer coverage into the output alpha
 * when it composites (SR_COMPOSE_ORDER_2D_OVER_COVERAGE)? False when compose
 * is unavailable or the installed SR runtime only knows 2D_OVER (output alpha
 * stays 1.0 there).
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d11_compose_writes_coverage(struct leiasr_d3d11 *leiasr);

/*!
 * How the weaver's input views / render target are encoded, for
 * leiasr_d3d11_set_color_encoding. The values are the SR runtime's
 * (srWeaverSetColorEncoding, LeiaSR ST-5875) and must not change.
 *
 * @ingroup drv_leia
 */
enum leiasr_color_encoding
{
	LEIASR_COLOR_ENCODING_AUTO = 0,   //!< decided from the surface format (the SR default)
	LEIASR_COLOR_ENCODING_SRGB = 1,   //!< sRGB-encoded, whatever the format says
	LEIASR_COLOR_ENCODING_LINEAR = 2, //!< linear light (scRGB on a float target)
	LEIASR_COLOR_ENCODING_PQ = 3,     //!< SMPTE ST 2084, 203 cd/m^2 = linear 1.0
};

//! Short name of an encoding, for logs.
const char *
leiasr_color_encoding_str(enum leiasr_color_encoding e);

/*!
 * Can the INSTALLED SR runtime take an explicit colour-encoding declaration
 * (srWeaverSetColorEncoding) on this weaver? True when the process runs the SR
 * v2 API, the runtime's dispatch table carries the function, and no call has
 * failed with "runtime predates it" / "backend cannot" (that disables it for
 * the process). Never calls into the weaver, so it is safe from any thread and
 * before the weaver is ready. False on the v1 weaver and on a build without
 * the SR v2 API. The first real leiasr_d3d11_set_color_encoding is the probe.
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d11_color_encoding_available(struct leiasr_d3d11 *leiasr);

/*!
 * Declare the (input, output) encoding pair for the next weaves. Calls the SR
 * runtime only when the pair differs from what this weaver already has (a new
 * weaver starts at (AUTO, AUTO)); sticky in SR. An explicit side overrides the
 * shader sRGB pair (leiasr_d3d11_set_srgb_conversion) for that side; AUTO
 * hands it back.
 *
 * @return true when the weaver now runs @p input / @p output; false when the
 *         weaver is not ready, is v1, or the SR runtime refused (a "runtime
 *         predates it" answer disables the function for the process; logged
 *         once).
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d11_set_color_encoding(struct leiasr_d3d11 *leiasr,
                                enum leiasr_color_encoding input,
                                enum leiasr_color_encoding output);

/*!
 * XR_DXR_weave v15: the app's lens-filter strength for the 2D layer, [0,1], or
 * negative for the SR runtime's default (sr_config / compiled 0.6). Forwarded
 * to srWeaverSetComposeFilterStrength (LeiaSR ST-5799) ONLY when it changes,
 * since the SR setting is sticky per weaver; a recreated weaver starts at the
 * default again. No-op without DXR_LEIA_HAS_SR_COMPOSE_STRENGTH or on the v1
 * weaver; FUNCTION_UNSUPPORTED (older SR runtime) is logged once.
 *
 * @ingroup drv_leia
 */
void
leiasr_d3d11_set_compose_filter_strength(struct leiasr_d3d11 *leiasr, float strength);

/*!
 * Hand the weaver this frame's 2D over-layer (runtime set_overlay_2d, ADR-027
 * Amendment) for the NEXT leiasr_d3d11_weave: the weaver composites it over the
 * woven views in encoded space and band-limits it for the lens (LeiaSR
 * ST-5788). Layer: viewport-sized, premultiplied RGBA8/BGRA8 UNORM, encoded
 * sRGB, alpha = 2D coverage. NULL clears. @p layer_unchanged (XR_DXR_weave v14):
 * the caller declared the layer's pixels identical to the previous frame's, so
 * the weaver may reuse its cached prefilter (srWeaverSetComposeLayerUnchanged,
 * slot 94; an SR runtime without it simply re-filters).
 *
 * @return true when the layer will be composited by the next weave; false on
 *         the v1 weaver, a not-ready weaver, an SR runtime without the
 *         capability (probed once per weaver), a build without
 *         DXR_LEIA_HAS_SR_COMPOSE, or NULL.
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d11_set_compose_layer(struct leiasr_d3d11 *leiasr, void *layer_srv, bool layer_unchanged);

/*!
 * Check if the weaver's HWND is still valid.
 * Use this for debugging "window handle is invalid" errors from SR SDK.
 *
 * @param leiasr The D3D11 weaver instance.
 * @param hwnd Window handle to check (HWND).
 * @return true if the window is valid and on a monitor.
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d11_check_window_valid(struct leiasr_d3d11 *leiasr, void *hwnd);

/*!
 * Get the display dimensions for Kooima FOV calculation.
 * The dimensions are cached from SR::Display during initialization.
 *
 * @param leiasr The D3D11 weaver instance.
 * @param[out] out_dims Pointer to receive the display dimensions (in meters).
 * @return true if valid display dimensions are available, false otherwise.
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d11_get_display_dimensions(struct leiasr_d3d11 *leiasr, struct leiasr_display_dimensions *out_dims);

/*!
 * Get display pixel resolution, screen position, and physical size.
 * Used for computing window metrics (adaptive FOV and eye offset).
 * A per-screen weaver reports its binding's desktop origin; every other
 * weaver the SR location cached at create.
 *
 * @param leiasr The D3D11 weaver instance.
 * @param[out] out_display_pixel_width Display width in pixels.
 * @param[out] out_display_pixel_height Display height in pixels.
 * @param[out] out_display_screen_left Display left edge in screen coords.
 * @param[out] out_display_screen_top Display top edge in screen coords.
 * @param[out] out_display_width_m Display physical width in meters.
 * @param[out] out_display_height_m Display physical height in meters.
 * @return true if all values are valid.
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d11_get_display_pixel_info(struct leiasr_d3d11 *leiasr,
                                     uint32_t *out_display_pixel_width,
                                     uint32_t *out_display_pixel_height,
                                     int32_t *out_display_screen_left,
                                     int32_t *out_display_screen_top,
                                     float *out_display_width_m,
                                     float *out_display_height_m);

/*!
 * Get the recommended view texture dimensions from the SR display.
 * These dimensions are queried from the SR SDK during weaver creation and should
 * be used for creating swapchains and the compositor stereo texture.
 *
 * @param leiasr The D3D11 weaver instance.
 * @param[out] out_width Recommended width per view (single eye).
 * @param[out] out_height Recommended height per view.
 * @return true if valid dimensions are available, false otherwise.
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d11_get_recommended_view_dimensions(struct leiasr_d3d11 *leiasr,
                                              uint32_t *out_width,
                                              uint32_t *out_height);

/*!
 * Query recommended view texture dimensions and display refresh rate from SR
 * display without creating a weaver.
 *
 * This is a standalone function that can be called early during initialization
 * to get the recommended dimensions before creating swapchains. It creates a
 * temporary SR context, queries the display, and cleans up.
 *
 * @param max_time Maximum time in seconds to wait for SR to become ready.
 * @param[out] out_width Recommended width per view (single eye).
 * @param[out] out_height Recommended height per view.
 * @param[out] out_refresh_rate_hz Display refresh rate in Hz (NULL to skip).
 * @param[out] out_native_width Native display width in pixels (NULL to skip).
 * @param[out] out_native_height Native display height in pixels (NULL to skip).
 * @return true if valid dimensions were obtained, false otherwise.
 *
 * @ingroup drv_leia
 */
bool
leiasr_query_recommended_view_dimensions(double max_time,
                                          uint32_t *out_width,
                                          uint32_t *out_height,
                                          float *out_refresh_rate_hz,
                                          uint32_t *out_native_width,
                                          uint32_t *out_native_height);

/*!
 * Get predicted eye positions using the shared SR LookaroundFilter.
 *
 * This is a static query that uses the SR SDK's shared face tracking resources.
 * It can be called without a weaver instance for getting eye positions for
 * multiple clients that share the same face tracker.
 *
 * @param[out] out_left_eye Left eye position in meters (x, y, z).
 * @param[out] out_right_eye Right eye position in meters (x, y, z).
 *
 * @return true if valid eye positions are available.
 *
 * @ingroup drv_leia
 */
bool
leiasr_static_get_predicted_eye_positions(float out_left_eye[3],
                                          float out_right_eye[3]);

/*!
 * Get display dimensions using the SR SDK's static display info.
 *
 * This is a static query that can be called without a weaver instance.
 * Uses cached display dimensions from SR SDK initialization.
 *
 * @param[out] out_dims Pointer to receive the display dimensions (in meters).
 * @return true if valid display dimensions are available, false otherwise.
 *
 * @ingroup drv_leia
 */
bool
leiasr_static_get_display_dimensions(struct leiasr_display_dimensions *out_dims);

/*!
 * Request display mode switch (2D/3D) via SR SwitchableLensHint.
 *
 * @param leiasr The D3D11 weaver instance.
 * @param enable_3d true to switch to 3D mode, false for 2D mode.
 * @return true on success.
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d11_request_display_mode(struct leiasr_d3d11 *leiasr, bool enable_3d);

/*!
 * #215 — when enabled (default) request_display_mode posts the wish to a
 * mailbox drained by a short-lived worker instead of calling the SR service
 * synchronously on the caller's thread; the runtime calls it from the
 * compositor frame path under its mutex.
 *
 * @param leiasr The D3D11 weaver instance.
 * @param enabled false reverts to the old synchronous lens call.
 *
 * @ingroup drv_leia
 */
void
leiasr_d3d11_set_async_lens(struct leiasr_d3d11 *leiasr, bool enabled);

/*!
 * Check if the SR display supports 2D/3D mode switching.
 *
 * @param leiasr The D3D11 weaver instance.
 * @return true if SwitchableLensHint is available.
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d11_supports_display_mode_switch(struct leiasr_d3d11 *leiasr);

/*!
 * Query hardware 3D display state from SR SwitchableLensHint.
 *
 * @param leiasr The D3D11 weaver instance.
 * @param[out] out_is_3d true if lens is currently enabled (3D mode).
 * @return true if query succeeded (SwitchableLensHint available).
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d11_get_hardware_3d_state(struct leiasr_d3d11 *leiasr, bool *out_is_3d);

/*!
 * Snap a proposed window rect to the nearest interlace-phase-aligned screen
 * position (#625 window-drag phase lock). Drives the SR SDK's real SnapToPhase
 * through a service-owned hidden probe window bound to its own SR weaver (the
 * weaver's WndProc subclass carries the snap; the probe is created lazily on the
 * first call and never weaves). Only the top-left is snapped.
 *
 * Must be called on a single consistent thread (the WndProc dispatch is
 * thread-affine) and serialized against the weave (shared immediate context).
 *
 * @param leiasr   The D3D11 weaver instance.
 * @param origin_x Drag-start window left, absolute screen px.
 * @param origin_y Drag-start window top, absolute screen px.
 * @param target_x Proposed window left, absolute screen px.
 * @param target_y Proposed window top, absolute screen px.
 * @param[out] out_x Phase-snapped window left, absolute screen px.
 * @param[out] out_y Phase-snapped window top, absolute screen px.
 * @return true if a snap was produced; false ⟹ caller uses target unchanged.
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d11_snap_window_rect(struct leiasr_d3d11 *leiasr,
                              int32_t origin_x,
                              int32_t origin_y,
                              int32_t target_x,
                              int32_t target_y,
                              int32_t *out_x,
                              int32_t *out_y);

/*!
 * Which declared rendering-mode entry this weaver's display processor draws
 * (the DP's `set_output_entry` slot, runtime ADR-047 Amendment 10). A 3D entry
 * selects the multi-viewer value applied before the next weave:
 * "Multi-viewer" forces it on, "Default (primary viewer)" follows the
 * MULTI_VIEWER setting (leia_multi_viewer.h). The 2D entry and an index outside the list change
 * nothing. A weaver never told follows the head device's entry. No SR call
 * here; safe while the weaver is still being created.
 */
void
leiasr_d3d11_set_output_entry(struct leiasr_d3d11 *leiasr, uint32_t mode_index);

/*!
 * Re-bind the LIVE weaver to a different window (displayxr-runtime#1008).
 *
 * The SR SDK supports this on both API families — v1
 * `SR::IWeaverBase1::setWindowHandle()`, v2 `srWeaverSetWindowHandle()` — so a
 * focus change that moves the panel's present ownership from one HWND to
 * another costs a single SDK call instead of the ~200 ms create/publish/retire
 * of a whole new weaver (during which the runtime flat-blits).
 *
 * The new window MUST be on the same display: this re-binds the weaver's
 * position/phase reference only; it does not re-query the panel, re-create the
 * correction textures, or touch the hardware lens state.
 *
 * Bounded — no blocking waits. Safe to call while a #144 async create is still
 * pending: the handle is recorded and applied by the creating worker at publish
 * (same mechanism as the pending lens wish), and the call still reports success
 * because the weaver that eventually publishes will be bound to it.
 *
 * @param leiasr The D3D11 weaver instance.
 * @param hwnd   The new window handle (HWND); must be non-NULL.
 * @return true if the re-bind was performed (or recorded for a pending create);
 *         false ⟹ unsupported/failed, caller falls back to destroy+recreate.
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d11_set_window(struct leiasr_d3d11 *leiasr, void *hwnd);

/*!
 * Poll the SR backend's health, and SELF-HEAL a restarted SR platform
 * (leia-plugin#158).
 *
 * Polling this is not passive: observing a change in the SR platform's
 * generation token is what ARMS the in-place reconnect, so a caller that never
 * polls never self-heals. It is cheap by construction (the token is cached
 * ~1 s inside leia_sr_liveness_platform_generation) and non-blocking — the
 * rebuild runs on a detached worker exactly like the #144 async create.
 *
 * "In place" means the @ref leiasr_d3d11 pointer and the owning
 * xrt_display_processor keep their addresses across the rebuild; the caller
 * needs no lifecycle reaction. While it runs, every other entry point degrades
 * exactly as it does during an async create (weave/eye-pos return false, the DP
 * flat-blits) — typically for a few hundred ms.
 *
 * @param leiasr The D3D11 weaver instance (NULL ⟹ LEIA_SR_BACKEND_OK: nothing
 *               to report about an instance that does not exist).
 * @return A @ref leia_sr_backend_state value, whose numbering matches the
 *         runtime's XRT_DP_BACKEND_STATE_* contract. This arm never returns
 *         STALE — it self-heals instead.
 *
 * @ingroup drv_leia
 */
uint32_t
leiasr_d3d11_poll_backend_state(struct leiasr_d3d11 *leiasr);

#ifdef __cplusplus
}
#endif
