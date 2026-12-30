#pragma once

#include "xrt/xrt_results.h"
#include "xrt/xrt_config_vulkan.h" // VK_USE_PLATFORM_WIN32_KHR etc.
#include "xrt/xrt_windows.h"       // windows.h with proper defines (before vulkan.h)
#include "leia_types.h"
#include "leia_sr_liveness.h" // enum leia_sr_backend_state — the poll below returns it

#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Forward declaration for the SR context holder
struct leiasr;

struct leia_win_screen_origin; // leia_sr_multi_win.h

/*!
 * Create a leiasr instance with Vulkan weaver support.
 * Used for per-session rendering with SR interlacing.
 *
 * @param maxTime Maximum time in seconds to wait for SR to become ready
 * @param device Vulkan device
 * @param physicalDevice Vulkan physical device
 * @param graphicsQueue Vulkan graphics queue
 * @param commandPool Vulkan command pool
 * @param windowHandle Window handle (HWND on Windows), NULL for fullscreen
 * @param[out] out Pointer to receive the created leiasr instance
 * @return XRT_SUCCESS on success
 */
xrt_result_t
leiasr_create(double maxTime,
              VkDevice device,
              VkPhysicalDevice physicalDevice,
              VkQueue graphicsQueue,
              VkCommandPool commandPool,
              void *windowHandle,
              struct leiasr **out);

/*!
 * Multi-screen M6 (Windows, Vulkan): create a leiasr instance whose weaver is
 * bound to ONE screen (create_dp_vk_for_screen) — the Vulkan twin of
 * leiasr_d3d11_create_for_screen.
 *
 * SR v2 only: the routing / display-binding / present-origin / simulated-viewer
 * surface exists only on the v2 C API, so a process on the v1 weaver (the
 * bundled 1.36 stamp-aware or legacy weaver DLLs) gets no per-screen DP and
 * the runtime shows that segment flat 2D. The plan (leia_sr_multi_win.h):
 * EXTERNAL routing (+ KEEP_DRAG_SNAP with a real HWND) and SrDisplayBindingInfo
 * when the runtime supports them; a windowless weaver phases from
 * @ref leiasr_set_present_origin + the viewport; a weaver bound to a display
 * that has no tracker of its own pins the nominal viewer; the lens is bound to
 * the display when the runtime binds lenses per device (SR D3), else left to
 * the active panel.
 *
 * @param windowHandle The session's HWND for the screen holding the majority
 *                     of the window, NULL for every other screen's DP.
 * @param display_id   The SR display to bind (0 = unknown: routing only).
 * @param origin       The binding's desktop origin (NULL = unbound): what
 *                     @ref leiasr_get_display_pixel_info and
 *                     @ref leiasr_get_window_metrics use, not the SR location.
 */
xrt_result_t
leiasr_create_for_screen(double maxTime,
                         VkDevice device,
                         VkPhysicalDevice physicalDevice,
                         VkQueue graphicsQueue,
                         VkCommandPool commandPool,
                         void *windowHandle,
                         uint64_t display_id,
                         const struct leia_win_screen_origin *origin,
                         struct leiasr **out);

/*!
 * Multi-screen M6: the window's origin relative to this weaver's panel, in that
 * panel's device px (the runtime's set_present_origin). Applied before every
 * weave, and only by a windowless EXTERNAL weaver — one with a window derives
 * its phase from the window. Thread-safe.
 */
void
leiasr_set_present_origin(struct leiasr *leiasr, int32_t panel_x, int32_t panel_y);

/*!
 * Drag phase-snap for the window holding this weaver (runtime#2405 /
 * runtime#2726): the Vulkan twin of leiasr_d3d12_snap_window_rect. v2 weavers
 * only; false (the caller keeps its target) on the v1 path, when the SR SDK's
 * own drag hook already owns this window (runtime#2593), or when SR declines.
 */
