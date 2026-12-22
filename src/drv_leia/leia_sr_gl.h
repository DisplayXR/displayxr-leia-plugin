// Copyright 2025, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Leia SR OpenGL weaver wrapper for native GL compositor.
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
 * Forward declaration for the GL SR weaver holder.
 */
struct leiasr_gl;

struct leia_win_screen_origin; // leia_sr_multi_win.h

/*!
 * Create a GL SR weaver instance.
 *
 * The weaver expects a side-by-side stereo texture where:
 * - Left view is in the left half (x: 0 to view_width)
 * - Right view is in the right half (x: view_width to 2*view_width)
 *
 * No GL device/context parameters — GL context is thread-local state.
 *
 * @param max_time Maximum time in seconds to wait for SR to become ready.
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
leiasr_gl_create(double max_time,
                  void *hwnd,
                  uint32_t view_width,
                  uint32_t view_height,
                  struct leiasr_gl **out);

/*!
 * Multi-screen M6: create the GL weaver for ONE screen (create_dp_gl_for_screen),
 * the GL twin of leiasr_d3d11_create_for_screen. Binds the weaver to SR display
 * @p display_id (0 = unknown: EXTERNAL routing on the active display) with
 * EXTERNAL routing, keeps the SDK's drag phase-snap (KEEP_DRAG_SNAP) when
 * @p hwnd is the session's real window, takes its phase from
 * @ref leiasr_gl_set_present_origin when @p hwnd is NULL, and pins a simulated
 * viewer when the bound display is not the runtime's active one and has no
 * tracker of its own. v2 API only. The compositor's GL context must be current.
 * @p origin is the binding's desktop origin (NULL = unbound): it is what
 * @ref leiasr_gl_get_display_pixel_info reports, not the SR location.
 *
 * @ingroup drv_leia
 */
xrt_result_t
leiasr_gl_create_for_screen(double max_time,
                            void *hwnd,
                            uint64_t display_id,
                            const struct leia_win_screen_origin *origin,
                            struct leiasr_gl **out);

/*!
 * Multi-screen M6: the window's client-area origin on this weaver's screen
 * (device px, top-left). Applied before every weave on a windowless EXTERNAL
 * weaver; ignored by a weaver with the real window (it phases from it).
 *
 * @ingroup drv_leia
 */
void
leiasr_gl_set_present_origin(struct leiasr_gl *leiasr, int32_t panel_x, int32_t panel_y);

/*!
 * runtime ADR-060 R2 (L4): does this weaver take its phase from
 * @ref leiasr_gl_set_present_origin (EXTERNAL routing, no window)? Synchronous
 * create, so always the settled answer. False on the v1 path.
 */
bool
leiasr_gl_phases_from_present_origin(struct leiasr_gl *leiasr);

/*!
 * Drag phase-snap for the runtime-owned window holding this weaver
 * (runtime#2405): the GL twin of leiasr_d3d11_snap_window_rect. v2 weavers
 * only; false (the caller keeps its target) on the v1 path, before the weaver
 * exists, or when SR declines.
 *
 * @ingroup drv_leia
 */
