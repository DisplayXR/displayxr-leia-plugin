// Copyright 2025, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Leia SR D3D12 weaver wrapper for native D3D12 compositor.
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
 * Forward declaration for the D3D12 SR weaver holder.
 */
struct leiasr_d3d12;

struct leia_win_screen_origin; // leia_sr_multi_win.h

/*!
 * Create a D3D12 SR weaver instance.
 *
 * The weaver expects a side-by-side atlas texture where:
 * - Left view is in the left half (x: 0 to view_width)
 * - Right view is in the right half (x: view_width to 2*view_width)
 *
 * @param max_time Maximum time in seconds to wait for SR to become ready.
 * @param d3d12_device The D3D12 device (ID3D12Device*).
 * @param d3d12_command_queue The D3D12 command queue (ID3D12CommandQueue*).
 * @param hwnd Window handle (HWND), NULL for fullscreen.
 * @param view_width Width of one view (half of atlas texture width).
 * @param view_height Height of the views.
 * @param[out] out Pointer to receive the created instance.
 *
 * @return XRT_SUCCESS on success.
 *
 * @ingroup drv_leia
 */
xrt_result_t
leiasr_d3d12_create(double max_time,
                    void *d3d12_device,
                    void *d3d12_command_queue,
                    void *hwnd,
                    uint32_t view_width,
                    uint32_t view_height,
                    struct leiasr_d3d12 **out);

/*!
 * Multi-screen M6: create the weaver for ONE screen (create_dp_d3d12_for_screen),
 * the D3D12 twin of leiasr_d3d11_create_for_screen. Like
 * @ref leiasr_d3d12_create, plus: the weaver is bound to @p display_id (0 =
 * unknown: EXTERNAL routing on the active display) with EXTERNAL routing,
 * keeps the SDK's drag snap only when @p hwnd is real, phases from
 * @ref leiasr_d3d12_set_present_origin when @p hwnd is NULL, and pins a
 * simulated viewer when the bound display is not the runtime's active
 * (tracked) one and it has no tracker of its own. Synchronous (this arm has
 * no async create). @p origin is the binding's desktop origin (NULL =
 * unbound): it is what @ref leiasr_d3d12_get_display_pixel_info reports, not
 * the SR location.
 *
 * @ingroup drv_leia
 */
xrt_result_t
leiasr_d3d12_create_for_screen(double max_time,
                               void *d3d12_device,
                               void *d3d12_command_queue,
                               void *hwnd,
                               uint64_t display_id,
                               const struct leia_win_screen_origin *origin,
                               struct leiasr_d3d12 **out);

/*!
 * Multi-screen M6: where the window's client area sits on this weaver's
 * screen (device px, relative to the screen's top-left; may be negative).
 * Applied before every weave on a windowless EXTERNAL weaver; ignored by a
 * weaver that has the real window (the SDK derives its phase from it).
 *
 * @ingroup drv_leia
 */
void
leiasr_d3d12_set_present_origin(struct leiasr_d3d12 *leiasr, int32_t panel_x, int32_t panel_y);

/*!
 * runtime ADR-060 R2 (L4): does this weaver take its phase from
 * @ref leiasr_d3d12_set_present_origin (EXTERNAL routing, no window)? The
 * D3D12 twin of leiasr_d3d11_phases_from_present_origin. That one also
 * reports "not known yet" for its async create; this arm's create is
 * synchronous, so the answer is always the settled one — what SR actually
 * accepted, after any routing fallback. False on the v1 path.
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d12_phases_from_present_origin(struct leiasr_d3d12 *leiasr);

/*!
 * Drag phase-snap for the runtime-owned window holding this weaver
 * (runtime#2405): the D3D12 twin of leiasr_d3d11_snap_window_rect. v2 weavers
 * only; false (the caller keeps its target) on the v1 path, before the weaver
 * exists, or when SR declines.
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d12_snap_window_rect(struct leiasr_d3d12 *leiasr,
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
leiasr_d3d12_set_output_entry(struct leiasr_d3d12 *leiasr, uint32_t mode_index);

/*!
 * Destroy a D3D12 SR weaver instance.
 *
 * @param leiasr_ptr Pointer to the instance pointer (set to NULL on return).
 *
 * @ingroup drv_leia
 */
void
leiasr_d3d12_destroy(struct leiasr_d3d12 **leiasr_ptr);

