// Copyright 2026, Leia Inc / DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Per-display user presence monitor (SR system event 20) for one DP's
 *         SR v2 instance. The rules live in leia_sr_presence.h; this is only
 *         the SDK plumbing: capability gate, system monitor, callback.
 * @ingroup drv_leia
 *
 * Lifecycle, per weaver arm (D3D11 / D3D12 / GL / Vulkan):
 *
 * - **Create** between the weaver create and `leia_sr_v2_initialize`: the SDK
 *   requires senses AND their callbacks to exist before srInitialize starts
 *   them (same window the predict-trace recorder uses). Only on a DP whose
 *   instance is initialised, i.e. one with a tracker of its own; a pinned
 *   (untracked) segment attaches nothing and stays UNKNOWN.
 * - **Read** from any thread via the caller's `std::atomic<int32_t>`; it lives
 *   in the arm's own struct, so a reader never touches the monitor and a
 *   destroy racing a frame cannot be a use-after-free.
 * - **Destroy** before the instance (removes the callback first, then the
 *   monitor), and on the #158 in-place reconnect with the rest of the SDK
 *   objects. The published state goes back to UNKNOWN.
 *
 * Absent capability (SR runtime older than the q4 line, or a plug-in built
 * without the multi-screen caps query), or a box where SR enumerates fewer
 * than two displays = no monitor, UNKNOWN forever: the DP keeps today's
 * eye-pair heuristic exactly.
 */
#pragma once

#ifdef DXR_LEIA_HAS_SR_V2

#include "leia_sr_presence.h"

#include <sr/sr_instance.h>
#include <sr/sr_weaver.h>

#include <atomic>
#include <mutex>
#include <stdint.h>

struct leia_sr_presence_monitor;

/*!
 * Attach a monitor for @p display_id to @p instance (not yet initialised).
 *
 * @param instance          The DP's own SR instance.
 * @param user_presence_cap leia_win_sr_multi_caps::display_user_presence.
 * @param display_id        The DP's display as @p instance names it
 *                          (leia_sr_v2_display_info::display_id); 0 = unknown,
 *                          then only a serial match can ever apply.
 * @param arm               "D3D11" / "D3D12" / "GL" / "VK", for the log.
 * @param out_state         Published leia_sr_presence; set to UNKNOWN here.
 * @return NULL when the capability is absent or the SDK refused (logged once);
 *         the DP then simply has no per-display presence.
 */
struct leia_sr_presence_monitor *
leia_sr_presence_monitor_create(SrInstance instance,
                                bool user_presence_cap,
                                uint64_t display_id,
                                const char *arm,
                                std::atomic<int32_t> *out_state);

/*!
 * Remove the callback, destroy the monitor, publish UNKNOWN, NULL the pointer.
 * Safe on NULL. Must run before the instance is destroyed.
 */
void
leia_sr_presence_monitor_destroy(struct leia_sr_presence_monitor **monitor_ptr);

//! The published state as the enum (relaxed load; one int).
static inline enum leia_sr_presence
leia_sr_presence_load(const std::atomic<int32_t> &state)
{
	return (enum leia_sr_presence)state.load(std::memory_order_relaxed);
}

/*!
 * The weaver's tracking state (LeiaSR srWeaverGetTrackingState), safe every
 * frame and on any thread that may use @p weaver. UNKNOWN when @p weaver is
 * NULL, when the plug-in was built against an SDK without the query
 * (SR_WEAVER_TRACKING_POLICY_AVAILABLE), or when the SR runtime answers
 * SR_ERROR_FUNCTION_UNSUPPORTED (logged once per process, then not asked again).
 */
enum leia_sr_weaver_tracking
leia_sr_v2_weaver_tracking(SrWeaver weaver);

/*!
 * Does the weaver just created weave for the SR_SIMULATED_VIEWER test viewer?
 * Call once per weaver creation and keep the answer for
 * @ref leia_sr_presence_with_weaver_viewer: SR reads the variable at that point
 * too. Logs one line when the variable is set.
 *
 * @param pinned  The DP pins its own simulated viewer on this weaver (an
 *                untracked screen). That replaces the variable: always false.
 */
bool
leia_sr_v2_env_simulated_viewer(bool pinned, const char *arm);

/*!
 * One DP's MANAGED/MANUAL tracking-loss mode (the runtime's
 * set_eye_tracking_mode) and what its current weaver has actually taken.
 *
 * The DP's setter only stores @ref wanted. Every presence read reconciles it
 * with @ref leia_sr_v2_sync_tracking_loss_mode on whichever weaver is current,
 * so a weaver created later (the #144 async recreation, a segment DP, a
 * reconnect) picks the mode up on its first frame, with no hook in any creation
 * path and no race with one. SR documents the call as safe on a render thread.
 */