bool
leiasr_gl_snap_window_rect(struct leiasr_gl *leiasr,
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
leiasr_gl_set_output_entry(struct leiasr_gl *leiasr, uint32_t mode_index);

/*!
 * Destroy a GL SR weaver instance.
 *
 * @param leiasr_ptr Pointer to instance pointer (can be NULL).
 *
 * @ingroup drv_leia
 */
void
leiasr_gl_destroy(struct leiasr_gl **leiasr_ptr);

/*!
 * Set the input stereo texture for weaving.
 *
 * @param leiasr The GL weaver instance.
 * @param stereo_texture GL texture name of the side-by-side stereo texture (GLuint).
 * @param view_width Width of one view.
 * @param view_height Height of the views.
 * @param format GL internal format of the texture (GLenum as uint32_t).
 *
 * @ingroup drv_leia
 */
void
leiasr_gl_set_input_texture(struct leiasr_gl *leiasr,
                             uint32_t stereo_texture,
                             uint32_t view_width,
                             uint32_t view_height,
                             uint32_t format);

/*!
 * Perform weaving from the stereo texture to the currently bound framebuffer.
 *
 * Before calling this function, ensure:
 * - The output framebuffer is bound (FBO 0 for window output)
 * - The viewport is set appropriately
 * - The input texture has been set via leiasr_gl_set_input_texture
 *
 * @param leiasr The GL weaver instance.
 *
 * @ingroup drv_leia
 */
void
leiasr_gl_weave(struct leiasr_gl *leiasr);

/*!
 * Get predicted eye positions from the weaver's LookaroundFilter.
 *
 * @param leiasr The GL weaver instance.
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
leiasr_gl_get_user_presence(struct leiasr_gl *leiasr);

/*!
 * The runtime's MANAGED (0) / MANUAL (1) eye-tracking mode for this DP's
 * weavers (XR_DXR_display_info; docs/specs/vendor/eye-tracking-modes.md).
 * Stored; applied to the current weaver, and to every later one, at the next
 * presence read. MANUAL needs an SR runtime with srWeaverSetTrackingLossMode
 * (leia_sr_api_tracking_loss_mode_available); otherwise the weaver stays
 * MANAGED and says so in the log. Any thread.
 */
void
leiasr_gl_set_tracking_loss_mode(struct leiasr_gl *leiasr, uint32_t mode);

bool
leiasr_gl_get_predicted_eye_positions(struct leiasr_gl *leiasr,
                                       float out_left_eye[3],
                                       float out_right_eye[3]);

/*!
 * Get the display dimensions for Kooima FOV calculation.
 * The dimensions are cached from SR::Display during initialization.
 *
 * @param leiasr The GL weaver instance.
 * @param[out] out_dims Pointer to receive the display dimensions (in meters).
 * @return true if valid display dimensions are available, false otherwise.
 *
 * @ingroup drv_leia
 */
bool
leiasr_gl_get_display_dimensions(struct leiasr_gl *leiasr, struct leiasr_display_dimensions *out_dims);

/*!
 * Get display pixel resolution, screen position, and physical size.
 *
 * @param leiasr The GL weaver instance.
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
leiasr_gl_get_display_pixel_info(struct leiasr_gl *leiasr,
                                  uint32_t *out_display_pixel_width,
                                  uint32_t *out_display_pixel_height,
                                  int32_t *out_display_screen_left,
                                  int32_t *out_display_screen_top,
                                  float *out_display_width_m,
                                  float *out_display_height_m);

/*!
 * Request display mode switch (2D/3D) via SR SwitchableLensHint.
 *
 * @param leiasr The GL weaver instance.
 * @param enable_3d true to switch to 3D mode, false for 2D mode.
 * @return true on success.
 *
 * @ingroup drv_leia
 */
bool
leiasr_gl_request_display_mode(struct leiasr_gl *leiasr, bool enable_3d);

/*!
 * #215 — when enabled (default) request_display_mode posts the wish to a
 * mailbox drained by a short-lived worker instead of calling the SR service
 * synchronously on the caller's thread; the runtime calls it from the
 * compositor frame path under its mutex.
 *
 * @param leiasr The GL weaver instance.
 * @param enabled false reverts to the old synchronous lens call.
 *
 * @ingroup drv_leia
 */
void
leiasr_gl_set_async_lens(struct leiasr_gl *leiasr, bool enabled);

/*!
 * Query hardware 3D display state from SR SwitchableLensHint.
 *
 * @param leiasr The GL weaver instance.
 * @param[out] out_is_3d true if lens is currently enabled (3D mode).
 * @return true if query succeeded (SwitchableLensHint available).
 *
 * @ingroup drv_leia
 */
bool
leiasr_gl_get_hardware_3d_state(struct leiasr_gl *leiasr, bool *out_is_3d);

/*!
 * Whether this weaver can drive the per-client SR lens hint (the channel both
 * @ref leiasr_gl_request_display_mode and the display-zones path use). Same gate
 * the D3D11/D3D12 DPs apply before advertising zone caps (#613 / ADR-027).
 *
 * @param leiasr The GL weaver instance.
 * @return true if the SwitchableLensHint is available.
 *
 * @ingroup drv_leia
 */
bool
leiasr_gl_supports_display_mode_switch(struct leiasr_gl *leiasr);

/*!
 * Report the SR backend's health (leia-plugin#158).
 *
 * DETECTION ONLY on this arm — see the #158 block in the holder struct in
 * leia_sr_gl.cpp. A generation change (the SR platform restarted underneath us) is
 * reported as LEIA_SR_BACKEND_STALE, which is the honest answer: the weaver
 * keeps returning stale eye positions with a SUCCESS code, and this arm has no
 * async create/publish machinery to rebuild behind the render thread, so
 * recovery needs the caller to recreate the display processor. The D3D11 arm
 * self-heals in place instead.
 *
 * Cheap enough to poll per-frame (the underlying generation token is cached
 * ~1 s); never blocks on the SR SDK and never throws.
 *
 * @param leiasr The GL weaver instance (NULL ⟹ LEIA_SR_BACKEND_OK —
 *               nothing to report about an instance that does not exist).
 * @return A @ref leia_sr_backend_state value, whose numbering matches the
 *         runtime's XRT_DP_BACKEND_STATE_* contract.
 *
 * @ingroup drv_leia
 */
uint32_t
leiasr_gl_poll_backend_state(struct leiasr_gl *leiasr);

#ifdef __cplusplus
}
#endif