/*!
 * Set the input atlas texture for weaving.
 *
 * @param leiasr The D3D12 weaver instance.
 * @param stereo_resource The atlas texture resource (ID3D12Resource*).
 * @param view_width Width of one view.
 * @param view_height Height of the views.
 * @param format DXGI format of the texture (DXGI_FORMAT as uint32_t).
 *
 * @ingroup drv_leia
 */
void
leiasr_d3d12_set_input_texture(struct leiasr_d3d12 *leiasr,
                               void *stereo_resource,
                               uint32_t view_width,
                               uint32_t view_height,
                               uint32_t format);

/*!
 * Set the output render target format so the weaver can create its pipeline state.
 *
 * Must be called before the first weave() call, otherwise the weaver's
 * internal pipeline state will be null and weaving will silently no-op.
 *
 * @param leiasr The D3D12 weaver instance.
 * @param format DXGI format of the output render target (DXGI_FORMAT as uint32_t).
 *
 * @ingroup drv_leia
 */
void
leiasr_d3d12_set_output_format(struct leiasr_d3d12 *leiasr, uint32_t format);

/*!
 * Perform weaving from the atlas texture to the render target.
 *
 * Records draw commands onto the provided command list. The viewport
 * parameters define a sub-rect within the render target where weaving
 * occurs. The SR SDK weaver uses viewport_x/y in its phase calculation:
 *   xOffset = window_WeavingX + viewport_x
 *   yOffset = window_WeavingY + viewport_y
 *
 * #740: viewport_x/y are WINDOW-GLOBAL and in practice always (0,0). This DP
 * weaves ONCE per frame over the whole bound window, so the only offset the
 * term can carry is the content's origin within that window — which a
 * full-window weave anchored at that window's client origin puts at (0,0) by
 * construction. Zone rects position content in the composited atlas and drive
 * the wish mask; they never enter the weave geometry (ADR-027).
 *
 * There is deliberately NO phase-only offset parameter. v2.0.1 added one (#95)
 * to add back a WS_CHILD pane's offset within a foreign container, on the
 * premise that SR anchors window_WeavingX to the app's top-level container.
 * That premise is refuted — SR phases from the HWND handed to
 * CreateDX12Weaver, and the D3D11 DP, which never had the correction, shows
 * the same docked behaviour. The offset only ever contributed an error of
 * (pane_offset mod lens pitch): a uniform random phase per dock layout.
 *
 * @param leiasr The D3D12 weaver instance.
 * @param command_list The command list (ID3D12GraphicsCommandList*).
 * @param viewport_x Left edge of the viewport sub-rect within the render target.
 * @param viewport_y Top edge of the viewport sub-rect within the render target.
 * @param viewport_width Width of the viewport sub-rect.
 * @param viewport_height Height of the viewport sub-rect.
 *
 * @ingroup drv_leia
 */
/*!
 * Runtime timing feedback (set_frame_timing): measured weave→scanout of the
 * last completed frame (0 = unknown) + display refresh period (0 = unknown).
 */
void
leiasr_d3d12_set_predicted_scanout(struct leiasr_d3d12 *leiasr, uint64_t predicted_weave_to_scanout_ns);

void
leiasr_d3d12_set_frame_timing(struct leiasr_d3d12 *leiasr,
                              uint64_t weave_to_scanout_ns,
                              uint64_t frame_period_ns);

void
leiasr_d3d12_weave(struct leiasr_d3d12 *leiasr,
                   void *command_list,
                   int32_t viewport_x,
                   int32_t viewport_y,
                   uint32_t viewport_width,
                   uint32_t viewport_height);

/*!
 * Get predicted eye positions from the weaver's LookaroundFilter.
 *
 * @param leiasr The D3D12 weaver instance.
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
leiasr_d3d12_get_user_presence(struct leiasr_d3d12 *leiasr);

/*!
 * The runtime's MANAGED (0) / MANUAL (1) eye-tracking mode for this DP's
 * weavers (XR_DXR_display_info; docs/specs/vendor/eye-tracking-modes.md).
 * Stored; applied to the current weaver, and to every later one, at the next
 * presence read. MANUAL needs an SR runtime with srWeaverSetTrackingLossMode
 * (leia_sr_api_tracking_loss_mode_available); otherwise the weaver stays
 * MANAGED and says so in the log. Any thread.
 */
void
leiasr_d3d12_set_tracking_loss_mode(struct leiasr_d3d12 *leiasr, uint32_t mode);