bool
leiasr_snap_window_rect(struct leiasr *leiasr,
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
leiasr_set_output_entry(struct leiasr *leiasr, uint32_t mode_index);

/*!
 * Was this instance created for one screen (@ref leiasr_create_for_screen)?
 * Such a weaver confines its output to the canvas it is given.
 */
bool
leiasr_is_screen_bound(struct leiasr *leiasr);

/*!
 * runtime ADR-060 R2 (L4): does this weaver take its phase from
 * @ref leiasr_set_present_origin (EXTERNAL routing, no window)? The Vulkan
 * twin of leiasr_d3d12_phases_from_present_origin: this arm's create is
 * synchronous, so the answer is always the settled one, what SR accepted
 * after any routing fallback. False on the v1 path.
 */
bool
leiasr_phases_from_present_origin(struct leiasr *leiasr);

/*!
 * Destroy a leiasr instance.
 * Frees all resources.
 *
 * @param leiasr The instance to destroy (can be NULL)
 */
void
leiasr_destroy(struct leiasr *leiasr);

/*!
 * Perform SR weaving to interlace left/right views.
 *
 * @param leiasr The leiasr instance
 * @param commandBuffer Vulkan command buffer to record weaving commands
 * @param leftImageView Left eye image view
 * @param rightImageView Right eye image view
 * @param viewport Viewport rectangle
 * @param imageWidth Source image width
 * @param imageHeight Source image height
 * @param imageFormat Source image format
 * @param framebuffer Target framebuffer (can be VK_NULL_HANDLE if SR handles it)
 * @param framebufferWidth Target framebuffer width
 * @param framebufferHeight Target framebuffer height
 * @param framebufferFormat Target framebuffer format
 */
/*!
 * Runtime timing feedback (set_frame_timing): measured weave→scanout of the
 * last completed frame (0 = unknown) + display refresh period (0 = unknown).
 */
/*!
 * Tell the weaver this frame's weave command buffer has been submitted, on
 * @p queue. Vulkan-only and REQUIRED for late latching: the weaver records into
 * a buffer the compositor submits, so it cannot mark the frame in flight itself
 * the way the D3D11 / GL weavers do. Omit this and the latch never runs while
 * enable still reports success.
 *
 * No-op on the v1 path — `weaveSubmitted` has no C++ surface there.
 */
void
leiasr_weave_submitted(struct leiasr *leiasr, void *queue);

/*!
 * Turn late latching on, returning whether the weaver's flag is on afterwards
 * (read back, not the enable's return — see leia_vk_weaver.h). False on the v1
 * path and on any backend whose implementation is a stub.
 *
 * True means ARMED, not engaged: the latch only patches frames that are queued
 * but not yet executed, so it does nothing unless the host keeps >=2 frames in
 * flight. DisplayXR's vk_native host waits each weave fence right after the
 * submit (depth 1), so today it is inert. Never log true as "effective".
 */
bool
leiasr_enable_late_latching(struct leiasr *leiasr, bool enable);

void
leiasr_set_frame_timing(struct leiasr *leiasr,
                        uint64_t weave_to_scanout_ns,
                        uint64_t frame_period_ns);

/*!
 * #206: the runtime's per-weave FORWARD weave→scanout horizon, from its
 * vsync-locked vblank grid. When fresh (<100 ms) it outranks both the
 * measured-residual and heuristic paths and is fed to setLatency RAW —
 * no EMA, no deadband. 0 = unknown (grid lost) — retrospective paths
 * take back over.
 */
void
leiasr_set_predicted_scanout(struct leiasr *leiasr, uint64_t predicted_weave_to_scanout_ns);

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
             VkFormat framebufferFormat);

/*!
 * Get predicted eye positions from the weaver's LookaroundFilter.
 * This uses the weaver's internal prediction filter tuned for
 * application-specific latency.
 *
 * @param leiasr The leiasr instance (must have a weaver)
 * @param[out] out_eye_pos Pointer to receive the eye positions (in meters)
 * @return true if valid eye positions are available, false otherwise
 */
bool
leiasr_get_predicted_eye_positions(struct leiasr *leiasr, struct leiasr_eye_pair *out_eye_pos);

/*!
 * Eyes (metres) predicted for an absolute time (CLOCK_MONOTONIC ns), from
 * SR's srWeaverPredictEyePositionsAt. Same contract as the D3D11 arm's
 * leiasr_d3d11_predict_eye_positions_at: false when the weaver, the SDK or
 * the installed SR runtime has no such call, or the clock is not the
 * documented one; the caller then keeps the weaver's own predicted eyes.
 * Any thread.
 */
bool
leiasr_predict_eye_positions_at(struct leiasr *leiasr, uint64_t target_ns, float out_left_eye[3], float out_right_eye[3]);

/*!
 * Check if the leiasr instance has a weaver (and thus supports getPredictedEyePositions).
 *
 * @param leiasr The leiasr instance
 * @return true if the instance has a weaver
 */
bool
leiasr_has_weaver(struct leiasr *leiasr);

/*!
 * Get the display dimensions for Kooima FOV calculation.
 * The dimensions are cached from SR::Display during initialization.
 *
 * @param leiasr The leiasr instance
 * @param[out] out_dims Pointer to receive the display dimensions (in meters)
 * @return true if valid display dimensions are available, false otherwise
 */
bool
leiasr_get_display_dimensions(struct leiasr *leiasr, struct leiasr_display_dimensions *out_dims);

/*!
 * Log diagnostic info about the window position relative to the SR display.
 * Queries the window's actual screen position via Win32 and compares with
 * the SR display location. Useful for diagnosing interlacing alignment issues.
 *
 * @param leiasr The leiasr instance
 * @param windowHandle Window handle (HWND) to query position for
 */