struct leia_sr_v2_loss_mode_sync
{
	std::atomic<uint32_t> wanted{0}; //!< 0 = MANAGED, 1 = MANUAL (as the runtime passes it).
	std::mutex mutex;                //!< Guards the three fields below.
	SrWeaver applied_weaver = nullptr;
	uint32_t applied_wanted = 0;
	bool applied_manual = false; //!< The weaver really is in MANUAL.
};

/*!
 * Bring @p weaver to @p sync's wanted mode if it is not there yet; returns
 * whether it is in MANUAL now. Cheap when nothing changed (one compare under
 * a short lock). False for a NULL weaver, an SDK built without the
 * call (SR_WEAVER_TRACKING_LOSS_MODE_AVAILABLE), or an SR runtime that refuses
 * it (logged once per weaver and request).
 */
bool
leia_sr_v2_sync_tracking_loss_mode(SrWeaver weaver, struct leia_sr_v2_loss_mode_sync *sync, const char *arm);

/*!
 * Apply the tracking policy to a new weaver, BEFORE srInitialize (so a
 * weaver that starts 2D never opens the camera at all).
 *
 * DXR_LEIA_TRACKING_POLICY:
 * - unset (the default): **2D start**. The weaver starts at OFF, and
 *   @ref leia_sr_v2_weaver_tracking_on_lens moves it to AUTO on the first 3D
 *   enable, in the same call as the lens. A surface that is 2D from launch
 *   (a browser on a 2D page) then never lights the camera, where SR's own
 *   default would demand tracking until the lens has been off for its hold
 *   (~20 s). @p held_off is set while the weaver waits for that first 3D.
 * - "auto": no call, SR's default (the plug-in's behaviour up to 2.20.x).
 * - "always_on": tracking stays awake in 2D. "off": tracking never runs.
 *
 * Never blocks. Logged once per weaver when applied, once per process when
 * the SR runtime refuses (an older runtime: nothing changes).
 */
void
leia_sr_v2_weaver_apply_tracking_policy(SrWeaver weaver, std::atomic<bool> *held_off, const char *arm);

/*!
 * Call alongside every lens enable/disable of this weaver, on a thread that
 * may use @p weaver. On the first 3D enable of a weaver held at OFF by the
 * 2D start, moves it to AUTO (the camera's warm start then overlaps the lens
 * switch). A later 2D leaves it on AUTO: SR's hold covers quick 2D/3D flips.
 */
void
leia_sr_v2_weaver_tracking_on_lens(SrWeaver weaver, bool enable_3d, std::atomic<bool> *held_off, const char *arm);

/*!
 * Release a 2D-start hold when the DP turns out to have no lens it will
 * enable (no switchable lens, or a non-active screen whose lens it must not
 * drive): a weaver nobody can switch to 3D must not stay untracked.
 */
void
leia_sr_v2_weaver_tracking_no_lens(SrWeaver weaver, std::atomic<bool> *held_off, const char *arm);

/*!
 * One DP's "keep tracking" request (the runtime's set_keep_tracking, sent
 * while a 3D screen share is fed from this session) and what its current
 * weaver has taken. Same shape as @ref leia_sr_v2_loss_mode_sync: the setter
 * stores @ref wanted, each presence read reconciles it onto the current weaver.
 */
struct leia_sr_v2_keep_tracking_sync
{
	std::atomic<bool> wanted{false};
	std::mutex mutex; //!< Guards the two fields below.
	SrWeaver applied_weaver = nullptr;
	bool applied_wanted = false;
};

/*!
 * Bring @p weaver to @p sync's request: ALWAYS_ON while wanted, so SR does not
 * rest the tracking of a weaver whose window is covered or in the background
 * (AUTO rests it ~20 s after SR stops showing that weaver's lens, and the eye
 * pair then collapses). Back to AUTO when the request ends. A 2D-start hold
 * still pending is released, so the first 3D enable cannot undo ALWAYS_ON.
 * Leaves DXR_LEIA_TRACKING_POLICY=always_on|off alone. Call on a thread that
 * may use @p weaver; cheap when nothing changed.
 */
void
leia_sr_v2_sync_keep_tracking(SrWeaver weaver,
                              struct leia_sr_v2_keep_tracking_sync *sync,
                              std::atomic<bool> *held_off,
                              const char *arm);

#endif // DXR_LEIA_HAS_SR_V2