bool
leiasr_d3d12_get_predicted_eye_positions(struct leiasr_d3d12 *leiasr,
                                         float out_left_eye[3],
                                         float out_right_eye[3]);

/*!
 * Eyes predicted for an absolute time (CLOCK_MONOTONIC ns), from SR's
 * srWeaverPredictEyePositionsAt. Same contract as the D3D11 arm's
 * leiasr_d3d11_predict_eye_positions_at. Any thread.
 */
bool
leiasr_d3d12_predict_eye_positions_at(struct leiasr_d3d12 *leiasr,
                                      uint64_t target_ns,
                                      float out_left_eye[3],
                                      float out_right_eye[3]);

/*!
 * Get the display dimensions for Kooima FOV calculation.
 *
 * @param leiasr The D3D12 weaver instance.
 * @param[out] out_dims Pointer to receive the display dimensions (in meters).
 * @return true if valid display dimensions are available.
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d12_get_display_dimensions(struct leiasr_d3d12 *leiasr,
                                    struct leiasr_display_dimensions *out_dims);

/*!
 * Get display pixel resolution, screen position, and physical size.
 *
 * @param leiasr The D3D12 weaver instance.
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
leiasr_d3d12_get_display_pixel_info(struct leiasr_d3d12 *leiasr,
                                     uint32_t *out_display_pixel_width,
                                     uint32_t *out_display_pixel_height,
                                     int32_t *out_display_screen_left,
                                     int32_t *out_display_screen_top,
                                     float *out_display_width_m,
                                     float *out_display_height_m);

/*!
 * Request display mode switch (2D/3D) via SR SwitchableLensHint.
 *
 * @param leiasr The D3D12 weaver instance.
 * @param enable_3d true to switch to 3D mode, false for 2D mode.
 * @return true on success.
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d12_request_display_mode(struct leiasr_d3d12 *leiasr, bool enable_3d);

/*!
 * #215 — when enabled (default) request_display_mode posts the wish to a
 * mailbox drained by a short-lived worker instead of calling the SR service
 * synchronously on the caller's thread; the runtime calls it from the
 * compositor frame path under its mutex.
 *
 * @param leiasr The D3D12 weaver instance.
 * @param enabled false reverts to the old synchronous lens call.
 *
 * @ingroup drv_leia
 */
void
leiasr_d3d12_set_async_lens(struct leiasr_d3d12 *leiasr, bool enabled);

/*!
 * Whether the per-client SR lens hint channel exists (the same gate as
 * @ref leiasr_d3d12_request_display_mode support). Used by the display-zones
 * DP path to advertise zone capability — zones drive the panel through the
 * lens hint, so without it there is nothing to switch.
 *
 * @param leiasr The D3D12 weaver instance.
 * @return true if SwitchableLensHint is available.
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d12_supports_display_mode_switch(struct leiasr_d3d12 *leiasr);

/*!
 * Query hardware 3D display state from SR SwitchableLensHint.
 *
 * @param leiasr The D3D12 weaver instance.
 * @param[out] out_is_3d true if lens is currently enabled (3D mode).
 * @return true if query succeeded (SwitchableLensHint available).
 *
 * @ingroup drv_leia
 */
bool
leiasr_d3d12_get_hardware_3d_state(struct leiasr_d3d12 *leiasr, bool *out_is_3d);

/*!
 * Report the SR backend's health (leia-plugin#158).
 *
 * DETECTION ONLY on this arm — see the #158 block in the holder struct in
 * leia_sr_d3d12.cpp. A generation change (the SR platform restarted underneath us) is
 * reported as LEIA_SR_BACKEND_STALE, which is the honest answer: the weaver
 * keeps returning stale eye positions with a SUCCESS code, and this arm has no
 * async create/publish machinery to rebuild behind the render thread, so
 * recovery needs the caller to recreate the display processor. The D3D11 arm
 * self-heals in place instead.
 *
 * Cheap enough to poll per-frame (the underlying generation token is cached
 * ~1 s); never blocks on the SR SDK and never throws.
 *
 * @param leiasr The D3D12 weaver instance (NULL ⟹ LEIA_SR_BACKEND_OK —
 *               nothing to report about an instance that does not exist).
 * @return A @ref leia_sr_backend_state value, whose numbering matches the
 *         runtime's XRT_DP_BACKEND_STATE_* contract.
 *
 * @ingroup drv_leia
 */
uint32_t
leiasr_d3d12_poll_backend_state(struct leiasr_d3d12 *leiasr);

#ifdef __cplusplus
}
#endif