void
leiasr_log_window_diagnostics(struct leiasr *leiasr, void *windowHandle);

/*!
 * Get display pixel resolution, screen position, and physical size.
 * Used for computing window metrics (adaptive FOV and eye offset).
 *
 * @param leiasr The leiasr instance
 * @param[out] out_display_pixel_width Display width in pixels.
 * @param[out] out_display_pixel_height Display height in pixels.
 * @param[out] out_display_screen_left Display left edge in screen coords.
 * @param[out] out_display_screen_top Display top edge in screen coords.
 * @param[out] out_display_width_m Display physical width in meters.
 * @param[out] out_display_height_m Display physical height in meters.
 * @return true if all values are valid.
 */
bool
leiasr_get_display_pixel_info(struct leiasr *leiasr,
                               uint32_t *out_display_pixel_width,
                               uint32_t *out_display_pixel_height,
                               int32_t *out_display_screen_left,
                               int32_t *out_display_screen_top,
                               float *out_display_width_m,
                               float *out_display_height_m);

/*!
 * Get the recommended view texture dimensions from the SR display.
 * These dimensions are queried from the SR SDK during initialization and should
 * be used for creating swapchains and the compositor stereo texture.
 *
 * @param leiasr The leiasr instance.
 * @param[out] out_width Recommended width per view (single eye).
 * @param[out] out_height Recommended height per view.
 * @return true if valid dimensions are available, false otherwise.
 */
bool
leiasr_get_recommended_view_dimensions(struct leiasr *leiasr,
                                        uint32_t *out_width,
                                        uint32_t *out_height);

/*!
 * Get window metrics for adaptive FOV and eye position adjustment.
 * Combines cached display info with live GetClientRect/ClientToScreen
 * on the stored window handle to compute window geometry in meters.
 *
 * @param leiasr The leiasr instance (must have valid windowHandle).
 * @param[out] out_metrics Pointer to receive the window metrics.
 * @return true if valid metrics are available, false otherwise.
 */
bool
leiasr_get_window_metrics(struct leiasr *leiasr,
                           struct leiasr_window_metrics *out_metrics);

/*!
 * Request display mode switch (2D/3D) via SR SwitchableLensHint.
 *
 * @param leiasr The leiasr instance.
 * @param enable_3d true to switch to 3D mode, false for 2D mode.
 * @return true on success.
 */
bool
leiasr_request_display_mode(struct leiasr *leiasr, bool enable_3d);

/*!
 * Check if the SR display supports 2D/3D mode switching.
 *
 * @param leiasr The leiasr instance.
 * @return true if SwitchableLensHint is available.
 */
bool
leiasr_supports_display_mode_switch(struct leiasr *leiasr);

/*!
 * Query hardware 3D display state from SR SwitchableLensHint.
 *
 * @param leiasr The leiasr instance.
 * @param[out] out_is_3d true if lens is currently enabled (3D mode).
 * @return true if query succeeded (SwitchableLensHint available).
 */
bool
leiasr_get_hardware_3d_state(struct leiasr *leiasr, bool *out_is_3d);

/*!
 * Report the SR backend's health (leia-plugin#158).
 *
 * DETECTION ONLY on this arm — see the #158 block in the holder struct in
 * leia_sr.cpp. A generation change (the SR platform restarted underneath us) is
 * reported as LEIA_SR_BACKEND_STALE, which is the honest answer: the weaver
 * keeps returning stale eye positions with a SUCCESS code, and this arm has no
 * async create/publish machinery to rebuild behind the render thread, so
 * recovery needs the caller to recreate the display processor. The D3D11 arm
 * self-heals in place instead.
 *
 * Cheap enough to poll per-frame (the underlying generation token is cached
 * ~1 s); never blocks on the SR SDK and never throws.
 *
 * @param leiasr The leiasr instance (NULL ⟹ LEIA_SR_BACKEND_OK — nothing to
 *               report about an instance that does not exist).
 * @return A @ref leia_sr_backend_state value, whose numbering matches the
 *         runtime's XRT_DP_BACKEND_STATE_* contract.
 */
uint32_t
leiasr_poll_backend_state(struct leiasr *leiasr);

/*!
 * The runtime's MANAGED (0) / MANUAL (1) eye-tracking mode for this DP's
 * weavers. Stored; applied to the current weaver, and to every later one, at
 * the next eye-position read. Needs an SR runtime with
 * srWeaverSetTrackingLossMode, else the weaver stays MANAGED. Any thread.
 */
void
leiasr_set_tracking_loss_mode(struct leiasr *leiasr, uint32_t mode);

#ifdef __cplusplus
}
#endif
