// Copyright 2026, Leia Inc / DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Track B implementation of the Linux weaver-backend seam
 *         (leia_sr_linux.h) over the real LeiaSR srSDK C API.
 *
 * SPIKE status: pinned to the PROTOTYPE package George shared on 2026-07-06
 * (leiasr-prototype-sdk.zip) — srSDK API 1.0.0 (SR_CURRENT_API_VERSION),
 * libLeiaSR_runtime.so BuildID fcf21021eeb277bac06fdb0e484bd4a8f31ad36b.
 * Re-pin to the merged sr-sdk-v* tag (LeiaInc/LeiaSR#53) before anything
 * ships. Selected with -DDXR_LEIA_LINUX_WEAVER=sdk (+ SRSDK_ROOT); the
 * default build stays on leia_sr_stub.c, so CI never needs the SDK.
 *
 * Design notes (contract §8 reconciliation drives every workaround here):
 *
 *  - ONE process-lifetime SR context (instance + eye tracker + system
 *    monitor + display + lens). Forced by the SDK: sense callbacks must be
 *    registered BEFORE srInitialize (no late attach), the seam's display
 *    query is callable pre-create, and srDestroyInstance joins SDK threads
 *    unboundedly — so the context outlives DP create/destroy cycles and is
 *    torn down at process exit by an atexit hook armed AFTER SR's statics
 *    (so it runs before they are destroyed), or by the ELF destructor on a
 *    real dlclose. Never by the ELF destructor at exit: SR's statics are gone
 *    by then and ~SRContext double-frees (leia_sr_exit_linux.h).
 *
 *  - The weave drives the SDK through the "framebuffer = 0, render pass
 *    already begun" path: we own a single-color-attachment VkRenderPass
 *    (returned from leiasr_lnx_get_render_pass), begin it with the caller's
 *    framebuffer (or an internally cached one), and let srWeaverWeave record
 *    its draw inside. Render-pass compatibility VERIFIED against the SDK
 *    source (LeiaSR v2-vulkan-weaver, vkweaver.cpp RenderPassCache): its
 *    pipeline pass is single color attachment @ outputFormat, samples 1,
 *    loadOp LOAD, COLOR_ATTACHMENT_OPTIMAL in/out, no depth, one subpass, NO
 *    subpass dependencies — identical shape to ours, so the passes are
 *    compatible by Vulkan §8.2. (Ours used to declare two dependencies, which
 *    compatibility does not exempt: VUID-vkCmdDraw-renderPass-02684, #280.)
 *    In fb=0 mode the weaver skips its own Begin/EndRenderPass entirely and
 *    just binds pipeline + draws. Escape hatch kept: DXR_LEIA_SR_FB_SDK=1
 *    hands the caller framebuffer to the SDK (it then begins its own pass).
 *
 *  - Tracking state is event-edge only in srSDK 1.0.0 (USER_FOUND/USER_LOST
 *    via the system monitor) — latched into atomics; is_tracking flips at
 *    raw face-loss (earlier than R-T4's grace-period preference). The weaver
 *    itself independently drops to a blit when its predicted eye pair
 *    collapses below 1 mm separation (vkweaver.cpp weave(): isTracking =
 *    eyeSeparation > 1) — the MANAGED loss lifecycle in action.
 *
 *  - Lens preference ownership (LeiaSR #266): SRService keeps one lens
 *    preference per SR context, shared by srCreateLens and the weaver, and
 *    the first srLensEnable/Disable makes it ours for the context's life.
 *    We never make that call at startup, leave 3D to the weaver until
 *    something asks for 2D, and re-apply the standing state to every new
 *    context. Every DP instance votes, and the lens is on while any live
 *    one votes 3D (leia_lens_owner_linux.h). A context invalidated by an
 *    SRService restart (SR_EVENT_TYPE_CONTEXT_INVALID) is replaced once no
 *    weaver is alive on it; the dead one is abandoned, not destroyed.
 *
 *  - srWeaverSetInputTextureVulkan's width/height are PER-VIEW — vendor-
 *    confirmed on LeiaSR#53 ("The size is for a single view, not SBS").
 *    The 1.0.0 implementation stores and never reads them (shader samples
 *    the SBS view with computed UVs), so this is contract hygiene for
 *    future SDK versions, not a behavior change.
 *
 *  - Windowless (window = 0) weaving is real: the legacy constructor maps
 *    window==NULL to constructedWithoutWindow=true, whose canWeaveInternal
 *    path ALWAYS weaves (given correction textures). On Linux the window
 *    screen-rect helper returns (0,0) unconditionally, so the lens phase
 *    anchors at the viewport offset in panel coordinates — exactly the
 *    display-scoped convention the DP feeds us.
 *
 * Also implements the two probe entry points from ../drv_leia/leia_interface.h
 * (`leiasr_probe_display` / `leiasr_get_probe_results`) that the shared
 * leia_device.c consumes — here they are a REAL probe (SR runtime reachable +
 * srDisplayIsValid), unlike the stub's canned cache.
 *
 * @author David Fattal
 * @ingroup drv_leia_linux
 */

#include "leia_sr_linux.h"
#include "leia_edid_probe_linux.h"
#include "leia_lens_owner_linux.h"
#include "leia_sr_exit_linux.h"
#include "leia_sr_unload_linux.h"
#include "leia_display_claims_linux.h"
#include "leia_sr_routing_linux.h"
#include "leia_weave_target_linux.h"
#include "leia_sr_target_time_setting.h"
#ifdef DXR_LEIA_LNX_HAVE_SR_ROUTING
#include "leia_sr_chain_sdk_linux.h"
#endif

#include "leia_interface.h"

#include "os/os_time.h"
#include "util/u_debug.h"
#include "util/u_logging.h"

#include <sr/sr.h>
#include <sr/sr_vk.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

DEBUG_GET_ONCE_BOOL_OPTION(sr_fb_sdk, "DXR_LEIA_SR_FB_SDK", false)
/* 2D under the lens: DXR_LEIA_SR_COMPOSE=0 declines every layer (the runtime
 * then blends it post-weave, as before) — an on-panel A/B, not a setting.
 * DXR_LEIA_SR_COMPOSE_INLINE=1 keeps a composing weave inside OUR render pass,
 * which makes SR fall back to its inline lens kernel (no prefilter passes, no
 * v14 reuse) — the escape hatch should the SDK-owned pass misbehave. */
DEBUG_GET_ONCE_BOOL_OPTION(sr_compose, "DXR_LEIA_SR_COMPOSE", true)
DEBUG_GET_ONCE_BOOL_OPTION(sr_compose_inline, "DXR_LEIA_SR_COMPOSE_INLINE", false)
/* Multi-screen M4: chain SrWeaverRoutingInfo{EXTERNAL} on every weaver when the
 * SR runtime honours it. DXR_LEIA_SR_EXTERNAL_ROUTING=0 keeps the SDK-routed
 * weaver — an on-panel A/B, not a setting (SR's own SR_WEAVER_ROUTING env
 * overrides whatever we chain, in either direction). */
DEBUG_GET_ONCE_BOOL_OPTION(sr_external_routing, "DXR_LEIA_SR_EXTERNAL_ROUTING", true)

#define SDK_HALF_IPD_MM 31.5f /* nominal 63 mm IPD — R-T2 fallback pair */

/*! Log an SrResult once per call site. */
#define LOG_SR_ONCE(what, res)                                                                                         \
	do {                                                                                                           \
		static bool _logged;                                                                                   \
		if (!_logged) {                                                                                        \
			U_LOG_W("leia_sr_sdk: %s failed: %s", what, srResultToString(res));                            \
			_logged = true;                                                                                \
		}                                                                                                      \
	} while (0)

#ifdef DXR_LEIA_LNX_HAVE_SR_SNAP
/*!
 * Result name for logging. Delegates to the SDK's own srResultToString for
 * everything EXCEPT SR_DECLINED, which is named here directly. The staged
 * loader archive does know that code — but it is newer than the code itself,
 * and an archive that predates it names it something else entirely rather than
 * failing to compile. Naming the one code this file added handling for keeps
 * the log honest whichever loader .a ends up in the link line.
 */
static const char *
sdk_sr_result_str(SrResult res)
{
	if (res == SR_DECLINED) {
		return "SR_DECLINED";
	}
	return srResultToString(res);
}
#endif


/*
 *
 * Process-lifetime SR context (singleton).
 *
 */

enum sr_ctx_state
{
	SR_CTX_UNINIT = 0,
	SR_CTX_READY,
	SR_CTX_FAILED,
};

struct sr_ctx
{
	enum sr_ctx_state state;
	int64_t last_fail_ns; //!< monotonic; ~1 s cooldown before re-attempting

	SrInstance instance;
	SrEyeTracker tracker; //!< may be NULL (no camera) — non-fatal
	SrSystemMonitor monitor;
	SrDisplay display;
	SrLens lens; //!< may be NULL — non-fatal, event atomic backs 3D state

	/* Latched system-monitor state (SDK thread → render thread). */
	atomic_bool user_present;
	atomic_bool device_ready;
	//! Monotonic time (ns) the last real eye sample arrived, stamped on OUR
	//! clock in the SDK callback; 0 = none yet. See the is_tracking comment.
	_Atomic int64_t last_pair_mono_ns;
	atomic_bool lens_on;
	atomic_bool display_info_dirty;
	//! SR_EVENT_TYPE_DISPLAY_TOPOLOGY_CHANGED latched (new SR API only):
	//! the cached srEnumerateDisplays answer is stale.
	atomic_bool display_topology_dirty;

	/*
	 * Context loss (SR_EVENT_TYPE_CONTEXT_INVALID). The SDK raises it when the
	 * connection to SRService drops (e.g. the service restarted) and does NOT
	 * reconnect the instance: every handle hanging off it is dead, and the
	 * header's instruction is "release all SR handles and re-initialise".
	 * Latched by the SDK thread, acted on by sr_ctx_ensure() once no weaver
	 * is alive on the dead context (see there).
	 */
	atomic_bool context_invalid;
	//! Bumped per created context; SDK callbacks carry it as user_data so a
	//! late callback from an abandoned context cannot write this one's state.
	_Atomic uint32_t generation;
	//! Weavers alive on the current context (guarded by g_ctx_lock). A
	//! context is only replaced while this is 0: a weaver is bound to the
	//! instance that created it.
	uint32_t live_weavers;
	atomic_uint_least64_t last_eye_time_us;

	/* Cached display query (guarded by g_ctx_lock). */
	bool display_info_valid;
	struct leiasr_lnx_display_info display_info;
};

static pthread_mutex_t g_ctx_lock = PTHREAD_MUTEX_INITIALIZER;
static struct sr_ctx g_ctx = {
    .state = SR_CTX_UNINIT,
    .device_ready = true, /* assume ready until the monitor says otherwise */
};

/*!
 * Lens-preference ownership (LeiaSR #266), guarded by g_ctx_lock. Lives OUTSIDE
 * g_ctx on purpose: it must survive a context being torn down and re-created,
 * because re-applying the last request to the new context is its whole job.
 * The rules are in leia_lens_owner_linux.h.
 */
static struct leia_lens_owner g_lens_owner;

/*!
 * Exit-time teardown state (leia_sr_exit_linux.h), guarded by g_ctx_lock.
 * Outside g_ctx for the same reason as g_lens_owner: it spans contexts.
 */
static struct leia_sr_exit g_exit;

//! True when an SDK callback belongs to the live context (see sr_ctx::generation).
static inline bool
sr_ctx_callback_is_current(void *user_data)
{
	return (uint32_t)(uintptr_t)user_data == atomic_load(&g_ctx.generation);
}

static void SR_CALL
sr_ctx_on_eye_pair(const SrEyePair *pair, void *user_data)
{
	if (!sr_ctx_callback_is_current(user_data)) {
		return; // abandoned context (see sr_ctx_abandon_locked)
	}
	/* SDK worker thread — atomic stores only. Positions always come from
	 * srWeaverGetPredictedEyePositions (R-T1 same-pair rule); this callback
	 * only tracks sample freshness for the timestamp out-param. */
	atomic_store(&g_ctx.last_eye_time_us, pair->timeUs);
	atomic_store(&g_ctx.last_pair_mono_ns, (int64_t)os_monotonic_get_ns());
}

static void SR_CALL
sr_ctx_on_system_event(const SrSystemEvent *event, void *user_data)
{
	if (!sr_ctx_callback_is_current(user_data)) {
		return; // abandoned context (see sr_ctx_abandon_locked)
	}
	/* SDK worker thread — atomic stores + logging only (the message pointer
	 * dies when this returns; U_LOG formats it immediately). */
	switch (event->eventType) {
	case SR_EVENT_TYPE_CONTEXT_INVALID:
		/* Lifecycle, one line per loss: this is the edge that explains a
		 * session that stops tracking and a lens nobody drives any more. */
		if (!atomic_exchange(&g_ctx.context_invalid, true)) {
			U_LOG_W("leia_sr_sdk: SR context invalidated (%s) — the connection to SRService is gone; "
			        "a new context is created once no weaver is alive on this one",
			        event->message != NULL ? event->message : "no message");
		}
		break;
	case SR_EVENT_TYPE_USER_FOUND: atomic_store(&g_ctx.user_present, true); break;
	case SR_EVENT_TYPE_USER_LOST: atomic_store(&g_ctx.user_present, false); break;
	case SR_EVENT_TYPE_DEVICE_READY:
	case SR_EVENT_TYPE_SR_RESTORED: atomic_store(&g_ctx.device_ready, true); break;
	case SR_EVENT_TYPE_DEVICE_DISCONNECTED:
	case SR_EVENT_TYPE_SR_UNAVAILABLE: atomic_store(&g_ctx.device_ready, false); break;
	case SR_EVENT_TYPE_LENS_ON: atomic_store(&g_ctx.lens_on, true); break;
	case SR_EVENT_TYPE_LENS_OFF: atomic_store(&g_ctx.lens_on, false); break;
	case SR_EVENT_TYPE_DISPLAY_CONNECTED:
	case SR_EVENT_TYPE_DISPLAY_NOT_CONNECTED:
		atomic_store(&g_ctx.display_info_dirty, true);
		atomic_store(&g_ctx.display_topology_dirty, true);
		leia_lnx_edid_cache_invalidate(); // a hot-plugged panel re-resolves (review C)
		break;
#ifdef DXR_LEIA_LNX_HAVE_SR_DISPLAY_ENUM
	case SR_EVENT_TYPE_DISPLAY_TOPOLOGY_CHANGED:
		atomic_store(&g_ctx.display_topology_dirty, true);
		leia_lnx_edid_cache_invalidate();
		break;
#endif
	default: break;
	}
	U_LOG_I("leia_sr_sdk: system event %d%s%s", (int)event->eventType, event->message != NULL ? ": " : "",
	        event->message != NULL ? event->message : "");
}

static void SR_CALL
sr_ctx_on_sdk_log(SrLogLevel level, const char *message, void *user_data)
{
	(void)level;
	(void)user_data;
	U_LOG_I("srSDK: %s", message != NULL ? message : "");
}

//! The SR handles of one context, detached from g_ctx so they can be destroyed
//! off the lock (sr_ctx_teardown_bounded_locked).
struct sr_ctx_handles
{
	SrInstance instance;
	SrEyeTracker tracker;
	SrSystemMonitor monitor;
	SrDisplay display;
	SrLens lens;
};

//! Move the context's handles out of g_ctx. Caller holds g_ctx_lock.
static struct sr_ctx_handles
sr_ctx_take_handles_locked(void)
{
	const struct sr_ctx_handles h = {
	    .instance = g_ctx.instance,
	    .tracker = g_ctx.tracker,
	    .monitor = g_ctx.monitor,
	    .display = g_ctx.display,
	    .lens = g_ctx.lens,
	};
	g_ctx.instance = NULL;
	g_ctx.tracker = NULL;
	g_ctx.monitor = NULL;
	g_ctx.display = NULL;
	g_ctx.lens = NULL;
	return h;
}

static void
sr_ctx_destroy_handles(const struct sr_ctx_handles *h)
{
	if (h->monitor != NULL) {
		srDestroySystemMonitor(h->monitor);
	}
	if (h->tracker != NULL) {
		srDestroyEyeTracker(h->tracker);
	}
	if (h->lens != NULL) {
		srDestroyLens(h->lens);
	}
	if (h->display != NULL) {
		srDestroyDisplay(h->display);
	}
	if (h->instance != NULL) {
		/* Blocks joining SDK threads — unbounded if the service died
		 * (contract §8, R-W10 carried ask). Only reached at release
		 * before an unload (bounded there), exit, .so unload or init
		 * failure, never per-session. */
		srDestroyInstance(h->instance);
	}
}

static void
sr_ctx_teardown_locked(void)
{
	const struct sr_ctx_handles h = sr_ctx_take_handles_locked();
	sr_ctx_destroy_handles(&h);
}

/*!
 * Keep this .so mapped for the rest of the process: an SR context (or a
 * teardown thread) outlives the plug-in's say over it, and its callbacks and
 * threads point into this module's code (leia_sr_unload_linux.h). Once per
 * process. Caller holds g_ctx_lock.
 */
static void
sr_ctx_pin_module_locked(const char *reason)
{
	static bool pinned;
	if (pinned) {
		return;
	}
	const char *why = NULL;
	if (!leia_lnx_module_pin((const void *)&sr_ctx_pin_module_locked, &why)) {
		U_LOG_E("leia_sr_sdk: could not pin the plug-in in memory (%s) although %s — a dlclose() of it "
		        "could leave SR calling into unmapped code",
		        why != NULL ? why : "unknown error", reason);
		return;
	}
	pinned = true;
	U_LOG_W("leia_sr_sdk: plug-in pinned in memory (dlclose() will not unmap it): %s", reason);
}

//! How long leiasr_lnx_release_context() waits for the SR teardown.
#define SR_CTX_RELEASE_TIMEOUT_MS 2000u

/*!
 * An SR teardown is still running (it outlived SR_CTX_RELEASE_TIMEOUT_MS).
 * While set, no context is created and release does nothing: SR create and
 * destroy never overlap, and at most one teardown thread is ever stranded.
 * Set under g_ctx_lock; cleared by the teardown job itself, lock-free.
 */
static atomic_bool g_teardown_in_flight;

static void
sr_ctx_teardown_job(void *arg)
{
	struct sr_ctx_handles *h = (struct sr_ctx_handles *)arg;
	sr_ctx_destroy_handles(h);
	free(h);
	atomic_store(&g_teardown_in_flight, false);
}

/*!
 * Tear the context down with a time limit (leia_sr_unload_linux.h): the
 * handles are taken out of g_ctx and destroyed on a detached thread. Returns
 * false if that thread is still blocked in SR after the limit; the handles are
 * then forgotten, like an abandoned context, and g_teardown_in_flight stays
 * set until the thread finishes. Caller holds g_ctx_lock while it waits. The
 * teardown thread never takes it, and neither do the SR callbacks the teardown
 * may wait for: they store atomics, log, and sr_ctx_on_system_event takes
 * g_pos_lock (leia_lnx_edid_cache_invalidate). Never take g_ctx_lock under
 * g_pos_lock, or this wait can deadlock.
 */
static bool
sr_ctx_teardown_bounded_locked(uint32_t timeout_ms)
{
	struct sr_ctx_handles *h = malloc(sizeof(*h));
	if (h == NULL) {
		sr_ctx_teardown_locked();
		return true;
	}
	*h = sr_ctx_take_handles_locked();
	atomic_store(&g_teardown_in_flight, true); // the job clears it when done
	switch (leia_lnx_run_bounded(sr_ctx_teardown_job, h, timeout_ms)) {
	case LEIA_LNX_BOUNDED_DONE: return true;
	case LEIA_LNX_BOUNDED_TIMED_OUT: return false; // the thread frees h
	case LEIA_LNX_BOUNDED_NO_THREAD:
	default:
		/* No thread: tear down inline, as before this was bounded. */
		sr_ctx_teardown_job(h);
		return true;
	}
}

/*!
 * Forget a context whose connection to SRService is gone, WITHOUT destroying
 * its handles. srDestroyInstance joins SDK threads and is unbounded when the
 * service died under it (R-W10) -- exactly the case here -- so one leaked,
 * dead context per SRService restart is the bounded price of not hanging the
 * caller. Its callbacks are fenced off by the generation bump in
 * sr_ctx_ensure(). Caller holds g_ctx_lock and has checked live_weavers == 0.
 */
static void
sr_ctx_abandon_locked(void)
{
	g_ctx.monitor = NULL;
	g_ctx.tracker = NULL;
	g_ctx.lens = NULL;
	g_ctx.display = NULL;
	g_ctx.instance = NULL;
	g_ctx.display_info_valid = false;
	atomic_store(&g_ctx.user_present, false);
	atomic_store(&g_ctx.last_pair_mono_ns, 0);
	atomic_store(&g_ctx.lens_on, false);
	atomic_store(&g_ctx.device_ready, true);
	atomic_store(&g_ctx.context_invalid, false);
}

/*!
 * The exit-time teardown (leia_sr_exit_linux.h). Registered with atexit()
 * after SR's statics, so exit() runs it BEFORE destroying them — unlike the
 * ELF destructor, which _dl_fini runs after every exit handler, i.e. after
 * SR's `startedContexts()` set is gone (the DS1 ASan double free).
 *
 * Runs on the exiting thread. g_ctx_lock waits out any SR call another thread
 * makes under it (a display-hotplug sweep's srEnumerateDisplays, a display
 * query); the weave and eye-pose calls take no plug-in lock, which is why a
 * live weaver means "leave the context alone".
 */
static void
sr_ctx_exit_hook(void)
{
	pthread_mutex_lock(&g_ctx_lock);
	const enum leia_sr_exit_action action = leia_sr_exit_on_hook(
	    &g_exit, g_ctx.state == SR_CTX_READY, g_ctx.live_weavers, atomic_load(&g_ctx.context_invalid));
	switch (action) {
	case LEIA_SR_EXIT_TEARDOWN:
		sr_ctx_teardown_locked();
		g_ctx.state = SR_CTX_UNINIT;
		U_LOG_I("leia_sr_sdk: process exit — SR context torn down before SR's statics (exit hook)");
		break;
	case LEIA_SR_EXIT_LEAVE_WEAVER_ALIVE:
		U_LOG_W("leia_sr_sdk: process exit with %u weaver(s) still alive — the SR context is left to the OS "
		        "(no SR call at exit)",
		        g_ctx.live_weavers);
		break;
	case LEIA_SR_EXIT_LEAVE_CONTEXT_INVALID:
		U_LOG_W("leia_sr_sdk: process exit on an invalidated SR context — left to the OS (srDestroyInstance "
		        "could block on the dead SRService connection)");
		break;
	case LEIA_SR_EXIT_NOTHING:
	default: break;
	}
	pthread_mutex_unlock(&g_ctx_lock);
}

/*!
 * (Re-)register sr_ctx_exit_hook after @p site has pulled SR statics in: exit
 * handlers run in reverse order of registration, so the hook then runs before
 * any SR static registered up to now (leia_sr_exit_linux.h). Bounded: once
 * per context generation, once per process for the other sites. Caller holds
 * g_ctx_lock.
 */
static void
sr_ctx_arm_exit_hook_locked(enum leia_sr_exit_site site)
{
	if (!leia_sr_exit_should_arm(&g_exit, site, atomic_load(&g_ctx.generation))) {
		return;
	}
	if (atexit(sr_ctx_exit_hook) != 0) {
		U_LOG_W("leia_sr_sdk: atexit() failed — at exit the SR context falls back to the ELF destructor, "
		        "which runs after SR's statics are destroyed");
	}
}

/*!
 * Send one lens call and record it as sent on success. Caller holds g_ctx_lock
 * and has checked g_ctx.lens != NULL. @p why names the caller in the log.
 */
static bool
sr_ctx_send_lens_locked(enum leia_lens_action action, const char *why)
{
	if (action == LEIA_LENS_ACTION_NONE) {
		return true;
	}
	const bool enable = action == LEIA_LENS_ACTION_ENABLE;
	const bool first_on_ctx = !g_lens_owner.ctx_app_owned;
	SrResult res = enable ? srLensEnable(g_ctx.lens) : srLensDisable(g_ctx.lens);
	if (SR_FAILED(res)) {
		LOG_SR_ONCE("srLensEnable/Disable", res);
		return false;
	}
	leia_lens_owner_commit(&g_lens_owner, action);
	if (first_on_ctx) {
		/* One line per context: from here on the weaver no longer writes
		 * this context's lens preference (LeiaSR #266), so every later
		 * change must come from us. */
		U_LOG_W("leia_sr_sdk: lens %s (%s) — DisplayXR now owns this SR context's lens preference; "
		        "the weaver will no longer turn it on or off",
		        enable ? "ON" : "OFF", why);
	}
	return true;
}

/*!
 * A new context's lens handle exists: re-apply the standing lens state -- the
 * combined vote of the live display processors, or the last request sent when
 * none has voted -- if any request was ever sent (leia_lens_owner_linux.h).
 * Caller holds g_ctx_lock.
 */
static void
sr_ctx_reapply_lens_locked(void)
{
	const enum leia_lens_action action = leia_lens_owner_on_new_context(&g_lens_owner);
	if (action == LEIA_LENS_ACTION_NONE) {
		/* Deliberately NO srLensEnable at startup. The first lens call on a
		 * context takes the preference away from the weaver for the rest of
		 * the context's life (LeiaSR #266), which would lose the weaver's
		 * automatic "lens off when the window leaves the panel" -- the
		 * Windows-parity behaviour an untoggled session should get. The
		 * weaver turns the lens on by itself at its first woven frame. */
		return;
	}
	if (g_ctx.lens == NULL) {
		U_LOG_W("leia_sr_sdk: cannot re-apply lens %s to the new SR context: no lens handle",
		        action == LEIA_LENS_ACTION_ENABLE ? "ON" : "OFF");
		return;
	}
	(void)sr_ctx_send_lens_locked(action, "re-applied to a new SR context");
}

/*!
 * Lazily bring up the process-wide SR context, retrying srCreateInstance for
 * up to @p retry_budget_s while the SR runtime is unreachable (R-W1).
 * Returns the resulting seam code; SUCCESS ⟹ g_ctx.state == SR_CTX_READY.
 */
static enum leiasr_lnx_result
sr_ctx_ensure(double retry_budget_s)
{
	pthread_mutex_lock(&g_ctx_lock);
	if (!leia_sr_exit_allows_create(&g_exit)) {
		/* The process is exiting (the exit hook ran): SR's statics are being
		 * destroyed. Neither hand out the context nor build a new one. */
		pthread_mutex_unlock(&g_ctx_lock);
		return LEIASR_LNX_ERROR_SERVICE_UNAVAILABLE;
	}
	if (atomic_load(&g_teardown_in_flight)) {
		/* A timed-out teardown is still inside srDestroy* (SRService hung):
		 * no srCreateInstance next to it, and no second stranded thread. */
		static bool logged;
		if (!logged) {
			U_LOG_W("leia_sr_sdk: an earlier SR teardown is still running — no new SR context until it ends");
			logged = true;
		}
		pthread_mutex_unlock(&g_ctx_lock);
		return LEIASR_LNX_ERROR_SERVICE_UNAVAILABLE;
	}
	if (g_ctx.state == SR_CTX_READY && atomic_load(&g_ctx.context_invalid)) {
		if (g_ctx.live_weavers == 0) {
			/* The connection to SRService is gone and nothing is bound to
			 * this context any more: drop it and build a new one below. */
			U_LOG_W("leia_sr_sdk: replacing the invalidated SR context");
			/* The abandoned context's threads and callbacks live on
			 * and call into this .so. */
			sr_ctx_pin_module_locked("an invalidated SR context was abandoned with its callbacks registered");
			sr_ctx_abandon_locked();
			g_ctx.state = SR_CTX_UNINIT;
		} else {
			/* A live weaver is bound to the dead instance. Replacing the
			 * context under it would need re-creating the weaver and all
			 * the state set on it; that is not done here, so the session
			 * keeps the dead context and the next one recovers. */
			static bool logged;
			if (!logged) {
				U_LOG_W("leia_sr_sdk: SR context invalid but %u weaver(s) still alive on it — "
				        "keeping it until they are destroyed",
				        g_ctx.live_weavers);
				logged = true;
			}
		}
	}
	if (g_ctx.state == SR_CTX_READY) {
		pthread_mutex_unlock(&g_ctx_lock);
		return LEIASR_LNX_SUCCESS;
	}
	/* Cooldown: headless boxes call the display query per frame — don't
	 * hammer srCreateInstance when a zero-budget attempt just failed. */
	if (g_ctx.state == SR_CTX_FAILED && retry_budget_s <= 0.0 &&
	    os_monotonic_get_ns() - g_ctx.last_fail_ns < 1000000000L) {
		pthread_mutex_unlock(&g_ctx_lock);
		return LEIASR_LNX_ERROR_SERVICE_UNAVAILABLE;
	}

	enum leiasr_lnx_result out = LEIASR_LNX_ERROR_FAILED;
	const int64_t start_ns = os_monotonic_get_ns();
	const int64_t budget_ns = (int64_t)(retry_budget_s * 1e9);

	SrResult res;
	for (;;) {
		SrInstanceCreateInfo ci = SrInstanceCreateInfo(.applicationName = "DisplayXR-LeiaSR");
		res = srCreateInstance(&ci, &g_ctx.instance);
		if (SR_SUCCEEDED(res)) {
			break;
		}
		if (res != SR_ERROR_RUNTIME_UNAVAILABLE || os_monotonic_get_ns() - start_ns >= budget_ns) {
			if (res == SR_ERROR_RUNTIME_UNAVAILABLE) {
				U_LOG_W("leia_sr_sdk: SR runtime unavailable after %.1f s (%s; loader: %s)",
				        retry_budget_s, srResultToString(res), srGetLastLoaderError());
				out = LEIASR_LNX_ERROR_SERVICE_UNAVAILABLE;
			} else {
				U_LOG_W("leia_sr_sdk: srCreateInstance failed: %s", srResultToString(res));
			}
			goto fail;
		}
		os_nanosleep(250 * 1000 * 1000); /* 250 ms between connect attempts (R-W1) */
	}

	srSetLogCallback(g_ctx.instance, sr_ctx_on_sdk_log, NULL);

	/* New context: fence off callbacks from any abandoned one. */
	const uint32_t gen = atomic_fetch_add(&g_ctx.generation, 1) + 1;
	void *const gen_tag = (void *)(uintptr_t)gen;
	atomic_store(&g_ctx.context_invalid, false);

	/* Senses + callbacks BEFORE srInitialize (SDK lifecycle rule). */
	SrEyeTrackerCreateInfo tci = SrEyeTrackerCreateInfo(.enablePrediction = SR_TRUE);
	res = srCreateEyeTracker(g_ctx.instance, &tci, &g_ctx.tracker);
	if (SR_FAILED(res)) {
		/* No camera is non-fatal: the weaver still weaves, is_tracking
		 * stays false, poses fall back to nominal (R-T2). */
		U_LOG_W("leia_sr_sdk: srCreateEyeTracker failed (%s) — untracked weaving", srResultToString(res));
		g_ctx.tracker = NULL;
	} else {
		srEyeTrackerAddCallback(g_ctx.tracker, sr_ctx_on_eye_pair, gen_tag);
	}

	SrSystemMonitorCreateInfo mci = SrSystemMonitorCreateInfo();
	res = srCreateSystemMonitor(g_ctx.instance, &mci, &g_ctx.monitor);
	if (SR_SUCCEEDED(res)) {
		srSystemMonitorAddCallback(g_ctx.monitor, sr_ctx_on_system_event, gen_tag);
	} else {
		U_LOG_W("leia_sr_sdk: srCreateSystemMonitor failed (%s) — no tracking-state events",
		        srResultToString(res));
		g_ctx.monitor = NULL;
	}

	res = srInitialize(g_ctx.instance);
	if (SR_FAILED(res)) {
		U_LOG_W("leia_sr_sdk: srInitialize failed: %s", srResultToString(res));
		out = res == SR_ERROR_RUNTIME_UNAVAILABLE ? LEIASR_LNX_ERROR_SERVICE_UNAVAILABLE
		                                          : LEIASR_LNX_ERROR_FAILED;
		goto fail;
	}

	SrDisplayCreateInfo dci = SrDisplayCreateInfo(.window = 0); /* primary SR display */
	res = srCreateDisplay(g_ctx.instance, &dci, &g_ctx.display);
	if (SR_FAILED(res)) {
		U_LOG_W("leia_sr_sdk: srCreateDisplay failed: %s", srResultToString(res));
		g_ctx.display = NULL;
	}

	SrLensCreateInfo lci = SrLensCreateInfo();
	res = srCreateLens(g_ctx.instance, &lci, &g_ctx.lens);
	if (SR_FAILED(res)) {
		U_LOG_I("leia_sr_sdk: srCreateLens unavailable (%s) — 3D state from lens events only",
		        srResultToString(res));
		g_ctx.lens = NULL;
	}

	char version[64] = {0};
	srGetRuntimeVersion(g_ctx.instance, version, sizeof(version));
	U_LOG_W("leia_sr_sdk: REAL srSDK weaver backend active (runtime %s, API 1.0.0 prototype pin)", version);

	g_ctx.state = SR_CTX_READY;
	atomic_store(&g_ctx.display_info_dirty, true);

	/* Every path that creates a context comes through here -- first
	 * creation, a retry after a failed bring-up, and the replacement of an
	 * invalidated context above -- so this is the one place "the app took
	 * control" is carried over to a new context. */
	sr_ctx_reapply_lens_locked();

	/* srCreateEyeTracker / srInitialize / srCreateDisplay have registered
	 * SR's statics (startedContexts() among them) by now: the exit hook
	 * registered after them runs before their destructors. */
	sr_ctx_arm_exit_hook_locked(LEIA_SR_EXIT_SITE_CONTEXT);

	pthread_mutex_unlock(&g_ctx_lock);
	return LEIASR_LNX_SUCCESS;

fail:
	sr_ctx_teardown_locked();
	g_ctx.state = SR_CTX_FAILED;
	g_ctx.last_fail_ns = os_monotonic_get_ns();
	pthread_mutex_unlock(&g_ctx_lock);
	return out;
}

/*!
 * A real dlclose() of the plug-in (no exit: SR's statics are alive) should
 * find no context: leiasr_lnx_release_context() ran before the unload. One
 * still alive is torn down here as a last resort, which can hang inside
 * dlclose() — hence the WARN first. At process exit this runs from _dl_fini,
 * after every exit handler — SR's static destructors included — so it must
 * not touch SR then; the exit hook has already done the teardown (or decided
 * to leave the context), and this is a no-op (leia_sr_exit_linux.h).
 */
__attribute__((destructor)) static void
sr_ctx_shutdown(void)
{
	pthread_mutex_lock(&g_ctx_lock);
	if (leia_sr_exit_on_unload(&g_exit, g_ctx.state == SR_CTX_READY) == LEIA_SR_EXIT_TEARDOWN) {
		U_LOG_W("leia_sr_sdk: plug-in unloaded with a live SR context (not released before the unload) — "
		        "tearing it down inside dlclose(), which can block");
		sr_ctx_teardown_locked();
		g_ctx.state = SR_CTX_UNINIT;
	}
	pthread_mutex_unlock(&g_ctx_lock);
}

void
leiasr_lnx_release_context(void)
{
	pthread_mutex_lock(&g_ctx_lock);
	if (atomic_load(&g_teardown_in_flight)) {
		// The last release's teardown is still running (timed out, module
		// pinned); no context was created since (sr_ctx_ensure refuses).
		pthread_mutex_unlock(&g_ctx_lock);
		return;
	}
	const enum leia_sr_exit_action action = leia_sr_exit_on_release(
	    &g_exit, g_ctx.state == SR_CTX_READY, g_ctx.live_weavers, atomic_load(&g_ctx.context_invalid));
	switch (action) {
	case LEIA_SR_EXIT_TEARDOWN:
		if (sr_ctx_teardown_bounded_locked(SR_CTX_RELEASE_TIMEOUT_MS)) {
			U_LOG_I("leia_sr_sdk: SR context released before the plug-in unload");
		} else {
			/* The teardown thread is stuck in SR; its context's
			 * callbacks are still registered. Fence them off from the
			 * next context and keep the code they call mapped. */
			atomic_fetch_add(&g_ctx.generation, 1);
			sr_ctx_pin_module_locked("the SR teardown did not finish in time and still runs");
			U_LOG_W("leia_sr_sdk: SR teardown still blocked after %u ms (SRService hung?) — context "
			        "abandoned, teardown left running on its own thread",
			        SR_CTX_RELEASE_TIMEOUT_MS);
		}
		/* Handles are gone; reset the latched state too, as for an
		 * abandoned context, so the next context starts clean. */
		sr_ctx_abandon_locked();
		g_ctx.state = SR_CTX_UNINIT;
		break;
	case LEIA_SR_EXIT_LEAVE_CONTEXT_INVALID:
		/* No SR call (srDestroyInstance could block on the dead
		 * connection), so the context's threads and callbacks live on:
		 * fence them off from the next context and pin the module. */
		atomic_fetch_add(&g_ctx.generation, 1);
		sr_ctx_pin_module_locked("an invalidated SR context was forgotten with its callbacks registered");
		sr_ctx_abandon_locked();
		g_ctx.state = SR_CTX_UNINIT;
		U_LOG_W("leia_sr_sdk: invalidated SR context forgotten before the plug-in unload (srDestroyInstance "
		        "could block on the dead SRService connection)");
		break;
	case LEIA_SR_EXIT_LEAVE_WEAVER_ALIVE:
		sr_ctx_pin_module_locked("the SR context is kept for a live weaver");
		U_LOG_W("leia_sr_sdk: SR context kept: %u weaver(s) still alive on it", g_ctx.live_weavers);
		break;
	case LEIA_SR_EXIT_NOTHING:
	default: break;
	}
	pthread_mutex_unlock(&g_ctx_lock);
}

/*
 * Multi-screen capabilities of the INSTALLED SR runtime (weaver routing +
 * display binding), queried once per context and logged once. Fixed for a
 * runtime build (sr_instance.h), so the generation key only matters across an
 * SRService restart onto a different runtime. A runtime that predates the
 * structs leaves them at "not supported" (the installed 1.38: everything
 * false), and an SDK whose headers predate them compiles this to "unknown".
 * Caller holds g_ctx_lock and has a READY context.
 */
#ifdef DXR_LEIA_LNX_HAVE_SR_ROUTING
static struct leia_lnx_sr_multi_caps g_multi_caps;
static uint32_t g_multi_caps_generation = 0; // 0 = never queried

static struct leia_lnx_sr_multi_caps
sdk_multi_caps_locked(void)
{
	const uint32_t gen = atomic_load(&g_ctx.generation);
	if (g_multi_caps_generation != gen) {
		g_multi_caps_generation = gen;
		struct leia_lnx_sr_caps_chain chain;
		leia_lnx_sr_caps_chain_init(&chain);
		const SrResult res = srGetRuntimeCapabilities(g_ctx.instance, &chain.caps);
		g_multi_caps = leia_lnx_sr_caps_chain_reduce(res, &chain);
		if (SR_FAILED(res)) {
			U_LOG_W(
			    "leia_sr_sdk: srGetRuntimeCapabilities failed: %s — no weaver routing / display binding",
			    srResultToString(res));
		} else {
			U_LOG_W(
			    "leia_sr_sdk: SR multi-display caps: externalRouting=%u displayBinding=%u "
			    "maxBoundDisplays=%u%s",
			    (unsigned)g_multi_caps.external_routing, (unsigned)g_multi_caps.display_binding,
			    (unsigned)g_multi_caps.max_bound_displays,
			    (!g_multi_caps.external_routing && !g_multi_caps.display_binding)
			        ? " (runtime predates both: plain SDK-routed, unbound weavers)"
			        : "");
		}
	}
	return g_multi_caps;
}
#else
static struct leia_lnx_sr_multi_caps
sdk_multi_caps_locked(void)
{
	// SDK headers predate SrWeaverRoutingInfo / SrDisplayBindingInfo
	// (LeiaSR 1.38): nothing to chain, whatever the runtime could do.
	return (struct leia_lnx_sr_multi_caps){0};
}
#endif

/*! Refresh the cached display query from the SDK. Caller holds g_ctx_lock. */
static bool
sr_ctx_refresh_display_info_locked(void)
{
	if (g_ctx.display == NULL) {
		g_ctx.display_info_valid = false;
		return false;
	}

	SrBool32 valid = SR_FALSE;
	if (SR_FAILED(srDisplayIsValid(g_ctx.display, &valid)) || valid == SR_FALSE) {
		g_ctx.display_info_valid = false;
		return false;
	}

	struct leiasr_lnx_display_info info = {.valid = true};

	float w_cm = 0.0f, h_cm = 0.0f;
	int32_t px_w = 0, px_h = 0, rec_w = 0, rec_h = 0;
	SrRecti rect = {0};
	float nx = 0.0f, ny = 0.0f, nz = 0.0f;

	if (SR_FAILED(srDisplayGetPhysicalSize(g_ctx.display, &w_cm, &h_cm)) ||
	    SR_FAILED(srDisplayGetPhysicalResolution(g_ctx.display, &px_w, &px_h)) ||
	    SR_FAILED(srDisplayGetLocation(g_ctx.display, &rect)) ||
	    SR_FAILED(srDisplayGetRecommendedTextureSize(g_ctx.display, &rec_w, &rec_h)) ||
	    SR_FAILED(srDisplayGetDefaultViewingPosition(g_ctx.display, &nx, &ny, &nz))) {
		/* R-D4: headless-soft — a display that vanished mid-query. */
		g_ctx.display_info_valid = false;
		return false;
	}

	info.width_m = w_cm / 100.0f;
	info.height_m = h_cm / 100.0f;
	info.pixel_width = (uint32_t)px_w;
	info.pixel_height = (uint32_t)px_h;
	info.screen_left = (int32_t)rect.left;
	info.screen_top = (int32_t)rect.top;
	/* Per view. srDisplayGetRecommendedViewScale (LeiaSR q4, 2026-11-28) when the
	 * SDK declares it and the runtime answers: the display config's recommended
	 * view size over the panel, about 0.5 x 0.5. Else srDisplayGetRecommendedTextureSize,
	 * which is BOTH views side by side since LeiaSR #429 (ST-5814, SR 1.38+): reading
	 * it as one view gave the DS1 3840x1080 views (a 1.0 x 0.5 scale). A pre-#429
	 * runtime answered one view; that answer has the panel's aspect, not twice it,
	 * so it is kept as is (the macOS arm's rule). */
	const char *rec_src = "srDisplayGetRecommendedTextureSize";
	bool have_view = false;
#ifdef SR_HAS_DISPLAY_RECOMMENDED_VIEW_SCALE
	{
		float sx = 0.0f, sy = 0.0f;
		if (SR_SUCCEEDED(srDisplayGetRecommendedViewScale(g_ctx.display, &sx, &sy)) && sx > 0.0f && sy > 0.0f &&
		    px_w > 0 && px_h > 0) {
			info.recommended_view_width = (uint32_t)(sx * (float)px_w + 0.5f);
			info.recommended_view_height = (uint32_t)(sy * (float)px_h + 0.5f);
			rec_src = "srDisplayGetRecommendedViewScale";
			have_view = true;
		}
	}
#endif
	if (!have_view) {
		bool per_view_already = false;
		if (rec_w > 0 && rec_h > 0 && px_w > 0 && px_h > 0) {
			const double rec_aspect = (double)rec_w / (double)rec_h;
			const double px_aspect = (double)px_w / (double)px_h;
			per_view_already = rec_aspect < 1.5 * px_aspect;
		}
		info.recommended_view_width = (uint32_t)(per_view_already ? rec_w : rec_w / 2);
		info.recommended_view_height = (uint32_t)rec_h;
	}
	U_LOG_I("leia_lnx: recommended view %ux%u per view (from %s; texture size %dx%d, panel %dx%d)",
	        info.recommended_view_width, info.recommended_view_height, rec_src, rec_w, rec_h, px_w, px_h);
	/* Refresh (leia-plugin #184): srDisplayGetRefreshRate (slot 98) when the
	 * SDK has it and the installed runtime answers; else the 60 Hz constant
	 * (SR 1.38 has no getter — contract §8 R-D1). */
	info.refresh_mhz = 60000;
	const char *refresh_src = "HARDCODED 60 Hz (SDK has no srDisplayGetRefreshRate)";
#ifdef DXR_LEIA_LNX_HAVE_SR_REFRESH
	{
		float hz = 0.0f;
		const SrResult rr = srDisplayGetRefreshRate(g_ctx.display, &hz);
		if (SR_SUCCEEDED(rr) && hz >= 1.0f && hz <= 1000.0f) {
			info.refresh_mhz = (uint32_t)(hz * 1000.0f + 0.5f);
			refresh_src = "from srDisplayGetRefreshRate";
		} else {
			// SR_ERROR_FUNCTION_UNSUPPORTED = a runtime older than the header.
			refresh_src = SR_FAILED(rr) ? "60 Hz fallback (srDisplayGetRefreshRate failed)"
			                            : "60 Hz fallback (srDisplayGetRefreshRate out of range)";
			static bool rr_logged;
			if (!rr_logged) {
				U_LOG_I("leia_sr_sdk: srDisplayGetRefreshRate: %s (%.2f Hz) — keeping 60 Hz",
				        SR_FAILED(rr) ? srResultToString(rr) : "implausible", hz);
				rr_logged = true;
			}
		}
	}
#endif
	info.nominal_viewer_x_m = nx / 1000.0f;
	info.nominal_viewer_y_m = ny / 1000.0f;
	info.nominal_viewer_z_m = nz / 1000.0f;

	/* SRService-Linux does not yet populate per-panel display geometry: on an
	 * unconfigured panel it reports its built-in default (344.2 x 193.6 mm
	 * 15.6" quad — the same constants the Windows probe uses as a last-resort
	 * fallback, leia_sr_probe.cpp) plus a nominal viewer derived from that
	 * default. Accepting it verbatim shrinks the runtime's Kooima screen quad
	 * ~1.7x on a 27" panel — wrong frusta, wrong convergence plane ("cube out
	 * of focus"). Detect the canned default and override the physical size
	 * from the panel's own EDID; re-derive the nominal viewer from the real
	 * height (design position ~ centre, ~1.9x width in front is SR's own
	 * ratio, but plain (0, 0, max(nz_scaled, 0.45)) matches the Windows
	 * fallback semantics and keeps the axis on panel-centre). */
	const bool sr_default_geometry = (w_cm > 34.3f && w_cm < 34.6f && h_cm > 19.2f && h_cm < 19.5f);
	if (sr_default_geometry) {
		float edid_w = 0.0f, edid_h = 0.0f;
		if (leia_lnx_edid_panel_physical_size(&edid_w, &edid_h)) {
			const float scale = edid_w / info.width_m;
			U_LOG_W("leia_sr_sdk: SR reported its DEFAULT display geometry (%.1fx%.1f cm) — "
			        "overriding physical size from EDID: %.3fx%.3f m (nominal viewer scaled %.2fx)",
			        w_cm, h_cm, edid_w, edid_h, scale);
			info.width_m = edid_w;
			info.height_m = edid_h;
			/* The default-derived nominal is for the wrong quad; scale its Z
			 * with the size ratio and drop the bogus Y offset. */
			info.nominal_viewer_x_m = 0.0f;
			info.nominal_viewer_y_m = 0.0f;
			info.nominal_viewer_z_m = info.nominal_viewer_z_m * scale;
		} else {
			U_LOG_W("leia_sr_sdk: SR reported its DEFAULT display geometry (%.1fx%.1f cm) and "
			        "no EDID size available — projection geometry will be wrong on large panels",
			        w_cm, h_cm);
		}
	}

	/* NB: recommended per-view size is passed through as-is (e.g. 0.5x0.5 of
	 * the panel for the 2-view mode — half-size views, tiled 2x1 from the
	 * atlas origin). The weave path hands the srSDK weaver the CONTENT rect
	 * (view_width*cols x view_height*rows) via the crop/flip intermediate in
	 * leiasr_lnx_weave — never the whole worst-case atlas — per the runtime's
	 * crop-before-the-DP rule (ADR-030). */

	static bool logged;
	if (!logged) {
		U_LOG_I(
		    "leia_sr_sdk: display %dx%d px, %.1fx%.1f cm, at (%d,%d), recommended %ux%u "
		    "per view, nominal viewer Z %.0f mm, refresh %.3f Hz %s",
		    px_w, px_h, w_cm, h_cm, (int)rect.left, (int)rect.top, info.recommended_view_width,
		    info.recommended_view_height, nz, info.refresh_mhz / 1000.0,
		    refresh_src);
		logged = true;
	}

	g_ctx.display_info = info;
	g_ctx.display_info_valid = true;
	atomic_store(&g_ctx.display_info_dirty, false);
	return true;
}


/*
 *
 * Probe entry points (leia_interface.h) — real probe, unlike the stub.
 *
 */

static struct leiasr_probe_result g_probe_cache;
static bool g_probe_cached = false;

bool
leiasr_probe_display(double timeout_seconds)
{
	if (sr_ctx_ensure(timeout_seconds) != LEIASR_LNX_SUCCESS) {
		g_probe_cache = (struct leiasr_probe_result){.hw_found = false};
		g_probe_cached = true;
		return false;
	}

	pthread_mutex_lock(&g_ctx_lock);
	bool found = g_ctx.display_info_valid || sr_ctx_refresh_display_info_locked();
	const struct leiasr_lnx_display_info *di = &g_ctx.display_info;
	g_probe_cache = (struct leiasr_probe_result){
	    .hw_found = found,
	    .pixel_w = found ? di->pixel_width : 0,
	    .pixel_h = found ? di->pixel_height : 0,
	    .refresh_hz = found ? di->refresh_mhz / 1000.0f : 0.0f,
	    .display_w_m = found ? di->width_m : 0.0f,
	    .display_h_m = found ? di->height_m : 0.0f,
	    .nominal_z_m = found ? di->nominal_viewer_z_m : 0.0f,
	};
	g_probe_cached = true;
	pthread_mutex_unlock(&g_ctx_lock);
	return found;
}

bool
leiasr_get_probe_results(struct leiasr_probe_result *out)
{
	if (!g_probe_cached || out == NULL) {
		return false;
	}
	*out = g_probe_cache;
	return true;
}


/*
 *
 * Per-DP weaver state.
 *
 */

#define FB_CACHE_SIZE 8

struct sdk_fb_cache_entry
{
	VkImage image;
	uint32_t width, height;
	VkFormat format;
	VkImageView view;
	VkFramebuffer fb;
};

/*!
 * Per-weaver state of the stamp-to-light log (sdk_panel_timing_poll), the C
 * twin of the Windows leia_sr_v2_panel_timing_log.
 */
struct sdk_panel_timing_log
{
	uint32_t weaves;       //!< weaves seen since the target engaged
	uint32_t lines;        //!< WARN lines written for this weaver
	bool logged_any;       //!< a value line was written (last_* valid)
	int32_t last_result;   //!< SrStampToLightResult last logged
	int64_t last_added_us; //!< stampToLightAddedUs last logged
	bool absent;           //!< nothing to read: logged once, polling stopped
};

struct leiasr_lnx
{
	struct leiasr_lnx_create_info info;
	SrWeaver weaver;

	/* MANAGED/MANUAL tracking-loss mode (R-T4/R-T5): what the runtime asked
	 * for, and what the current weaver has taken. Reconciled in
	 * leiasr_lnx_get_predicted_eyes, so a recreated weaver picks it up. */
	atomic_uint loss_mode_wanted; //!< 0 = MANAGED, 1 = MANUAL
	pthread_mutex_t loss_mode_lock;
	bool loss_mode_lock_init;
	SrWeaver loss_applied_weaver;
	unsigned loss_applied_wanted;
	bool loss_manual; //!< the weaver really is in MANUAL

	/* Multi-screen M4: what the weaver was actually created with (after any
	 * fallback). An EXTERNAL-routed weaver never votes the lens, so its
	 * creation and destruction drive the lens owner (leia_lens_owner_linux.h). */
	bool external_routed;
	bool display_bound;
	bool display_binding_refused; //!< a binding was chained and SR refused it (see the seam)

	VkRenderPass render_pass; //!< backend-owned, single color attachment (loadOp LOAD)
	VkFormat render_pass_format;

	/* Internal view+fb cache for the output->framebuffer == NULL case,
	 * flushed by leiasr_lnx_output_invalidated (device idle guaranteed). */
	struct sdk_fb_cache_entry fb_cache[FB_CACHE_SIZE];
	uint32_t fb_cache_next;

	/* Y-flip intermediate: srSDK 1.0.0's Vulkan weaver has no input-flip
	 * toggle and samples the SBS input with the opposite V convention from
	 * the Windows SR VK weaver, so a Vulkan-rendered (Y-down) atlas weaves
	 * upside-down. When input->y_flip is set we flip-blit the atlas into
	 * this backend-owned intermediate and hand ITS view to the weaver.
	 * Lazily (re)created on size/format change; freed with the backend. */
	VkImage flip_image;
	VkDeviceMemory flip_memory;
	VkImageView flip_view;
	uint32_t flip_w, flip_h;
	VkFormat flip_format;

	/* Gamma / ADR-021 (runtime#1484). Two independent inputs decide the
	 * weave shader's sRGB conversion pair: @p atlas_linear, which the RUNTIME
	 * declares through the base DP's set_atlas_encoding slot, and
	 * @p hw_encodes, the target-format half only we can see. The pair itself
	 * is derived + applied by sdk_apply_srgb_conversion(); srgb_read/
	 * srgb_write/srgb_applied latch what the SDK was last told so the log
	 * fires ON CHANGE ONLY, and srgb_dirty defers the SDK call to the weave
	 * (render thread) — see leiasr_lnx_set_atlas_linear(). */
	bool atlas_linear;
	bool hw_encodes;
	bool input_decodes; //!< the atlas view the weaver samples is a *_SRGB view: sampling decodes
	bool srgb_dirty;
	bool srgb_applied;
	SrBool32 srgb_read;
	SrBool32 srgb_write;

	struct leiasr_lnx_eye_pair_mm last_good_pair;
	bool have_last_good;

	/* 2D under the lens (ADR-027 Amendment). The compose ORDER is sticky per
	 * weaver and one weaver lives exactly as long as this struct, so the probe
	 * runs once per instance (compose_probed) and its answer is compose_ok.
	 * compose_strength_* latch the filter strength last APPLIED (sticky in SR
	 * too), so the SDK call is made on change only. */
	bool compose_probed;
	bool compose_ok;
	bool compose_strength_valid;
	float compose_strength_applied;
	bool compose_announced;   //!< first composited weave logged
	bool compose_lost_logged; //!< a layer that reached the weave but could not be composited

	/* Absolute weave target (leiasr_lnx_weave_target_engage). Decided once
	 * per weaver -- one weaver lives exactly as long as this struct -- and,
	 * once engaged, never undone: never cleared, never mixed with
	 * srWeaverSetLatency (see drv_leia/leia_sr_v2_common.h). Render thread. */
	int target_state;             //!< 0 undecided, 1 engaged, 2 not used
	bool target_pending;          //!< a target was set for the weave now running
	bool target_logged;           //!< one-shot acceptance log fired
	uint64_t target_pending_us;   //!< the absolute target we set (srGetTimeUs clock)
	uint64_t target_pending_h_us; //!< the horizon it was built from
	bool target_failed_logged;    //!< srWeaverSetTargetTime / srGetTimeUs failed mid-run (once)
	struct sdk_panel_timing_log panel_timing; //!< stamp-to-light log, engaged weavers

	/* srWeaverPredictEyePositionsAt for the app's eyes (leiasr_lnx_get_eyes_at):
	 * 0 usable or not asked yet, 2 refused by this SR runtime. Any thread. */
	atomic_int eyes_at_state;
	atomic_bool eyes_at_logged;

	/* DXR_LEIA_SR_TARGET_STATS=1 (the Windows knob): a 5 s summary of the
	 * horizons and targets pushed, and of the eyes-at asks. Diagnostic only. */
	struct
	{
		uint32_t n;                //!< weaves with a target in this window
		uint32_t h_us[1024];       //!< the runtime's horizon before the clamp (0 = a fallback target)
		uint32_t ahead_us[1024];   //!< target - srGetTimeUs at the push
		uint64_t win_start_ns;     //!< CLOCK_MONOTONIC start of the window
		atomic_uint ea_n;          //!< eyes-at asks
		atomic_uint ea_ok;         //!< answered by SR
		atomic_llong ea_sum_us;    //!< sum of (asked time - now)
		atomic_llong ea_min_us;
		atomic_llong ea_max_us;
	} tstats;
};

static void
sdk_log_target_acceptance(struct leiasr_lnx *lnx);
static void
sdk_panel_timing_poll(struct leiasr_lnx *lnx);

static void
sdk_flip_cache_flush(struct leiasr_lnx *lnx)
{
	if (lnx->flip_view != VK_NULL_HANDLE) {
		vkDestroyImageView(lnx->info.device, lnx->flip_view, NULL);
	}
	if (lnx->flip_image != VK_NULL_HANDLE) {
		vkDestroyImage(lnx->info.device, lnx->flip_image, NULL);
	}
	if (lnx->flip_memory != VK_NULL_HANDLE) {
		vkFreeMemory(lnx->info.device, lnx->flip_memory, NULL);
	}
	lnx->flip_view = VK_NULL_HANDLE;
	lnx->flip_image = VK_NULL_HANDLE;
	lnx->flip_memory = VK_NULL_HANDLE;
	lnx->flip_w = lnx->flip_h = 0;
	lnx->flip_format = VK_FORMAT_UNDEFINED;
}

/*! Lazily (re)create the flip intermediate for the given atlas dims/format.
 * Returns the sampleable view, or VK_NULL_HANDLE on failure (caller weaves
 * unflipped rather than dropping the frame). */
static VkImageView
sdk_flip_get_view(struct leiasr_lnx *lnx, uint32_t w, uint32_t h, VkFormat format)
{
	if (lnx->flip_view != VK_NULL_HANDLE && lnx->flip_w == w && lnx->flip_h == h &&
	    lnx->flip_format == format) {
		return lnx->flip_view;
	}
	sdk_flip_cache_flush(lnx);

	VkImageCreateInfo img_info = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
	    .imageType = VK_IMAGE_TYPE_2D,
	    .format = format,
	    .extent = {w, h, 1},
	    .mipLevels = 1,
	    .arrayLayers = 1,
	    .samples = VK_SAMPLE_COUNT_1_BIT,
	    .tiling = VK_IMAGE_TILING_OPTIMAL,
	    .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
	    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	};
	if (vkCreateImage(lnx->info.device, &img_info, NULL, &lnx->flip_image) != VK_SUCCESS) {
		return VK_NULL_HANDLE;
	}

	VkMemoryRequirements req;
	vkGetImageMemoryRequirements(lnx->info.device, lnx->flip_image, &req);
	VkPhysicalDeviceMemoryProperties props;
	vkGetPhysicalDeviceMemoryProperties(lnx->info.physical_device, &props);
	uint32_t type = UINT32_MAX;
	for (uint32_t i = 0; i < props.memoryTypeCount; i++) {
		if ((req.memoryTypeBits & (1u << i)) &&
		    (props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
			type = i;
			break;
		}
	}
	VkMemoryAllocateInfo alloc = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
	    .allocationSize = req.size,
	    .memoryTypeIndex = type,
	};
	if (type == UINT32_MAX ||
	    vkAllocateMemory(lnx->info.device, &alloc, NULL, &lnx->flip_memory) != VK_SUCCESS ||
	    vkBindImageMemory(lnx->info.device, lnx->flip_image, lnx->flip_memory, 0) != VK_SUCCESS) {
		sdk_flip_cache_flush(lnx);
		return VK_NULL_HANDLE;
	}

	VkImageViewCreateInfo view_info = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
	    .image = lnx->flip_image,
	    .viewType = VK_IMAGE_VIEW_TYPE_2D,
	    .format = format,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	if (vkCreateImageView(lnx->info.device, &view_info, NULL, &lnx->flip_view) != VK_SUCCESS) {
		sdk_flip_cache_flush(lnx);
		return VK_NULL_HANDLE;
	}
	lnx->flip_w = w;
	lnx->flip_h = h;
	lnx->flip_format = format;
	U_LOG_I("leia_sr_sdk: created y-flip intermediate %ux%u (srSDK weaver has no input flip)", w, h);
	return lnx->flip_view;
}

/*! Record the flip blit: atlas (SHADER_READ) -> intermediate (-> SHADER_READ),
 * vertically mirrored. Whole-image overwrite, so the intermediate's oldLayout
 * is UNDEFINED every frame (legal + skips a redundant transition). */
static void
sdk_record_flip_blit(struct leiasr_lnx *lnx, VkCommandBuffer cmd_buffer,
                     const struct leiasr_lnx_weave_input *input, uint32_t w, uint32_t h)
{
	VkImageMemoryBarrier pre[2] = {
	    {
	        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	        .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
	        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
	        .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	        .image = input->atlas_image,
	        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	    },
	    {
	        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	        .srcAccessMask = 0,
	        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	        .image = lnx->flip_image,
	        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	    },
	};
	vkCmdPipelineBarrier(cmd_buffer,
	                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
	                     VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, pre);

	VkImageBlit blit = {
	    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .srcOffsets = {{0, (int32_t)h, 0}, {(int32_t)w, 0, 1}}, // mirrored V
	    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .dstOffsets = {{0, 0, 0}, {(int32_t)w, (int32_t)h, 1}},
	};
	vkCmdBlitImage(cmd_buffer, input->atlas_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	               lnx->flip_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
	               VK_FILTER_NEAREST);

	VkImageMemoryBarrier post[2] = {
	    {
	        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	        .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
	        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
	        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	        .image = input->atlas_image,
	        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	    },
	    {
	        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
	        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	        .image = lnx->flip_image,
	        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	    },
	};
	vkCmdPipelineBarrier(cmd_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
	                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 2, post);
}

/*!
 * Does the WSI/render-pass encode linear→sRGB for us on write?
 *
 * An `*_SRGB` colour attachment makes the HW convert the shader's linear output
 * to sRGB on store; a `*_UNORM` one stores the shader's bytes verbatim. The
 * weave's own output conversion has to complement whichever it is — see the
 * ADR-021 block in leiasr_lnx_create().
 *
 * The compositor only *prefers* B8G8R8A8_UNORM and otherwise takes the
 * surface's first reported format (runtime comp_vk_native_target.cpp), so an
 * `*_SRGB` target is reachable on a driver that doesn't expose the UNORM
 * sibling — this must not be assumed away.
 */
static bool
sdk_format_is_srgb(VkFormat format)
{
	switch (format) {
	case VK_FORMAT_R8G8B8A8_SRGB:
	case VK_FORMAT_B8G8R8A8_SRGB:
	case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
	case VK_FORMAT_R8G8B8_SRGB:
	case VK_FORMAT_B8G8R8_SRGB:
	case VK_FORMAT_R8_SRGB:
	case VK_FORMAT_R8G8_SRGB: return true;
	default: return false;
	}
}

/*!
 * Derive the weave shader's sRGB read/write conversion pair and tell the SDK.
 *
 * Gamma / ADR-021 (runtime#778, this repo #247, runtime#1484). Two independent
 * inputs decide it, one from each side of the seam:
 *
 *   atlas_linear  The **runtime declares** it, out-of-band, through the base
 *                 display-processor slot `set_atlas_encoding` (ADR-021, wired
 *                 in leia_display_processor_linux.c). The plug-in no longer
 *                 GUESSES the atlas's transfer function — removing that guess
 *                 is the whole point of runtime#1484. The default is false =
 *                 display-referred / sRGB-ENCODED, because
 *                 XRT_ATLAS_ENCODING_ENCODED is 0 so an un-negotiated path
 *                 degrades to encoded passthrough and never to a spurious
 *                 "linear" — a runtime that never calls the slot therefore
 *                 lands on exactly the #247 behaviour.
 *   hw_encodes    Whether the *target* format encodes linear→sRGB on store
 *                 (`*_SRGB`) or stores our bytes verbatim (`*_UNORM`) — see
 *                 sdk_format_is_srgb(). This is a fact about the present
 *                 surface that the runtime cannot see, so it stays local.
 *
 * srSDK semantics: read = SR_TRUE decodes sRGB→linear as the shader samples
 * the atlas; write = SR_TRUE encodes linear→sRGB as it writes the target.
 *
 * The weave itself must run on LINEAR values: the anti-crosstalk term
 * L - g*(R - L) subtracts the fraction of the other view's light that leaks
 * through the lens, and the view blend mixes light, so both are energy sums.
 * Fed gamma-encoded values the correction is wrong in proportion to the
 * encoding, and where it is strongest (large angles, the 0.50 cap) it shows
 * as the correction blowing up. So the shader always decodes what is encoded
 * and always encodes what the target will not:
 *
 *   atlas     target    read  write  why
 *   ENCODED   *_UNORM   T     T      decode, weave in linear, encode
 *   ENCODED   *_SRGB    T     F      decode so the HW encode doesn't double
 *   LINEAR    *_UNORM   F     T      we encode; the HW won't (#778-era pair)
 *   LINEAR    *_SRGB    F     F      hand the HW linear, it encodes
 *
 *   read  = !atlas_linear && !input_decodes
 *   write = !hw_encodes
 *
 * input_decodes: the atlas view the weaver samples is itself a *_SRGB view (the
 * runtime's choice, not this plug-in's), whose sampler already decodes; the
 * shader then must not decode a second time. The runtime reads an sRGB
 * swapchain through a UNORM view today (#1935), so the table above holds.
 *
 * The first row was (F,F), a passthrough that wove gamma values; on a 27"
 * panel (product ZR) the anti-crosstalk visibly blew up off-axis. (T,T) is the
 * identity for every pixel the weave does not mix or correct: the decode and
 * encode are the shader's own float math around the weave, so no 8-bit
 * intermediate rounds a dark code.
 *
 * History worth not re-learning: this pair flipped twice on honest on-panel
 * readings six weeks apart — (F,T) for runtime#778's crushed-dark (linear bytes
 * sent to an sRGB display exaggerate a near-neutral clear's channel ratio by
 * ^2.2, which is why it read BLUE rather than merely dark), then back to (F,F)
 * for #247's washed-out. Both readings were real; the bug was that a single
 * *constant* cannot express two different atlases. It is no longer a constant —
 * the runtime says which atlas it sent, so both rows are reachable without
 * anyone flipping anything a third time. Neither reading was about the
 * conversion pair as such: (T,T) on an ENCODED atlas leaves those pixels
 * byte-for-byte where (F,F) did.
 *
 * DXR_LEIA_SRGB **stays**, as the plug-in-side kill switch / diagnostic
 * override: "RW", each of 0/1, applied LAST so it wins over both inputs above
 * (=01 restores the pre-#247 pair for a rebuild-free on-panel A/B; =00 pins
 * the old gamma-space passthrough, e.g. to A/B the anti-crosstalk). It is a diagnostic,
 * not a setting: never document it as one.
 *
 * Called at create and, when the declaration changed, from the weave — so the
 * U_LOG_W below is gated on the applied pair actually changing (first apply
 * counts), never per-frame.
 */
static void
sdk_apply_srgb_conversion(struct leiasr_lnx *lnx)
{
	if (lnx == NULL || lnx->weaver == NULL) {
		return;
	}
	lnx->srgb_dirty = false;

	SrBool32 srgb_read = (!lnx->atlas_linear && !lnx->input_decodes) ? SR_TRUE : SR_FALSE;
	SrBool32 srgb_write = !lnx->hw_encodes ? SR_TRUE : SR_FALSE;
	const char *reason =
	    lnx->atlas_linear
	        ? (lnx->hw_encodes ? "atlas LINEAR + *_SRGB target: hand the HW linear, it encodes"
	                           : "atlas LINEAR + *_UNORM target: we encode, the HW won't")
	        : lnx->input_decodes ? (lnx->hw_encodes ? "atlas ENCODED on an *_SRGB view + *_SRGB target: the hardware decodes and encodes"
	                                                : "atlas ENCODED on an *_SRGB view + *_UNORM target: the sampler decodes, we encode")
	        : (lnx->hw_encodes ? "atlas ENCODED + *_SRGB target: decode so the HW encode doesn't double"
	                           : "atlas ENCODED + *_UNORM target: decode, weave in linear light, encode");

	const char *srgb_override = getenv("DXR_LEIA_SRGB");
	if (srgb_override != NULL && srgb_override[0] != '\0' && srgb_override[1] != '\0') {
		srgb_read = srgb_override[0] == '1' ? SR_TRUE : SR_FALSE;
		srgb_write = srgb_override[1] == '1' ? SR_TRUE : SR_FALSE;
		reason = "DXR_LEIA_SRGB kill switch / diagnostic override";
	}

	const bool changed = !lnx->srgb_applied || srgb_read != lnx->srgb_read || srgb_write != lnx->srgb_write;

	SrResult res = srWeaverSetShaderSRGBConversion(lnx->weaver, srgb_read, srgb_write);
	if (SR_FAILED(res)) {
		LOG_SR_ONCE("srWeaverSetShaderSRGBConversion", res);
		return;
	}
	lnx->srgb_read = srgb_read;
	lnx->srgb_write = srgb_write;
	lnx->srgb_applied = true;

	if (changed) {
		U_LOG_W("leia_sr_sdk: weave sRGB conversion read=%u write=%u — %s", (unsigned)srgb_read,
		        (unsigned)srgb_write, reason);
	}
}

/*!
 * Issue #280: the ordering the weave render pass's EXTERNAL->0 subpass
 * dependency used to provide, as a barrier recorded before the pass begins.
 * Prior colour-attachment or transfer writes to the target (the runtime's
 * pre-weave transition, a 2D frame's blit, a previous overlay) happen before
 * the weave's LOAD and its blended draw. Layout unchanged: the target is in
 * COLOR_ATTACHMENT_OPTIMAL here (runtime pre-weave barrier), as both passes
 * that can draw into it declare.
 */
static void
sdk_weave_target_barrier(VkCommandBuffer cmd_buffer, VkImage image)
{
	VkImageMemoryBarrier b = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vkCmdPipelineBarrier(cmd_buffer, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
	                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

static VkResult
sdk_create_render_pass(struct leiasr_lnx *lnx, VkFormat format)
{
	/* loadOp LOAD + COLOR_ATTACHMENT_OPTIMAL in/out: the weave lands inside
	 * a viewport of a target whose other regions (mixed 2D/3D canvas) must
	 * survive, and the DP-side convention keeps targets in attachment
	 * layout around process_atlas. */
	VkAttachmentDescription att = {
	    .format = format,
	    .samples = VK_SAMPLE_COUNT_1_BIT,
	    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
	    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
	    .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
	    .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
	    .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	};
	VkAttachmentReference att_ref = {
	    .attachment = 0,
	    .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	};
	VkSubpassDescription subpass = {
	    .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
	    .colorAttachmentCount = 1,
	    .pColorAttachments = &att_ref,
	};
	/* NO subpass dependencies (issue #280). The weaver draws with a pipeline
	 * built against ITS OWN RenderPassCache pass (vkweaver.cpp), which declares
	 * dependencyCount = 0 (the dependency is commented out there). Render-pass
	 * compatibility (Vulkan "Render Pass Compatibility") exempts only layouts
	 * and load/store ops — dependencies must match — so the two dependencies
	 * this pass used to declare made every weave draw
	 * VUID-vkCmdDraw-renderPass-02684 ("dependencyCount 2 vs 0"). The ordering
	 * those dependencies gave is now an explicit barrier in leiasr_lnx_weave
	 * (sdk_weave_target_barrier); consumers after the pass carry their own
	 * COLOR_ATTACHMENT_OUTPUT-sourced barrier. */
	VkRenderPassCreateInfo rp_info = {
	    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
	    .attachmentCount = 1,
	    .pAttachments = &att,
	    .subpassCount = 1,
	    .pSubpasses = &subpass,
	    .dependencyCount = 0,
	    .pDependencies = NULL,
	};
	lnx->render_pass_format = format;
	return vkCreateRenderPass(lnx->info.device, &rp_info, NULL, &lnx->render_pass);
}

static void
sdk_fb_cache_flush(struct leiasr_lnx *lnx)
{
	for (uint32_t i = 0; i < FB_CACHE_SIZE; i++) {
		struct sdk_fb_cache_entry *e = &lnx->fb_cache[i];
		if (e->fb != VK_NULL_HANDLE) {
			vkDestroyFramebuffer(lnx->info.device, e->fb, NULL);
		}
		if (e->view != VK_NULL_HANDLE) {
			vkDestroyImageView(lnx->info.device, e->view, NULL);
		}
		*e = (struct sdk_fb_cache_entry){0};
	}
	lnx->fb_cache_next = 0;
}

static VkFramebuffer
sdk_fb_cache_get(struct leiasr_lnx *lnx, const struct leiasr_lnx_weave_output *output)
{
	for (uint32_t i = 0; i < FB_CACHE_SIZE; i++) {
		struct sdk_fb_cache_entry *e = &lnx->fb_cache[i];
		if (e->fb != VK_NULL_HANDLE && e->image == output->image && e->width == output->width &&
		    e->height == output->height && e->format == output->format) {
			return e->fb;
		}
	}

	struct sdk_fb_cache_entry *e = &lnx->fb_cache[lnx->fb_cache_next];
	lnx->fb_cache_next = (lnx->fb_cache_next + 1) % FB_CACHE_SIZE;
	if (e->fb != VK_NULL_HANDLE) {
		vkDestroyFramebuffer(lnx->info.device, e->fb, NULL);
		e->fb = VK_NULL_HANDLE;
	}
	if (e->view != VK_NULL_HANDLE) {
		vkDestroyImageView(lnx->info.device, e->view, NULL);
		e->view = VK_NULL_HANDLE;
	}

	VkImageViewCreateInfo view_info = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
	    .image = output->image,
	    .viewType = VK_IMAGE_VIEW_TYPE_2D,
	    .format = output->format,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	if (vkCreateImageView(lnx->info.device, &view_info, NULL, &e->view) != VK_SUCCESS) {
		return VK_NULL_HANDLE;
	}
	VkFramebufferCreateInfo fb_info = {
	    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
	    .renderPass = lnx->render_pass,
	    .attachmentCount = 1,
	    .pAttachments = &e->view,
	    .width = output->width,
	    .height = output->height,
	    .layers = 1,
	};
	if (vkCreateFramebuffer(lnx->info.device, &fb_info, NULL, &e->fb) != VK_SUCCESS) {
		vkDestroyImageView(lnx->info.device, e->view, NULL);
		e->view = VK_NULL_HANDLE;
		return VK_NULL_HANDLE;
	}
	e->image = output->image;
	e->width = output->width;
	e->height = output->height;
	e->format = output->format;
	return e->fb;
}

/*!
 * Passthrough SBS blit — same body as the Track A stub. Used when the grid
 * isn't the 2×1 srSDK 1.0.0 supports (no tile-grid param — contract §8 R-W4).
 */
static void
sdk_passthrough_blit(VkCommandBuffer cmd_buffer,
                     const struct leiasr_lnx_weave_input *input,
                     const struct leiasr_lnx_weave_output *output,
                     VkRect2D viewport)
{
	const int32_t src_w = (int32_t)(input->view_width * input->tile_columns);
	const int32_t src_h = (int32_t)(input->view_height * input->tile_rows);

	VkImageMemoryBarrier pre[2] = {
	    {
	        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	        .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
	        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
	        .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	        .image = input->atlas_image,
	        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	    },
	    {
	        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	        .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	        .image = output->image,
	        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	    },
	};
	vkCmdPipelineBarrier(cmd_buffer,
	                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	                     VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, pre);

	const int32_t src_y0 = input->y_flip ? src_h : 0;
	const int32_t src_y1 = input->y_flip ? 0 : src_h;
	VkImageBlit blit = {
	    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .srcOffsets = {{0, src_y0, 0}, {src_w, src_y1, 1}},
	    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .dstOffsets = {{viewport.offset.x, viewport.offset.y, 0},
	                   {viewport.offset.x + (int32_t)viewport.extent.width,
	                    viewport.offset.y + (int32_t)viewport.extent.height, 1}},
	};
	vkCmdBlitImage(cmd_buffer, input->atlas_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, output->image,
	               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);

	VkImageMemoryBarrier post[2] = {
	    {
	        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	        .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
	        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
	        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	        .image = input->atlas_image,
	        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	    },
	    {
	        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT,
	        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	        .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	        .image = output->image,
	        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	    },
	};
	vkCmdPipelineBarrier(cmd_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
	                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
	                     0, NULL, 0, NULL, 2, post);
}


/*
 *
 * 2D under the lens (ADR-027 Amendment) — srWeaverSetComposeOrder +
 * srWeaverSetComposeInputsVulkan (LeiaSR ST-5801 / ST-5792), plus the v14
 * cache hint (srWeaverSetComposeLayerUnchanged) and the v15 strength
 * (srWeaverSetComposeFilterStrength).
 *
 * Every one of these goes through the loader trampoline, like
 * srWeaverSnapToPhase: an installed SR runtime that predates a call answers
 * SR_ERROR_FUNCTION_UNSUPPORTED, which is the run-time guard. The build-time
 * guard is CMake's check_symbol_exists against the SAME loader archive (see
 * CMakeLists.txt) — the trampolines dispatch by slot index, so only a loader
 * from the runtime's own tree is safe, exactly as for the snap call.
 *
 */

static void
sdk_compose_log_lost(struct leiasr_lnx *lnx, const char *why)
{
	if (!lnx->compose_lost_logged) {
		lnx->compose_lost_logged = true;
		U_LOG_W("leia_sr_sdk: 2D over-layer reached the weave but was NOT composited (%s) — dropped this frame "
		        "(logged once)",
		        why);
	}
}

bool
leiasr_lnx_compose_available(struct leiasr_lnx *lnx)
{
#ifdef DXR_LEIA_LNX_HAVE_SR_COMPOSE
	if (lnx == NULL || lnx->weaver == NULL) {
		return false;
	}
	if (lnx->compose_probed) {
		return lnx->compose_ok;
	}
	lnx->compose_probed = true;
	if (!debug_get_bool_option_sr_compose()) {
		U_LOG_W("leia_sr_sdk: SR weaver 2D compose DISABLED by DXR_LEIA_SR_COMPOSE=0 — the runtime composites "
		        "the 2D over-layer post-weave");
		return false;
	}
	/* SR_COMPOSE_ORDER_2D_OVER (1), deliberately NOT 2D_OVER_COVERAGE (3) as on
	 * Windows. Order 3 writes the filtered 2D coverage into the output alpha,
	 * i.e. alpha 0 over every woven 3D pixel. The D3D11 DP consumes that alpha
	 * in its alpha gate; nothing here does — the woven output goes back to the
	 * runtime (weave engine) or to a present that treats alpha as alpha — so
	 * order 3 would only make the 3D transparent. Order 1 writes alpha 1.0, as
	 * a weave without compose does. Sticky per weaver: set once here. */
	const SrResult res = srWeaverSetComposeOrder(lnx->weaver, SR_COMPOSE_ORDER_2D_OVER);
	lnx->compose_ok = !SR_FAILED(res);
	U_LOG_W("leia_sr_sdk: SR weaver 2D compose %s (srWeaverSetComposeOrder(2D_OVER) = %s)",
	        lnx->compose_ok ? "ENABLED — the runtime's 2D over-layer is composited and lens-filtered in the weave"
	                        : "UNAVAILABLE — the runtime composites the 2D over-layer post-weave",
	        srResultToString(res));
	return lnx->compose_ok;
#else
	(void)lnx;
	return false;
#endif
}

#ifdef DXR_LEIA_LNX_HAVE_SR_COMPOSE
#ifdef DXR_LEIA_LNX_HAVE_SR_COMPOSE_STRENGTH
/*!
 * XR_DXR_weave v15 — the app's filter strength, sent only when it changes
 * (sticky per weaver in SR; a fresh weaver starts at the runtime default, so a
 * "default" request before anything was applied sends nothing).
 */
static void
sdk_apply_compose_strength(struct leiasr_lnx *lnx, float strength)
{
	const float want = (strength >= 0.0f && strength <= 1.0f) ? strength : SR_COMPOSE_FILTER_STRENGTH_DEFAULT;
	const bool is_default = want < 0.0f;
	if (!lnx->compose_strength_valid && is_default) {
		return;
	}
	if (lnx->compose_strength_valid && lnx->compose_strength_applied == want) {
		return;
	}
	const SrResult res = srWeaverSetComposeFilterStrength(lnx->weaver, want);
	/* Latched either way: a FUNCTION_UNSUPPORTED (SR runtime older than
	 * ST-5799) means its own default applies, which is correct — logged once
	 * per value change, never per frame. */
	lnx->compose_strength_applied = want;
	lnx->compose_strength_valid = true;
	if (SR_FAILED(res)) {
		U_LOG_W("leia_sr_sdk: srWeaverSetComposeFilterStrength(%.2f): %s — the SR runtime's default strength "
		        "applies",
		        (double)want, srResultToString(res));
	} else if (is_default) {
		U_LOG_W("leia_sr_sdk: SR weaver 2D compose: filter strength back to the SR runtime default (XR_DXR_weave "
		        "v15)");
	} else {
		U_LOG_W("leia_sr_sdk: SR weaver 2D compose: filter strength %.2f (XR_DXR_weave v15)", (double)want);
	}
}
#endif

/*!
 * Hand the weaver this weave's 2D layer. Called immediately before
 * srWeaverWeave, after every early return of leiasr_lnx_weave, so a layer the
 * SDK accepted is always consumed by the very next weave (it applies to that
 * weave only, and must not survive into a later one holding a dead view).
 */
static bool
sdk_set_compose_inputs(struct leiasr_lnx *lnx, const struct leiasr_lnx_weave_input *input)
{
#ifdef DXR_LEIA_LNX_HAVE_SR_COMPOSE_STRENGTH
	sdk_apply_compose_strength(lnx, input->compose_strength);
#endif
#ifdef DXR_LEIA_LNX_HAVE_SR_COMPOSE_UNCHANGED
	/* v14: per weave (SR clears it after each weave), so sent every frame. An
	 * SR runtime without it re-filters every frame, which is correct. */
	const SrResult ures =
	    srWeaverSetComposeLayerUnchanged(lnx->weaver, input->compose_unchanged ? SR_TRUE : SR_FALSE);
	if (SR_FAILED(ures)) {
		LOG_SR_ONCE("srWeaverSetComposeLayerUnchanged (the weaver re-filters the layer every frame)", ures);
	}
#endif
	const SrResult res = srWeaverSetComposeInputsVulkan(lnx->weaver, (SrVkImageView)input->compose_view,
	                                                    (SrVkFormat)input->compose_format, 0);
	if (SR_FAILED(res)) {
		LOG_SR_ONCE("srWeaverSetComposeInputsVulkan", res);
		sdk_compose_log_lost(lnx, srResultToString(res));
		return false;
	}
	if (!lnx->compose_announced) {
		lnx->compose_announced = true;
		U_LOG_W("leia_sr_sdk: first 2D over-layer composited in the weave (view format %d, %s)",
		        (int)input->compose_format,
		        debug_get_bool_option_sr_compose_inline()
		            ? "inside our render pass: SR's inline lens kernel (DXR_LEIA_SR_COMPOSE_INLINE=1)"
		            : "SR-owned output pass: prefilter passes + v14 reuse available");
	}
	return true;
}
#endif


/*
 *
 * Surface (a) — Vulkan weaver.
 *
 */

//! Count a weaver alive on the current context (see sr_ctx::live_weavers).
static void
sr_ctx_weaver_pin(void)
{
	pthread_mutex_lock(&g_ctx_lock);
	g_ctx.live_weavers++;
	pthread_mutex_unlock(&g_ctx_lock);
}

static void
sr_ctx_weaver_unpin(void)
{
	pthread_mutex_lock(&g_ctx_lock);
	if (g_ctx.live_weavers > 0) {
		g_ctx.live_weavers--;
	}
	pthread_mutex_unlock(&g_ctx_lock);
}

enum leiasr_lnx_result
leiasr_lnx_create(const struct leiasr_lnx_create_info *info, struct leiasr_lnx **out_lnx)
{
	if (info == NULL || out_lnx == NULL) {
		return LEIASR_LNX_ERROR_FAILED;
	}

	enum leiasr_lnx_result res = sr_ctx_ensure(info->retry_budget_s);
	if (res != LEIASR_LNX_SUCCESS) {
		return res;
	}

	/* Pin the context for the weaver's lifetime: sr_ctx_ensure only replaces
	 * an invalidated context while no weaver is alive on it. Taken before the
	 * weaver exists so a concurrent replacement cannot slip in between. */
	sr_ctx_weaver_pin();

	SrRuntimeCapabilities caps = SrRuntimeCapabilities();
	if (SR_FAILED(srGetRuntimeCapabilities(g_ctx.instance, &caps)) ||
	    (caps.weaverBackends & SR_WEAVER_BACKEND_VULKAN_BIT) == 0) {
		U_LOG_W("leia_sr_sdk: srSDK runtime reports no Vulkan weaver backend (weaverBackends=0x%llx)",
		        (unsigned long long)caps.weaverBackends);
		sr_ctx_weaver_unpin();
		return LEIASR_LNX_ERROR_FAILED;
	}

	struct leiasr_lnx *lnx = calloc(1, sizeof(*lnx));
	if (lnx == NULL) {
		sr_ctx_weaver_unpin();
		return LEIASR_LNX_ERROR_FAILED;
	}
	lnx->info = *info;
	atomic_init(&lnx->loss_mode_wanted, 0u);
	atomic_init(&lnx->tstats.ea_min_us, INT64_MAX);
	atomic_init(&lnx->tstats.ea_max_us, INT64_MIN);
	lnx->loss_mode_lock_init = pthread_mutex_init(&lnx->loss_mode_lock, NULL) == 0;

	if (info->x11_connection != NULL) {
		U_LOG_I("leia_sr_sdk: x11_connection has no srSDK 1.0.0 counterpart — ignored "
		        "(the SDK opens its own X connection)");
	}

	/* Multi-screen M4: what to chain — weaver routing (EXTERNAL) and display
	 * binding — decided against what the INSTALLED SR runtime honours. */
	pthread_mutex_lock(&g_ctx_lock);
	const struct leia_lnx_sr_multi_caps mcaps = sdk_multi_caps_locked();
	pthread_mutex_unlock(&g_ctx_lock);
	struct leia_lnx_sr_weaver_plan plan =
	    leia_lnx_sr_plan_weaver(&mcaps, debug_get_bool_option_sr_external_routing(), info->sr_display_id);
	const bool binding_attempted = plan.bind_display;

	SrResult sres = SR_SUCCESS;
	for (;;) {
		/* srSDK takes no queue-family index — the command pool implies it.
		 *
		 * window = 0, ALWAYS (multi-screen M4, ADR-033). The runtime supplies
		 * the phase origin every frame (set_present_origin ->
		 * srWeaverSetPresentOrigin), which is all the Linux SDK ever used a
		 * window for (its getScreenRect is (0,0)); and an X11 id makes the
		 * SDK refuse a resampled panel, which forces 2D under a fractionally
		 * scaled XWayland desktop. A weaver CONSTRUCTED windowless always
		 * weaves (WeaverBaseImpl.ipp, runbook §3). info->x11_window is
		 * deliberately not forwarded. */
		SrWeaverCreateInfoVulkan wci =
		    SrWeaverCreateInfoVulkan(.device = (SrVkDevice)info->device,
		                             .physicalDevice = (SrVkPhysicalDevice)info->physical_device,
		                             .graphicsQueue = (SrVkQueue)info->graphics_queue,
		                             .commandPool = (SrVkCommandPool)info->command_pool, .window = 0);
#ifdef DXR_LEIA_LNX_HAVE_SR_ROUTING
		struct leia_lnx_sr_weaver_chain chain;
		wci.pNext = leia_lnx_sr_build_weaver_chain(&plan, &chain, wci.pNext);
#endif
		sres = srCreateWeaverVulkan(g_ctx.instance, &wci, &lnx->weaver);
		if (SR_SUCCEEDED(sres)) {
			break;
		}
		struct leia_lnx_sr_weaver_plan next;
		if (!leia_lnx_sr_plan_weaver_fallback(&plan, &next)) {
			break;
		}
		/* One INFO per fallback step: a refused binding (EDID-only display =
		 * SR_ERROR_DEVICE_NOT_AVAILABLE, unknown id = SR_ERROR_DISPLAY_NOT_FOUND)
		 * falls back to the active display, then a refused routing to the
		 * SDK-routed weaver — both are exactly the pre-M4 weaver. */
		U_LOG_I("leia_sr_sdk: srCreateWeaverVulkan with %s%s refused (%s) — retrying without %s",
		        plan.routing_external ? "EXTERNAL routing" : "",
		        plan.bind_display ? (plan.routing_external ? " + display binding" : "display binding") : "",
		        srResultToString(sres), plan.bind_display ? "the display binding" : "EXTERNAL routing");
		plan = next;
	}
	if (SR_FAILED(sres)) {
		U_LOG_W("leia_sr_sdk: srCreateWeaverVulkan failed: %s", srResultToString(sres));
		free(lnx);
		sr_ctx_weaver_unpin();
		return LEIASR_LNX_ERROR_FAILED;
	}
	/* The first weaver pulls in the weaver's statics (and adds its tracker
	 * sense to the context, which srDestroyInstance deletes): re-arm the
	 * exit hook after them (leia_sr_exit_linux.h). */
	pthread_mutex_lock(&g_ctx_lock);
	sr_ctx_arm_exit_hook_locked(LEIA_SR_EXIT_SITE_WEAVER);
	pthread_mutex_unlock(&g_ctx_lock);
	lnx->external_routed = plan.routing_external;
	lnx->display_bound = plan.bind_display;
	lnx->display_binding_refused = binding_attempted && !plan.bind_display;
	if (info->x11_window != NULL) {
		static bool window_logged;
		if (!window_logged) {
			U_LOG_I(
			    "leia_sr_sdk: X11 window 0x%lx not forwarded — the weaver is windowless (phase from "
			    "set_present_origin)",
			    (unsigned long)(uintptr_t)info->x11_window);
			window_logged = true;
		}
	}
	if (lnx->external_routed) {
		/* An EXTERNAL weaver never votes the lens: it is ours to turn on
		 * (and to release when the last one goes — leiasr_lnx_destroy). */
		pthread_mutex_lock(&g_ctx_lock);
		const enum leia_lens_action la = leia_lens_owner_on_external_weaver_created(&g_lens_owner);
		if (la != LEIA_LENS_ACTION_NONE) {
			if (g_ctx.lens != NULL) {
				(void)sr_ctx_send_lens_locked(
				    la, "EXTERNAL-routed weaver created — it never votes the lens");
			} else {
				U_LOG_W(
				    "leia_sr_sdk: EXTERNAL-routed weaver but no lens handle — the lens cannot be "
				    "turned on (panel stays 2D)");
			}
		}
		pthread_mutex_unlock(&g_ctx_lock);
	}

	VkFormat rp_format = info->target_format != VK_FORMAT_UNDEFINED ? info->target_format
	                                                                : VK_FORMAT_B8G8R8A8_UNORM;
	if (sdk_create_render_pass(lnx, rp_format) != VK_SUCCESS) {
		U_LOG_W("leia_sr_sdk: render pass creation failed (format %d)", rp_format);
		srDestroyWeaver(lnx->weaver);
		free(lnx);
		sr_ctx_weaver_unpin();
		return LEIASR_LNX_ERROR_FAILED;
	}

	/* Gamma / ADR-021: the target-side half of the conversion pair — the only
	 * half we can see locally, and fixed for the weaver's lifetime because the
	 * render-pass format is. The atlas-side half arrives later, declared by the
	 * runtime through leiasr_lnx_set_atlas_linear(); `lnx` is calloc'd, so we
	 * start on the ADR-021 default (ENCODED) = exactly the #247 behaviour, which
	 * is also where a runtime that never declares anything stays. The derivation,
	 * the truth table and the DXR_LEIA_SRGB kill switch all live in
	 * sdk_apply_srgb_conversion() — read that comment, not this one. */
	lnx->hw_encodes = sdk_format_is_srgb(rp_format);
	sdk_apply_srgb_conversion(lnx);

	U_LOG_I(
	    "leia_sr_sdk: Vulkan weaver created (window=0x0 = windowless, routing %s, display %s0x%016llx, "
	    "target format %d%s, atlas encoding awaiting the runtime's declaration (ADR-021 default ENCODED), "
	    "weave sRGB read=%u write=%u)",
	    lnx->external_routed ? "EXTERNAL" : "SDK", lnx->display_bound ? "bound to " : "active (unbound), wanted ",
	    (unsigned long long)info->sr_display_id, rp_format,
	    lnx->hw_encodes ? " = *_SRGB, HW encodes on store" : " = *_UNORM, stores verbatim",
	    (unsigned)lnx->srgb_read, (unsigned)lnx->srgb_write);
	*out_lnx = lnx;
	return LEIASR_LNX_SUCCESS;
}

void
leiasr_lnx_destroy(struct leiasr_lnx *lnx)
{
	if (lnx == NULL) {
		return;
	}
	/* Weaver-scoped teardown only (R-W10): the process-lifetime SR context
	 * stays up (see file header) and is torn down at .so unload. */
	if (lnx->weaver != NULL) {
		srDestroyWeaver(lnx->weaver);
	}
	/* The instance loses its lens vote, whatever it was; the lens follows the
	 * remaining votes (leia_lens_owner_linux.h, "the vote table"). With no
	 * vote left this makes no call; the EXTERNAL release below still runs. */
	pthread_mutex_lock(&g_ctx_lock);
	{
		const enum leia_lens_action va = leia_lens_owner_on_voter_gone(&g_lens_owner, lnx);
		if (va != LEIA_LENS_ACTION_NONE) {
			if (g_ctx.lens != NULL &&
			    sr_ctx_send_lens_locked(va, "a display processor closed — the remaining votes decide")) {
				U_LOG_W("leia_sr_sdk: lens %s — DP %p closed, the remaining display processors' votes decide",
				        va == LEIA_LENS_ACTION_ENABLE ? "ON" : "OFF", (void *)lnx);
			}
		}
	}
	pthread_mutex_unlock(&g_ctx_lock);
	if (lnx->external_routed) {
		/* Last EXTERNAL weaver gone with the lens on because of us: release it.
		 * SRService keeps the lens ON while ANY client holds an ENABLE, and
		 * this SR context outlives the session (runbook §4, "Co-existing"). */
		pthread_mutex_lock(&g_ctx_lock);
		if (leia_lens_owner_on_external_weaver_destroyed(&g_lens_owner) == LEIA_LENS_ACTION_DISABLE) {
			const SrResult lr = g_ctx.lens != NULL ? srLensDisable(g_ctx.lens) : SR_ERROR_HANDLE_INVALID;
			if (SR_SUCCEEDED(lr)) {
				U_LOG_W("leia_sr_sdk: lens OFF — the last EXTERNAL-routed weaver is gone");
			} else {
				LOG_SR_ONCE("srLensDisable (EXTERNAL weaver release)", lr);
			}
			/* Recorded EVEN WHEN THE CALL FAILED (review 4): the usual failure
			 * is a context SRService invalidated (restart), whose lens handle
			 * is dead. Leaving last_sent = 3D would make the next context
			 * re-apply ENABLE (leia_lens_owner_on_new_context) with no weaver
			 * alive, and the lens would stay on over the 2D desktop. A dead
			 * context's preference died with its connection anyway. */
			leia_lens_owner_commit_release(&g_lens_owner);
		}
		pthread_mutex_unlock(&g_ctx_lock);
	}
	sdk_fb_cache_flush(lnx);
	sdk_flip_cache_flush(lnx);
	if (lnx->render_pass != VK_NULL_HANDLE) {
		vkDestroyRenderPass(lnx->info.device, lnx->render_pass, NULL);
	}
	if (lnx->loss_mode_lock_init) {
		pthread_mutex_destroy(&lnx->loss_mode_lock);
	}
	free(lnx);
	sr_ctx_weaver_unpin();
}

void
leiasr_lnx_weave(struct leiasr_lnx *lnx,
                 VkCommandBuffer cmd_buffer,
                 const struct leiasr_lnx_weave_input *input,
                 const struct leiasr_lnx_weave_output *output,
                 VkRect2D viewport,
                 struct leiasr_lnx_phase_origin phase_origin)
{
	if (lnx == NULL || cmd_buffer == VK_NULL_HANDLE || input == NULL || output == NULL ||
	    input->atlas_view == VK_NULL_HANDLE || output->image == VK_NULL_HANDLE) {
		U_LOG_W("leia_sr_sdk: weave called without weavable input/output — skipping");
		return;
	}

	/* srSDK 1.0.0 carries no tile grid — 2×1 SBS only (contract §8 R-W4). */
	if (input->tile_columns != 2 || input->tile_rows != 1) {
		static bool logged;
		if (!logged) {
			U_LOG_W("leia_sr_sdk: %ux%u grid unsupported by srSDK 1.0.0 (2x1 only) — "
			        "passthrough blit fallback",
			        input->tile_columns, input->tile_rows);
			logged = true;
		}
		if (input->compose_view != VK_NULL_HANDLE) {
			sdk_compose_log_lost(lnx, "non-2x1 grid: passthrough blit, no weave");
		}
		sdk_passthrough_blit(cmd_buffer, input, output, viewport);
		return;
	}

	/* srSDK 1.0.0 has no input-flip toggle and its Linux VK weaver samples the
	 * SBS input with the opposite V convention from the Windows SR VK weaver
	 * (which consumes the runtime's top-down atlas directly — see
	 * drv_leia/leia_display_processor.cpp). So when the compositor asks for a
	 * flip, blit the atlas vertically mirrored into a backend-owned
	 * intermediate and weave from THAT. On any allocation failure, weave
	 * unflipped (upside-down beats a dropped frame). */
	VkImageView weave_view = input->atlas_view;
	if (input->y_flip) {
		const uint32_t atlas_w = input->view_width * input->tile_columns;
		const uint32_t atlas_h = input->view_height * input->tile_rows;
		VkImageView fv = sdk_flip_get_view(lnx, atlas_w, atlas_h, input->view_format);
		if (fv != VK_NULL_HANDLE) {
			sdk_record_flip_blit(lnx, cmd_buffer, input, atlas_w, atlas_h);
			weave_view = fv;
		} else {
			static bool logged;
			if (!logged) {
				U_LOG_W("leia_sr_sdk: y_flip intermediate unavailable — weaving unflipped");
				logged = true;
			}
		}
	}

	/* Apply a pending atlas-encoding declaration (ADR-021 / runtime#1484)
	 * before the weave is recorded — here, on the render thread, rather than
	 * wherever the runtime happened to call the DP slot from. Dirty only when
	 * the declaration actually changed, so this is not a per-frame SDK call. */
	/* The view the weaver samples is the runtime's: an *_SRGB view would decode
	 * in the sampler, so the shader must not decode it a second time. */
	const bool input_decodes = sdk_format_is_srgb((VkFormat)input->view_format);
	if (input_decodes != lnx->input_decodes) {
		lnx->input_decodes = input_decodes;
		lnx->srgb_dirty = true;
	}
	if (lnx->srgb_dirty) {
		sdk_apply_srgb_conversion(lnx);
	}

	SrResult res = srWeaverSetCommandBufferVulkan(lnx->weaver, (SrVkCommandBuffer)cmd_buffer);
	if (SR_FAILED(res)) {
		LOG_SR_ONCE("srWeaverSetCommandBufferVulkan", res);
		return;
	}

	/* PER-VIEW dims — vendor-confirmed contract (LeiaSR#53: "single view,
	 * not SBS"). Unread by the 1.0.0 implementation (verified in
	 * vkweaver.cpp), so contract hygiene for future SDKs. */
	const int32_t in_w = (int32_t)input->view_width;
	const int32_t in_h = (int32_t)input->view_height;
	res = srWeaverSetInputTextureVulkan(lnx->weaver, (SrVkImageView)weave_view, in_w, in_h,
	                                    (SrVkFormat)input->view_format);
	if (SR_FAILED(res)) {
		LOG_SR_ONCE("srWeaverSetInputTextureVulkan", res);
		return;
	}

	/* 2D under the lens: a layer for this weave (the DP hands one only after
	 * leiasr_lnx_compose_available said yes). SR filters it for the lens in
	 * prefilter render passes of its own, which it can record only BEFORE the
	 * output pass — i.e. only when it begins that pass itself. So a composing
	 * weave hands the SDK a framebuffer, always OUR cached one: it is built
	 * against our render pass, the same shape as SR's RenderPassCache pass
	 * (one colour attachment, LOAD, COLOR_ATTACHMENT in/out, 0 dependencies),
	 * hence compatible by construction — the caller's framebuffer may come
	 * from a pass with dependencies (#280). Without a framebuffer, or with
	 * DXR_LEIA_SR_COMPOSE_INLINE=1, the weave stays inside our pass and SR uses
	 * its inline kernel (same lens box, no prefilter cache). */
	bool composing = false;
	VkFramebuffer compose_fb = VK_NULL_HANDLE;
	if (input->compose_view != VK_NULL_HANDLE) {
		if (lnx->compose_ok) {
			composing = true;
			if (!debug_get_bool_option_sr_compose_inline()) {
				compose_fb = sdk_fb_cache_get(lnx, output);
			}
		} else {
			sdk_compose_log_lost(lnx, "SR compose unavailable on this weaver");
		}
	}

	const bool fb_to_sdk = debug_get_bool_option_sr_fb_sdk() || compose_fb != VK_NULL_HANDLE;

	/* Outside any render pass, before either path begins one (#280). */
	sdk_weave_target_barrier(cmd_buffer, output->image);

	if (fb_to_sdk) {
		/* Hand the framebuffer to the SDK and let it begin its own render
		 * pass: a composing weave (above), or the DXR_LEIA_SR_FB_SDK escape
		 * hatch (framebuffer must be compatible with the SDK's internal pass
		 * — the assumption under test). */
		VkFramebuffer fb = compose_fb != VK_NULL_HANDLE              ? compose_fb
		                   : output->framebuffer != VK_NULL_HANDLE ? output->framebuffer
		                                                           : sdk_fb_cache_get(lnx, output);
		res = srWeaverSetOutputFrameBufferVulkan(lnx->weaver, (SrVkFramebuffer)fb, (int32_t)output->width,
		                                         (int32_t)output->height, (SrVkFormat)output->format);
		if (SR_FAILED(res)) {
			LOG_SR_ONCE("srWeaverSetOutputFrameBufferVulkan(fb)", res);
			return;
		}
	} else {
		/* Default: begin OUR render pass (loadOp LOAD, layouts under
		 * plug-in control) and use the SDK's documented "framebuffer = 0,
		 * render pass already started" mode. */
		VkFramebuffer fb = output->framebuffer != VK_NULL_HANDLE ? output->framebuffer
		                                                         : sdk_fb_cache_get(lnx, output);
		if (fb == VK_NULL_HANDLE) {
			U_LOG_W("leia_sr_sdk: no framebuffer for weave target — skipping frame");
			return;
		}
		VkRect2D area = {.offset = {0, 0}, .extent = {output->width, output->height}};
		if (output->confine_to_viewport) {
			/* Segment DP (multi-screen M4): touch only our canvas — a
			 * sibling DP may already have woven the rest of the target.
			 * The DP clamped the viewport to the target. */
			area = viewport;
		}
		VkRenderPassBeginInfo begin = {
		    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
		    .renderPass = lnx->render_pass,
		    .framebuffer = fb,
		    .renderArea = area,
		};
		vkCmdBeginRenderPass(cmd_buffer, &begin, VK_SUBPASS_CONTENTS_INLINE);

		res = srWeaverSetOutputFrameBufferVulkan(lnx->weaver, 0, (int32_t)output->width,
		                                         (int32_t)output->height, (SrVkFormat)output->format);
		if (SR_FAILED(res)) {
			LOG_SR_ONCE("srWeaverSetOutputFrameBufferVulkan(0)", res);
			vkCmdEndRenderPass(cmd_buffer);
			return;
		}
	}

	const int32_t l = viewport.offset.x;
	const int32_t t = viewport.offset.y;
	const int32_t r = viewport.offset.x + (int32_t)viewport.extent.width;
	const int32_t b = viewport.offset.y + (int32_t)viewport.extent.height;
	srWeaverSetViewportVulkan(lnx->weaver, l, t, r, b);
	srWeaverSetScissorRectVulkan(lnx->weaver, l, t, r, b);

	/* Windowed weaving (runtime#757 / LeiaSR#85): anchor the interlacing phase to
	 * the app WINDOW's panel-relative origin. The SDK combines it with the
	 * viewport above (phase = presentOrigin + viewportOffset), so we pass the
	 * window term only — the DP already put the canvas offset in the viewport.
	 * (0,0) = display-scoped, exactly the pre-#85 windowless behavior. A runtime
	 * predating this slot returns SR_ERROR_FUNCTION_UNSUPPORTED → we log once and
	 * weave display-scoped. */
	res = srWeaverSetPresentOrigin(lnx->weaver, phase_origin.x, phase_origin.y);
	if (SR_FAILED(res)) {
		LOG_SR_ONCE("srWeaverSetPresentOrigin", res);
	}

#ifdef DXR_LEIA_LNX_HAVE_SR_COMPOSE
	/* Last thing before the weave, after every early return above: the layer
	 * applies to the NEXT srWeaverWeave only and must never be left pending. */
	if (composing) {
		(void)sdk_set_compose_inputs(lnx, input);
	}
#else
	(void)composing;
#endif

	res = srWeaverWeave(lnx->weaver);
	if (SR_FAILED(res)) {
		LOG_SR_ONCE("srWeaverWeave", res);
	}
	/* The target resolves to a horizon INSIDE srWeaverWeave: read it back now. */
	sdk_log_target_acceptance(lnx);
	sdk_panel_timing_poll(lnx);

	if (!fb_to_sdk) {
		vkCmdEndRenderPass(cmd_buffer);
	}
}

bool
leiasr_lnx_display_binding_refused(struct leiasr_lnx *lnx)
{
	return lnx != NULL && lnx->display_binding_refused;
}

VkRenderPass
leiasr_lnx_get_render_pass(struct leiasr_lnx *lnx)
{
	return lnx != NULL ? lnx->render_pass : VK_NULL_HANDLE;
}

void
leiasr_lnx_output_invalidated(struct leiasr_lnx *lnx)
{
	if (lnx == NULL) {
		return;
	}
	/* Device idle guaranteed by the caller. No SDK-side invalidation call
	 * exists (contract §8 R-W8) — we re-bind every Set* per frame and flush
	 * only our own view/fb cache. */
	sdk_fb_cache_flush(lnx);
	sdk_flip_cache_flush(lnx);
}

void
leiasr_lnx_set_latency_us(struct leiasr_lnx *lnx, uint64_t latency_us)
{
	if (lnx == NULL || lnx->weaver == NULL) {
		return;
	}
	SrResult res = srWeaverSetLatency(lnx->weaver, latency_us);
	if (SR_FAILED(res)) {
		LOG_SR_ONCE("srWeaverSetLatency", res);
	}
}

/*
 *
 * Absolute weave target (srWeaverSetTargetTime) and the app's eyes at their
 * display time (srWeaverPredictEyePositionsAt). The policy is the Windows
 * arms' (leia_sr.cpp w_target_time_available / w_push_target_time /
 * leiasr_predict_eye_positions_at, leia_sr_v2_common.cpp), the arithmetic is
 * leia_weave_target_linux.h, and the TARGET_TIME rules are shared
 * (drv_leia/leia_sr_target_time_setting.c). Without a target the SR weaver
 * keeps its own default horizon, as it always has on Linux: nothing here
 * calls srWeaverSetLatency.
 *
 */

/*!
 * The TARGET_TIME value in effect now: `DXR_LEIA_SR_TARGET_TIME`, else the
 * setting through the host (`DXR_DP_LEIA_SR_TARGET_TIME`, the per-user store,
 * the registration's settings), else `auto`. Read once per weaver, so a
 * changed setting applies to the next weaver. An unknown value is skipped
 * with one WARN per process.
 */
static enum leia_target_time
sdk_target_time_mode(enum leia_target_time_source *out_src)
{
	const char *legacy = getenv(LEIA_TARGET_TIME_LEGACY_ENV);
	char setting[64];
	const bool have_setting = leia_plugin_read_setting(LEIA_TARGET_TIME_KEY, setting, sizeof(setting));
	bool bad_legacy = false;
	bool bad_setting = false;
	const enum leia_target_time mode =
	    leia_target_time_choose(legacy, have_setting ? setting : NULL, out_src, &bad_legacy, &bad_setting);

	static atomic_bool warned_legacy = false;
	static atomic_bool warned_setting = false;
	if (bad_legacy && !atomic_exchange(&warned_legacy, true)) {
		U_LOG_W("leia_sr_sdk: %s='%s' is not one of auto|on|off|1|0|true|false|yes|no - ignored",
		        LEIA_TARGET_TIME_LEGACY_ENV, legacy);
	}
	if (bad_setting && !atomic_exchange(&warned_setting, true)) {
		U_LOG_W("leia_sr_sdk: setting %s='%s' is not one of auto|on|off|1|0|true|false|yes|no - ignored",
		        LEIA_TARGET_TIME_KEY, setting);
	}
	return mode;
}

#ifdef DXR_LEIA_LNX_HAVE_SR_TARGET_TIME
static uint64_t
sdk_monotonic_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/*!
 * Is srGetTimeUs CLOCK_MONOTONIC? srGetTimeUs is read between two
 * CLOCK_MONOTONIC reads and compared with their middle; more than
 * LEIA_LNX_CLOCK_GATE_MAX_US apart refuses. Runs BEFORE any target-time or
 * eyes-at call: if the clock is not the clock, neither is ever made.
 * @p what names the feature in the log; @p out_why the refusal.
 */
static bool
sdk_clock_gate(const char *what, const char **out_why)
{
	uint64_t sr_us = 0;
	const uint64_t before = sdk_monotonic_ns();
	const SrResult r = srGetTimeUs(g_ctx.instance, &sr_us);
	const uint64_t after = sdk_monotonic_ns();
	if (r == SR_ERROR_FUNCTION_UNSUPPORTED) {
		*out_why = "this SR runtime has no srGetTimeUs on Linux (SR_ERROR_FUNCTION_UNSUPPORTED)";
		return false;
	}
	if (SR_FAILED(r)) {
		U_LOG_W("leia_sr_sdk: %s: srGetTimeUs failed: %s", what, srResultToString(r));
		*out_why = "srGetTimeUs failed";
		return false;
	}
	const uint64_t ours_us = (before + (after - before) / 2) / 1000ull;
	const int64_t delta_us = (int64_t)sr_us - (int64_t)ours_us;
	if (!leia_lnx_clock_gate_ok(delta_us)) {
		U_LOG_W("leia_sr_sdk: %s: srGetTimeUs is NOT CLOCK_MONOTONIC - sr %llu us vs ours %llu us, delta %+lld us "
		        "(more than %d us)",
		        what, (unsigned long long)sr_us, (unsigned long long)ours_us, (long long)delta_us,
		        LEIA_LNX_CLOCK_GATE_MAX_US);
		*out_why = "clock gate refused (srGetTimeUs is not CLOCK_MONOTONIC)";
		return false;
	}
	U_LOG_W("leia_sr_sdk: %s: clock gate OK - srGetTimeUs %llu us vs CLOCK_MONOTONIC %llu us, delta %+lld us", what,
	        (unsigned long long)sr_us, (unsigned long long)ours_us, (long long)delta_us);
	return true;
}

/*! CLOCK_MONOTONIC and srGetTimeUs, read back to back, for leia_lnx_mono_to_sr_us. */
static SrResult
sdk_clocks_now(uint64_t *out_mono_ns, uint64_t *out_sr_us)
{
	*out_mono_ns = sdk_monotonic_ns();
	return srGetTimeUs(g_ctx.instance, out_sr_us);
}
#endif // DXR_LEIA_LNX_HAVE_SR_TARGET_TIME

bool
leiasr_lnx_weave_target_engage(struct leiasr_lnx *lnx)
{
	if (lnx == NULL || lnx->weaver == NULL) {
		return false;
	}
	if (lnx->target_state != 0) {
		return lnx->target_state == 1;
	}
	lnx->target_state = 2;

	enum leia_target_time_source src = LEIA_TARGET_TIME_SRC_DEFAULT;
	const enum leia_target_time mode = sdk_target_time_mode(&src);

	bool built_target_time = false;
	bool built_panel_timing = false;
	bool reports_panel_timing = false;
	const char *panel_timing_result = "not asked";
#ifdef DXR_LEIA_LNX_HAVE_SR_TARGET_TIME
	built_target_time = true;
#endif
#ifdef DXR_LEIA_LNX_HAVE_SR_PANEL_TIMING
	built_panel_timing = true;
	if (mode == LEIA_TARGET_TIME_AUTO) {
		SrPanelTiming pt;
		memset(&pt, 0, sizeof(pt));
		pt.sType = SR_TYPE_PANEL_TIMING;
		const SrResult r = srWeaverGetPanelTiming(lnx->weaver, &pt);
		reports_panel_timing = SR_SUCCEEDED(r);
		panel_timing_result = srResultToString(r);
	}
#endif
	(void)panel_timing_result;

	const enum leia_lnx_target_decision d =
	    leia_lnx_target_decide(mode, built_target_time, built_panel_timing, reports_panel_timing);
	const char *why = "?";
	char why_buf[160];
	switch (d) {
	case LEIA_LNX_TARGET_TRY:
		why = mode == LEIA_TARGET_TIME_ON ? "forced on" : "the SR runtime reports panel timing";
		break;
	case LEIA_LNX_TARGET_OFF: why = "forced off"; break;
	case LEIA_LNX_TARGET_NOT_BUILT:
		why = "this plug-in was built against an SR SDK without srWeaverSetTargetTime/srGetTimeUs";
		break;
	case LEIA_LNX_TARGET_AUTO_NOT_BUILT:
		why = "this plug-in was built against an SR SDK without srWeaverGetPanelTiming";
		break;
	case LEIA_LNX_TARGET_AUTO_NO:
		snprintf(why_buf, sizeof(why_buf), "the SR runtime does not report panel timing (%s)", panel_timing_result);
		why = why_buf;
		break;
	}

	bool engaged = false;
#ifdef DXR_LEIA_LNX_HAVE_SR_TARGET_TIME
	if (d == LEIA_LNX_TARGET_TRY && sdk_clock_gate("weave target time", &why)) {
		/* THE PROBE, and the only call that passes 0 -- safe because no real
		 * target has ever been set on this weaver. A REAL weaver: the loader
		 * null-checks the handle before the dispatch slot, so a null handle
		 * would probe nothing. */
		const SrResult r = srWeaverSetTargetTime(lnx->weaver, 0);
		if (r == SR_ERROR_FUNCTION_UNSUPPORTED) {
			why = "this SR runtime has no srWeaverSetTargetTime on Linux (SR_ERROR_FUNCTION_UNSUPPORTED)";
		} else if (r == SR_ERROR_FEATURE_NOT_SUPPORTED) {
			why = "this weaver backend has no target-time interface (SR_ERROR_FEATURE_NOT_SUPPORTED)";
		} else if (SR_FAILED(r)) {
			snprintf(why_buf, sizeof(why_buf), "probe failed: %s", srResultToString(r));
			why = why_buf;
		} else {
			engaged = true;
		}
	}
#endif
	lnx->target_state = engaged ? 1 : 2;
	U_LOG_W("leia_sr_sdk: weave target time: %s - %s (TARGET_TIME=%s from %s; %s or the setting %s overrides)",
	        engaged ? "ABSOLUTE TARGET, every weave sets its scan-out instant; never cleared"
	                : "not used, the SR weaver keeps its own horizon as before",
	        why, leia_target_time_name(mode), leia_target_time_source_name(src), LEIA_TARGET_TIME_LEGACY_ENV,
	        LEIA_TARGET_TIME_KEY);
	return engaged;
}

/*! DXR_LEIA_SR_TARGET_STATS=1: diagnostic summaries. Read once. */
static bool
sdk_target_stats_on(void)
{
	static atomic_int cached = -1;
	int v = atomic_load(&cached);
	if (v < 0) {
		const char *e = getenv("DXR_LEIA_SR_TARGET_STATS");
		v = (e != NULL && e[0] == '1') ? 1 : 0;
		atomic_store(&cached, v);
	}
	return v == 1;
}

static int
sdk_cmp_u32(const void *a, const void *b)
{
	const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
	return x < y ? -1 : (x > y ? 1 : 0);
}

#ifdef DXR_LEIA_LNX_HAVE_SR_TARGET_TIME
static void
sdk_target_stats_add(struct leiasr_lnx *lnx, uint64_t mono_now, uint64_t horizon_us, int64_t ahead_us)
{
	if (!sdk_target_stats_on()) {
		return;
	}
	if (lnx->tstats.win_start_ns == 0) {
		lnx->tstats.win_start_ns = mono_now;
	}
	if (lnx->tstats.n < 1024) {
		lnx->tstats.h_us[lnx->tstats.n] = (uint32_t)horizon_us;
		lnx->tstats.ahead_us[lnx->tstats.n] = (uint32_t)(ahead_us < 0 ? 0 : ahead_us);
		lnx->tstats.n++;
	}
	if (mono_now - lnx->tstats.win_start_ns < 5000000000ull || lnx->tstats.n == 0) {
		return;
	}
	const uint32_t n = lnx->tstats.n;
	qsort(lnx->tstats.h_us, n, sizeof(uint32_t), sdk_cmp_u32);
	qsort(lnx->tstats.ahead_us, n, sizeof(uint32_t), sdk_cmp_u32);
	const unsigned ea_n = atomic_exchange(&lnx->tstats.ea_n, 0);
	const unsigned ea_ok = atomic_exchange(&lnx->tstats.ea_ok, 0);
	const long long ea_sum = atomic_exchange(&lnx->tstats.ea_sum_us, 0);
	const long long ea_min = atomic_exchange(&lnx->tstats.ea_min_us, INT64_MAX);
	const long long ea_max = atomic_exchange(&lnx->tstats.ea_max_us, INT64_MIN);
	U_LOG_W("leia_sr_sdk: target stats: %u weaves - runtime horizon (before the clamp; 0 = fallback) ms min %.2f median "
	        "%.2f max %.2f; target ahead of srGetTimeUs ms min %.2f median %.2f max %.2f; eyes-at %u asks, %u "
	        "answered, ahead ms min %.2f mean %.2f max %.2f",
	        n, lnx->tstats.h_us[0] / 1000.0, lnx->tstats.h_us[n / 2] / 1000.0,
	        lnx->tstats.h_us[n - 1] / 1000.0, lnx->tstats.ahead_us[0] / 1000.0, lnx->tstats.ahead_us[n / 2] / 1000.0,
	        lnx->tstats.ahead_us[n - 1] / 1000.0, ea_n, ea_ok, ea_n ? ea_min / 1000.0 : 0.0,
	        ea_n ? (double)ea_sum / ea_n / 1000.0 : 0.0, ea_n ? ea_max / 1000.0 : 0.0);
	lnx->tstats.n = 0;
	lnx->tstats.win_start_ns = mono_now;
}
#endif

void
leiasr_lnx_set_weave_target(struct leiasr_lnx *lnx, uint64_t target_mono_ns, uint64_t horizon_us, uint64_t raw_horizon_us)
{
#ifdef DXR_LEIA_LNX_HAVE_SR_TARGET_TIME
	if (lnx == NULL || lnx->weaver == NULL || lnx->target_state != 1) {
		return;
	}
	/* Every weave, no deadband: a skipped target AGES rather than holds. On
	 * any failure the previous (sticky) target stands -- never a clear. */
	uint64_t mono_now = 0;
	uint64_t sr_now = 0;
	SrResult r = sdk_clocks_now(&mono_now, &sr_now);
	uint64_t target_us = 0;
	if (SR_SUCCEEDED(r)) {
		target_us = leia_lnx_target_clamp_us(leia_lnx_mono_to_sr_us(target_mono_ns, mono_now, sr_now), sr_now);
		if (target_us != 0) {
			r = srWeaverSetTargetTime(lnx->weaver, target_us);
		}
	}
	if (target_us == 0 || SR_FAILED(r)) {
		if (!lnx->target_failed_logged) {
			lnx->target_failed_logged = true;
			U_LOG_W("leia_sr_sdk: weave target time failed mid-run: %s - the previous target stands",
			        srResultToString(r));
		}
		return;
	}
	lnx->target_pending = true;
	lnx->target_pending_us = target_us;
	lnx->target_pending_h_us = horizon_us;
	sdk_target_stats_add(lnx, mono_now, raw_horizon_us, (int64_t)target_us - (int64_t)sr_now);
#else
	(void)lnx;
	(void)target_mono_ns;
	(void)horizon_us;
	(void)raw_horizon_us;
#endif
}

/*! After the weave: one line proving the SDK resolved our target (srWeaverGetLatency). */
static void
sdk_log_target_acceptance(struct leiasr_lnx *lnx)
{
	if (!lnx->target_pending) {
		return;
	}
	lnx->target_pending = false;
	if (lnx->target_logged) {
		return;
	}
	uint64_t resolved_us = 0;
	if (SR_FAILED(srWeaverGetLatency(lnx->weaver, &resolved_us))) {
		return; // next weave tries again
	}
	lnx->target_logged = true;
	U_LOG_W("leia_sr_sdk: weave target time LIVE - target %llu us, horizon asked %llu us, the weave resolved it to "
	        "%llu us (acceptance readback only; never fed back)",
	        (unsigned long long)lnx->target_pending_us, (unsigned long long)lnx->target_pending_h_us,
	        (unsigned long long)resolved_us);
}

#ifdef DXR_LEIA_LNX_HAVE_SR_PANEL_TIMING
static const char *
sdk_stamp_to_light_result_str(int32_t r)
{
	switch (r) {
	case SR_STAMP_TO_LIGHT_NOT_USED: return "NOT_USED";
	case SR_STAMP_TO_LIGHT_OTHER_CLOCK: return "OTHER_CLOCK";
	case SR_STAMP_TO_LIGHT_NO_MATCH: return "NO_MATCH";
	case SR_STAMP_TO_LIGHT_APPLIED: return "APPLIED";
	default: return "?";
	}
}
#endif

/*!
 * After a weave on an engaged weaver: what the SR runtime adds to our target
 * for the panel (SrPanelTiming.stampToLightAddedUs), logged at the first read
 * and on change, at most 8 lines per weaver; one line when there is nothing
 * to read. Polls on the first weave and then every 300th (the SDK calls the
 * getter cheap enough to poll, not meant for every frame). The C twin of the
 * Windows leia_sr_v2_panel_timing_poll.
 */
static void
sdk_panel_timing_poll(struct leiasr_lnx *lnx)
{
	struct sdk_panel_timing_log *st = &lnx->panel_timing;
	if (lnx->target_state != 1 || st->absent) {
		return;
	}
	const uint32_t n = st->weaves++;
	if (n % 300 != 0) {
		return;
	}
#ifdef DXR_LEIA_LNX_HAVE_SR_PANEL_TIMING
	SrPanelTiming pt;
	memset(&pt, 0, sizeof(pt));
	pt.sType = SR_TYPE_PANEL_TIMING;
	const SrResult r = srWeaverGetPanelTiming(lnx->weaver, &pt);
	if (SR_FAILED(r)) {
		st->absent = true;
		U_LOG_W("leia_sr_sdk: weave target time: the weaver reports no panel timing (%s) - it adds 0 us for the "
		        "panel as far as this plug-in can tell",
		        srResultToString(r));
		return;
	}
	const int32_t res = (int32_t)pt.stampToLightResult;
	const int64_t added = pt.stampToLightAddedUs;
	if (st->logged_any && res == st->last_result && added == st->last_added_us) {
		return;
	}
	if (st->lines >= 8) {
		if (st->lines == 8) {
			st->lines++;
			U_LOG_W("leia_sr_sdk: weave target time: stamp-to-light keeps changing - further changes on this "
			        "weaver are not logged");
		}
		return;
	}
	st->lines++;
	st->logged_any = true;
	st->last_result = res;
	st->last_added_us = added;
	if (res == SR_STAMP_TO_LIGHT_APPLIED) {
		U_LOG_W("leia_sr_sdk: weave target time: the weaver adds %+lld us stamp-to-light - %.2f Hz, scan-out %llu "
		        "us%s",
		        (long long)added, pt.refreshHz, (unsigned long long)pt.scanOutUs,
		        pt.scanOutStored ? "" : " (not stored)");
	} else {
		U_LOG_W("leia_sr_sdk: weave target time: the weaver adds 0 us stamp-to-light (%s; figure %s for %.2f Hz)",
		        sdk_stamp_to_light_result_str(res), pt.stampToLightStored ? "stored" : "not stored", pt.refreshHz);
	}
#else
	st->absent = true;
	U_LOG_W("leia_sr_sdk: weave target time: this plug-in was built against an SR SDK without "
	        "srWeaverGetPanelTiming - the stamp-to-light figure the weaver adds is not readable");
#endif
}

/*! DXR_LEIA_SR_PREDICT_AT=0 (the Windows switch) turns eyes-at off. Read once. */
static bool
sdk_eyes_at_disabled(void)
{
	static atomic_int cached = -1;
	int v = atomic_load(&cached);
	if (v < 0) {
		const char *e = getenv("DXR_LEIA_SR_PREDICT_AT");
		v = (e != NULL && e[0] == '0') ? 1 : 0;
		atomic_store(&cached, v);
	}
	return v == 1;
}

bool
leiasr_lnx_eyes_at_supported(struct leiasr_lnx *lnx)
{
	if (lnx == NULL || lnx->weaver == NULL) {
		return false;
	}
	const char *why = NULL;
	bool ok = false;
	if (sdk_eyes_at_disabled()) {
		why = "DXR_LEIA_SR_PREDICT_AT=0";
	} else {
#if defined(DXR_LEIA_LNX_HAVE_SR_PREDICT_AT) && defined(DXR_LEIA_LNX_HAVE_SR_TARGET_TIME)
		/* The time is handed over on srGetTimeUs' clock: refuse unless that
		 * is CLOCK_MONOTONIC (same gate as the weave's target). Then one ask
		 * for "now" on the real weaver: an SR runtime without the call answers
		 * SR_ERROR_FUNCTION_UNSUPPORTED, a backend without it
		 * SR_ERROR_FEATURE_NOT_SUPPORTED. Any other answer (no viewer yet, a
		 * reconnect) keeps the call; a later failure returns the ordinary pair. */
		if (sdk_clock_gate("eyes-at", &why)) {
			uint64_t mono_now = 0;
			uint64_t sr_now = 0;
			SrResult r = sdk_clocks_now(&mono_now, &sr_now);
			if (SR_SUCCEEDED(r)) {
				SrPoint3f l = {0}, rr = {0};
				r = srWeaverPredictEyePositionsAt(lnx->weaver, sr_now, &l, &rr);
			}
			if (r == SR_ERROR_FUNCTION_UNSUPPORTED) {
				why = "this SR runtime has no srWeaverPredictEyePositionsAt on Linux "
				      "(SR_ERROR_FUNCTION_UNSUPPORTED)";
			} else if (r == SR_ERROR_FEATURE_NOT_SUPPORTED) {
				why = "this weaver backend has no srWeaverPredictEyePositionsAt (SR_ERROR_FEATURE_NOT_SUPPORTED)";
			} else {
				ok = true;
				why = SR_SUCCEEDED(r) ? "first ask answered" : srResultToString(r);
			}
		}
#else
		why = "this plug-in was built against an SR SDK without srWeaverPredictEyePositionsAt/srGetTimeUs";
#endif
	}
	/* Once per process per answer: one DP per screen, all on one SR runtime. */
	static atomic_int logged = -1;
	if (atomic_exchange(&logged, ok ? 1 : 0) != (ok ? 1 : 0)) {
		if (ok) {
			U_LOG_W("leia_sr_sdk: eyes-at: srWeaverPredictEyePositionsAt in use (%s) - apps get eyes predicted "
			        "for the display time the runtime names",
			        why);
		} else {
			U_LOG_W("leia_sr_sdk: eyes-at: not used (%s) - apps get the weaver's own predicted eyes, as before",
			        why);
		}
	}
	return ok;
}

bool
leiasr_lnx_get_eyes_at(struct leiasr_lnx *lnx, int64_t target_mono_ns, struct leiasr_lnx_eye_pair_mm *out_pair)
{
#if defined(DXR_LEIA_LNX_HAVE_SR_PREDICT_AT) && defined(DXR_LEIA_LNX_HAVE_SR_TARGET_TIME)
	if (lnx == NULL || lnx->weaver == NULL || out_pair == NULL || target_mono_ns <= 0 ||
	    atomic_load(&lnx->eyes_at_state) == 2) {
		return false;
	}
	uint64_t mono_now = 0;
	uint64_t sr_now = 0;
	SrResult r = sdk_clocks_now(&mono_now, &sr_now);
	if (SR_FAILED(r)) {
		return false;
	}
	const uint64_t at_us = leia_lnx_mono_to_sr_us((uint64_t)target_mono_ns, mono_now, sr_now);
	if (at_us == 0) {
		return false;
	}
	if (sdk_target_stats_on()) {
		const long long ahead = ((long long)target_mono_ns - (long long)mono_now) / 1000;
		atomic_fetch_add(&lnx->tstats.ea_n, 1);
		atomic_fetch_add(&lnx->tstats.ea_sum_us, ahead);
		long long cur = atomic_load(&lnx->tstats.ea_min_us);
		while (ahead < cur && !atomic_compare_exchange_weak(&lnx->tstats.ea_min_us, &cur, ahead)) {
		}
		cur = atomic_load(&lnx->tstats.ea_max_us);
		while (ahead > cur && !atomic_compare_exchange_weak(&lnx->tstats.ea_max_us, &cur, ahead)) {
		}
	}
	SrPoint3f l = {0}, rr = {0};
	r = srWeaverPredictEyePositionsAt(lnx->weaver, at_us, &l, &rr);
	if (r == SR_ERROR_FUNCTION_UNSUPPORTED || r == SR_ERROR_FEATURE_NOT_SUPPORTED) {
		atomic_store(&lnx->eyes_at_state, 2);
		if (!atomic_exchange(&lnx->eyes_at_logged, true)) {
			U_LOG_W("leia_sr_sdk: eyes-at: srWeaverPredictEyePositionsAt stopped answering (%s) - apps get the "
			        "weaver's own predicted eyes from here",
			        srResultToString(r));
		}
		return false;
	}
	if (SR_FAILED(r) ||
	    (l.x == 0.0f && l.y == 0.0f && l.z == 0.0f && rr.x == 0.0f && rr.y == 0.0f && rr.z == 0.0f)) {
		return false;
	}
	out_pair->left_mm[0] = l.x;
	out_pair->left_mm[1] = l.y;
	out_pair->left_mm[2] = l.z;
	out_pair->right_mm[0] = rr.x;
	out_pair->right_mm[1] = rr.y;
	out_pair->right_mm[2] = rr.z;
	if (sdk_target_stats_on()) {
		atomic_fetch_add(&lnx->tstats.ea_ok, 1);
	}
	return true;
#else
	(void)lnx;
	(void)target_mono_ns;
	(void)out_pair;
	return false;
#endif
}

void
leiasr_lnx_set_atlas_linear(struct leiasr_lnx *lnx, bool atlas_linear)
{
	if (lnx == NULL || lnx->atlas_linear == atlas_linear) {
		return;
	}
	lnx->atlas_linear = atlas_linear;
	/* Store + mark dirty only; leiasr_lnx_weave() does the one SDK call.
	 * srWeaverSetShaderSRGBConversion has no documented thread-safety, and
	 * the weave is the one place we know we are on the compositor's render
	 * thread. Sticky either way — a declaration that repeats its value costs
	 * nothing (early-out above), so nothing here runs per frame. */
	lnx->srgb_dirty = true;
}


/*
 *
 * Drag phase-snap (runtime#1588) — srWeaverSnapToPhase.
 *
 * ONE SDK call, made unconditionally, with no capability probe in front of it.
 * That is the SDK's own design, not an omission: the loader trampoline
 * (sr_loader.c) writes *pX = targetX / *pY = targetY BEFORE anything can fail,
 * and only then null-checks the weaver and the dispatch slot — so a runtime
 * that predates the call returns SR_ERROR_FUNCTION_UNSUPPORTED with the target
 * already written back. Identity comes for free and there is nothing to probe.
 *
 * WHAT THE BUILD MUST GUARANTEE, and why no runtime guard could.  The loader
 * archive has to come from the SAME tree as the runtime it will talk to, and
 * only the build can establish that (SRSDK_ROOT). Hence: link the trampoline,
 * never reimplement the dispatch.
 *
 * Be precise about the reason, because the obvious one is not true today.
 * The two v2 lines do NOT currently disagree about slot meanings: measured
 * header-to-header, this Linux line's 74 slots are a byte-identical prefix of
 * the Windows release-candidate line's 90, with pfnWeaverSetPresentOrigin at
 * slot 74 and pfnWeaverSnapToPhase at slot 75 on both. So a hand-rolled
 * dispatch lookup against a same-line runtime would in fact work right now.
 *
 * The hazard is forward-looking, which is worse, not better: the RC line
 * already occupies fifteen slots past pfnWeaverSnapToPhase, so the next append
 * on THIS line collides with them unless the two are reconciled first. On the
 * day that happens, a hand-rolled index keeps compiling, keeps returning a
 * non-NULL pointer, and silently calls the wrong function — there is no length
 * change and no version bump for a probe to catch. The trampoline is immune
 * because the loader and the runtime move together. Verified with the vendor
 * 2026-09-20; an earlier note here claimed the lines had ALREADY diverged at
 * equal size, which the vendor has since retracted.
 */

bool
leiasr_lnx_snap_to_phase(struct leiasr_lnx *lnx,
                         int32_t origin_x,
                         int32_t origin_y,
                         int32_t target_x,
                         int32_t target_y,
                         int32_t *out_x,
                         int32_t *out_y)
{
	if (out_x == NULL || out_y == NULL) {
		return false;
	}
	*out_x = target_x; /* default on every path below: no-op snap */
	*out_y = target_y;

#ifdef DXR_LEIA_LNX_HAVE_SR_SNAP
	if (lnx == NULL || lnx->weaver == NULL) {
		return false;
	}

	int32_t sx = target_x;
	int32_t sy = target_y;
	const SrResult res = srWeaverSnapToPhase(lnx->weaver, origin_x, origin_y, target_x, target_y, &sx, &sy);

	if (res == SR_DECLINED) {
		/* "Could not snap yet" — typically no viewing distance before the
		 * first tracked frame. A real answer, not a failure, and reported
		 * distinctly on purpose: an unsnapped position returned as success
		 * is indistinguishable from a snap that had nothing to correct.
		 * INFO, not WARN: it is the expected state during warm-up. */
		static bool logged_declined;
		if (!logged_declined) {
			U_LOG_I("leia_sr_sdk: srWeaverSnapToPhase declined (no viewing distance yet) — using the "
			        "raw drag target until tracking settles");
			logged_declined = true;
		}
		return false;
	}

	if (res == SR_ERROR_FUNCTION_UNSUPPORTED) {
		/* The loaded SR runtime has no snap slot — i.e. it is older than the
		 * loader we linked against. On a bring-up box that almost always
		 * means SR_RUNTIME_PATH did not take and the installed runtime was
		 * discovered instead, so name the code: it is the difference between
		 * "this build cannot snap" and "this RUN picked the wrong runtime". */
		static bool logged_unsupported;
		if (!logged_unsupported) {
			U_LOG_W("leia_sr_sdk: srWeaverSnapToPhase reports %s — this SR runtime predates the call "
			        "(check SR_RUNTIME_PATH); window drags will not phase-snap",
			        sdk_sr_result_str(res));
			logged_unsupported = true;
		}
		return false;
	}

	if (res == SR_ERROR_FEATURE_NOT_SUPPORTED) {
		/* The weaver cannot report the display orientation, without which the
		 * snap cannot be correct — the runtime declines rather than guessing
		 * landscape. Distinct from FUNCTION_UNSUPPORTED: the call exists, the
		 * display does not support it. */
		static bool logged_feature;
		if (!logged_feature) {
			U_LOG_W("leia_sr_sdk: srWeaverSnapToPhase reports %s — the weaver cannot report the display "
			        "orientation; window drags will not phase-snap",
			        sdk_sr_result_str(res));
			logged_feature = true;
		}
		return false;
	}

	if (SR_FAILED(res)) {
		static bool logged_failed;
		if (!logged_failed) {
			U_LOG_W("leia_sr_sdk: srWeaverSnapToPhase failed: %s (%d)", sdk_sr_result_str(res), (int)res);
			logged_failed = true;
		}
		return false;
	}

	/* Log the FIRST success, once. Without it there is no way to tell "the
	 * snap ran and corrected the target" from "the snap was never called and
	 * the drag happened to look right" — the ambiguity that made the Windows
	 * investigation (LeiaInc/LeiaSR#163) expensive. The delta is included so
	 * a zero correction reads as a correction of zero, not as a no-op. */
	static bool logged_live;
	if (!logged_live) {
		U_LOG_W("leia_sr_sdk: srWeaverSnapToPhase LIVE — (%d,%d) -> (%d,%d), delta (%d,%d)", target_x, target_y,
		        sx, sy, sx - target_x, sy - target_y);
		logged_live = true;
	}

	*out_x = sx;
	*out_y = sy;
	return true;
#else
	/* Built against an SDK tree that does not declare (or cannot link)
	 * srWeaverSnapToPhase — only reachable with the explicit
	 * -DDXR_LEIA_LNX_ALLOW_NO_SNAP=ON opt-out (#271). The feature compiles out
	 * to identity, the same answer the trampoline gives on an older runtime.
	 * Not logged per call: the DP says it once at creation, via
	 * leiasr_lnx_has_sr_snap(). See drv_leia_linux/CMakeLists.txt. */
	(void)lnx;
	(void)origin_x;
	(void)origin_y;
	return false;
#endif
}

bool
leiasr_lnx_has_sr_snap(const char **out_reason)
{
#ifdef DXR_LEIA_LNX_HAVE_SR_SNAP
	(void)out_reason;
	return true;
#else
	if (out_reason != NULL) {
		/* Do NOT spell the SR function name here: the release check greps
		 * the .so's strings for it to prove the call is compiled in (#271). */
		*out_reason = "built against an SR SDK without the drag-snap call "
		              "(-DDXR_LEIA_LNX_ALLOW_NO_SNAP=ON; needs srWeaver SnapToPhase + SetPresentOrigin, "
		              "LeiaSR#85)";
	}
	return false;
#endif
}


/*
 *
 * Surface (b) — eye tracking.
 *
 */

//! Defined with the MANAGED/MANUAL setter below.
static bool
sdk_sync_loss_mode(struct leiasr_lnx *lnx);

bool
leiasr_lnx_get_predicted_eyes(struct leiasr_lnx *lnx,
                              struct leiasr_lnx_eye_pair_mm *out_pair,
                              bool *out_is_tracking,
                              int64_t *out_timestamp_ns)
{
	if (lnx == NULL || out_pair == NULL) {
		return false;
	}

	/* R-T1: the weaver's own predicted pair — the one the weave consumes —
	 * keeps app Kooima and interlacing in agreement. A MANAGED collapse
	 * animation is a legitimate pair and is passed through untouched;
	 * substitution happens only on hard failure or all-zeros (R-T2). */
	SrPoint3f l = {0}, r = {0};
	SrResult res = lnx->weaver != NULL ? srWeaverGetPredictedEyePositions(lnx->weaver, &l, &r)
	                                   : SR_ERROR_HANDLE_INVALID;

	bool plausible = SR_SUCCEEDED(res) &&
	                 !(l.x == 0.0f && l.y == 0.0f && l.z == 0.0f && r.x == 0.0f && r.y == 0.0f && r.z == 0.0f);
	if (plausible) {
		out_pair->left_mm[0] = l.x;
		out_pair->left_mm[1] = l.y;
		out_pair->left_mm[2] = l.z;
		out_pair->right_mm[0] = r.x;
		out_pair->right_mm[1] = r.y;
		out_pair->right_mm[2] = r.z;
		lnx->last_good_pair = *out_pair;
		lnx->have_last_good = true;
	} else if (lnx->have_last_good) {
		*out_pair = lnx->last_good_pair;
	} else {
		/* Nominal pair from the display's design-centre viewing position
		 * (or the seam's default 450 mm when even that is unavailable). */
		float nz_mm = 450.0f;
		pthread_mutex_lock(&g_ctx_lock);
		if (g_ctx.display_info_valid) {
			nz_mm = g_ctx.display_info.nominal_viewer_z_m * 1000.0f;
		}
		pthread_mutex_unlock(&g_ctx_lock);
		out_pair->left_mm[0] = -SDK_HALF_IPD_MM;
		out_pair->left_mm[1] = 0.0f;
		out_pair->left_mm[2] = nz_mm;
		out_pair->right_mm[0] = SDK_HALF_IPD_MM;
		out_pair->right_mm[1] = 0.0f;
		out_pair->right_mm[2] = nz_mm;
	}

	/* The weaver's own state is the signal in BOTH modes when the runtime can
	 * answer it — TRACKING only; LOST, OUT_OF_ZONE and RESTED are no viewer.
	 * - MANUAL (R-T5): nothing collapses the pair any more; LOST is the
	 *   tracker's debounced face loss (~3 camera frames).
	 * - MANAGED: LOST follows SR's face-lost delay (3 s, when the eyes start
	 *   easing to the 2D target), the same edge the Windows DPs report. The
	 *   event-latch + sample-freshness rule below cannot see a MANAGED loss:
	 *   SR keeps streaming eased eye samples through the fade, so "fresh"
	 *   never lapses and isTracking stayed true for a 10 s camera cover on
	 *   a DS1 (SR 1.39.0+3495). That rule remains the fallback for a runtime
	 *   without srWeaverGetTrackingState. */
	const bool manual = sdk_sync_loss_mode(lnx);
	(void)manual; /* applied to the weaver above; the state below is per mode */
#if defined(SR_WEAVER_TRACKING_POLICY_AVAILABLE)
	if (out_is_tracking != NULL && lnx->weaver != NULL) {
		SrTrackingState st = SR_TRACKING_STATE_LOST;
		const SrResult tr = srWeaverGetTrackingState(lnx->weaver, &st);
		if (SR_SUCCEEDED(tr)) {
			*out_is_tracking = st == SR_TRACKING_STATE_TRACKING && atomic_load(&g_ctx.device_ready) &&
			                   g_ctx.tracker != NULL;
			out_is_tracking = NULL; /* decided; skip the fallback rule below */
		}
	}
#endif
	if (out_is_tracking != NULL) {
		/* Event-latched (contract §8 R-T3): flips at raw USER_LOST, i.e.
		 * earlier than R-T4's grace-period preference — srSDK 1.0.0
		 * exposes no grace state. */
		/* The SDK announces a viewer only on a TRANSITION (USER_FOUND). A viewer
		 * already in front of the panel when this client connects is never
		 * announced, so the event latch alone reported "not tracking" for the
		 * whole session while real eye samples streamed in — measured on a DS1:
		 * valid, moving eye positions, zero USER_FOUND events. Anything gated on
		 * tracking (the eye-tracking state, apps that hold still until the
		 * tracker locks) then never engaged. So a fresh real sample also counts
		 * as tracking. USER_LOST still clears user_present immediately, and
		 * samples stop when the viewer leaves, so freshness lapses within
		 * kSampleFreshNs rather than latching on. */
		const int64_t kSampleFreshNs = 250 * 1000 * 1000; /* ~8 samples at 30 Hz */
		const int64_t last = atomic_load(&g_ctx.last_pair_mono_ns);
		const bool fresh = last != 0 && ((int64_t)os_monotonic_get_ns() - last) < kSampleFreshNs;
		*out_is_tracking = (atomic_load(&g_ctx.user_present) || fresh) && atomic_load(&g_ctx.device_ready) &&
		                   g_ctx.tracker != NULL;
	}
	if (out_timestamp_ns != NULL) {
		uint64_t t_us = atomic_load(&g_ctx.last_eye_time_us);
		/* SrEyePair.timeUs epoch is "unspecified" (contract §8 R-T3 ask);
		 * fall back to now when no sample has arrived. */
		*out_timestamp_ns = t_us != 0 ? (int64_t)t_us * 1000 : (int64_t)os_monotonic_get_ns();
	}
	return true;
}

bool
leiasr_lnx_tracking_loss_mode_available(void)
{
#ifdef SR_WEAVER_TRACKING_LOSS_MODE_AVAILABLE
	static atomic_int cached = -1; /* -1 = not probed yet */
	int v = atomic_load(&cached);
	if (v >= 0) {
		return v == 1;
	}
	if (sr_ctx_ensure(0.0) != LEIASR_LNX_SUCCESS) {
		return false; /* headless / no SR yet: ask again next time */
	}
	/* SR's probe: a NULL weaver after srCreateInstance. HANDLE_INVALID = the
	 * function exists; an older runtime answers FUNCTION_UNSUPPORTED. */
	const SrResult r = srWeaverSetTrackingLossMode(NULL, SR_TRACKING_LOSS_MODE_MANAGED);
	v = r == SR_ERROR_HANDLE_INVALID ? 1 : 0;
	atomic_store(&cached, v);
	U_LOG_W("leia_sr_sdk: weaver tracking-loss mode (MANUAL eye tracking): %s (probe %s)",
	        v == 1 ? "supported" : "not in this SR runtime", srResultToString(r));
	return v == 1;
#else
	return false;
#endif
}

/* Bring the current weaver to the wanted mode; returns whether it is MANUAL. */
static bool
sdk_sync_loss_mode(struct leiasr_lnx *lnx)
{
#ifdef SR_WEAVER_TRACKING_LOSS_MODE_AVAILABLE
	if (lnx->weaver == NULL || !lnx->loss_mode_lock_init) {
		return false;
	}
	const unsigned wanted = atomic_load(&lnx->loss_mode_wanted);
	pthread_mutex_lock(&lnx->loss_mode_lock);
	bool this_read_manual = lnx->loss_manual && lnx->loss_applied_weaver == lnx->weaver;
	if (lnx->loss_applied_weaver != lnx->weaver || lnx->loss_applied_wanted != wanted) {
		const bool was_manual = lnx->loss_applied_weaver == lnx->weaver && lnx->loss_manual;
		SrResult r = SR_SUCCESS; /* MANAGED on a weaver that never left it: no call */
		if (wanted == 1u || was_manual) {
			r = srWeaverSetTrackingLossMode(lnx->weaver, wanted == 1u ? SR_TRACKING_LOSS_MODE_MANUAL
			                                                          : SR_TRACKING_LOSS_MODE_MANAGED);
			U_LOG_W("leia_sr_sdk: weaver tracking-loss mode %s %s (%s)", wanted == 1u ? "MANUAL" : "MANAGED",
			        SR_SUCCEEDED(r) ? "applied" : "NOT applied, the weaver stays MANAGED", srResultToString(r));
		}
		lnx->loss_applied_weaver = lnx->weaver;
		lnx->loss_applied_wanted = wanted;
		lnx->loss_manual = wanted == 1u && SR_SUCCEEDED(r);
		/* Leaving MANUAL keeps the MANUAL rule for this read: the pair is still
		 * the held one, which the MANAGED rule would call tracked. */
		this_read_manual = lnx->loss_manual || was_manual;
	} else {
		this_read_manual = lnx->loss_manual;
	}
	pthread_mutex_unlock(&lnx->loss_mode_lock);
	return this_read_manual;
#else
	(void)lnx;
	return false;
#endif
}

bool
leiasr_lnx_set_eye_tracking_mode(struct leiasr_lnx *lnx, enum leiasr_lnx_tracking_mode mode)
{
	if (mode == LEIASR_LNX_TRACKING_MANAGED) {
		if (lnx != NULL) {
			atomic_store(&lnx->loss_mode_wanted, 0u);
		}
		return true; /* applied at the next eye read (a no-op on a MANAGED weaver) */
	}
	if (!leiasr_lnx_tracking_loss_mode_available()) {
		static bool logged;
		if (!logged) {
			U_LOG_W("leia_sr_sdk: MANUAL tracking mode unsupported by this SR runtime (no "
			        "srWeaverSetTrackingLossMode); staying MANAGED");
			logged = true;
		}
		return false;
	}
	if (lnx != NULL) {
		if (!lnx->loss_mode_lock_init) {
			return false;
		}
		atomic_store(&lnx->loss_mode_wanted, 1u);
	}
	return true;
}


/*
 *
 * Surface (c) — display & calibration.
 *
 */

bool
leiasr_lnx_query_display_info(struct leiasr_lnx_display_info *out_info)
{
	if (out_info == NULL) {
		return false;
	}
	/* Static / pre-create (R-D1): single-attempt context bring-up with a
	 * cooldown — headless boxes must fail soft and fast (R-D4). */
	if (sr_ctx_ensure(0.0) != LEIASR_LNX_SUCCESS) {
		return false;
	}

	pthread_mutex_lock(&g_ctx_lock);
	bool ok = g_ctx.display_info_valid && !atomic_load(&g_ctx.display_info_dirty);
	if (!ok) {
		ok = sr_ctx_refresh_display_info_locked();
	}
	if (ok) {
		*out_info = g_ctx.display_info;
	}
	pthread_mutex_unlock(&g_ctx_lock);
	return ok;
}

/*
 * Lens ownership (LeiaSR #266) -- read leia_lens_owner_linux.h first.
 *
 * The short version: 3D before we have ever turned the lens off is left to the
 * weaver (no SDK call), the first 2D request takes the context's lens
 * preference away from the weaver for good, and from then on every request is
 * sent. So whoever asks for 2D here -- the app, or the runtime degrading on its
 * behalf -- must ask for the previous state back when the reason clears,
 * because nothing else ever will.
 *
 * Every DP instance shares the one SR context, so each one VOTES (one vote per
 * struct leiasr_lnx) and the lens is ON while any live instance votes 3D; the
 * rules above apply to that combined vote (leia_lens_owner_linux.h, "the vote
 * table"). A request and a local-zone mask write the same vote.
 */
static bool
sdk_lens_vote(struct leiasr_lnx *lnx, bool want_3d, const char *what)
{
	pthread_mutex_lock(&g_ctx_lock);
	if (g_ctx.lens == NULL) {
		pthread_mutex_unlock(&g_ctx_lock);
		static bool logged;
		if (!logged) {
			U_LOG_W("leia_sr_sdk: %s(%s) with no lens handle — ignored", what, want_3d ? "3D" : "2D");
			logged = true;
		}
		return false;
	}
	const enum leia_lens_action action = leia_lens_owner_on_vote(&g_lens_owner, lnx, want_3d);
	if (action == LEIA_LENS_ACTION_NONE) {
		static bool logged_delegated;
		if (!logged_delegated) {
			U_LOG_W("leia_sr_sdk: request_display_mode(3D) left to the weaver — no lens call until "
			        "something asks for 2D (keeps the weaver's off-panel lens release)");
			logged_delegated = true;
		}
	}
	char why[96];
	snprintf(why, sizeof(why), "%s(%s)", what, want_3d ? "3D" : "2D");
	const bool ok = sr_ctx_send_lens_locked(action, why);
	if (ok) {
		const bool vote_changed = leia_lens_owner_vote_of(&g_lens_owner, lnx) != leia_lens_vote_of(want_3d);
		if (!leia_lens_owner_record_vote(&g_lens_owner, lnx, want_3d)) {
			static bool logged_full;
			if (!logged_full) {
				U_LOG_W("leia_sr_sdk: lens vote table full (%d display processors) — %s from DP %p not "
				        "counted",
				        LEIA_LENS_MAX_VOTERS, why, (void *)lnx);
				logged_full = true;
			}
		} else if (vote_changed && !want_3d && leia_lens_owner_combined(&g_lens_owner) == LEIA_LENS_VOTE_3D) {
			/* Once per change of this instance's vote, never per frame. */
			U_LOG_W("leia_sr_sdk: %s from DP %p — %u other display processor(s) still want 3D, lens stays ON",
			        why, (void *)lnx, leia_lens_owner_count_3d(&g_lens_owner));
		}
	}
	pthread_mutex_unlock(&g_ctx_lock);
	return ok;
}

bool
leiasr_lnx_request_display_mode(struct leiasr_lnx *lnx, bool enable_3d)
{
	return sdk_lens_vote(lnx, enable_3d, "request_display_mode");
}

bool
leiasr_lnx_set_zone_mask_wish(struct leiasr_lnx *lnx, bool mask_has_3d)
{
	return sdk_lens_vote(lnx, mask_has_3d, "zone mask");
}

bool
leiasr_lnx_get_hardware_3d_state(struct leiasr_lnx *lnx, bool *out_is_3d)
{
	(void)lnx;
	if (out_is_3d == NULL) {
		return false;
	}
	if (g_ctx.lens != NULL) {
		SrBool32 enabled = SR_FALSE;
		if (SR_SUCCEEDED(srLensIsEnabled(g_ctx.lens, &enabled))) {
			*out_is_3d = enabled == SR_TRUE;
			return true;
		}
	}
	/* Fall back to the LENS_ON/OFF event atomic. */
	*out_is_3d = atomic_load(&g_ctx.lens_on);
	return true;
}


/*
 *
 * Multi-screen M0 — per-monitor identity (leia_sr_linux.h). Neither entry
 * point creates an SR context: see the seam header for why.
 *
 */

bool
leiasr_lnx_peek_fpc_serial(char *out_serial, size_t cap)
{
	if (out_serial == NULL || cap == 0) {
		return false;
	}
	out_serial[0] = '\0';

	/* Only with a live context (review 2): the store is the service's
	 * on-disk state, and Devices/ keeps every device ever seen. With
	 * SRService stopped, the `active` link can name a device that is no longer
	 * connected, and that stale serial must not VERIFY a monitor. A READY,
	 * valid context means the service is reachable and driving a device. */
	pthread_mutex_lock(&g_ctx_lock);
	const bool live = g_ctx.state == SR_CTX_READY && !atomic_load(&g_ctx.context_invalid);
	pthread_mutex_unlock(&g_ctx_lock);
	if (!live) {
		return false;
	}

	/* 1. The SR service's device store (<root>/active -> Devices/<serial>),
	 *    what the SR runtime's own resolveLinuxPrimaryDeviceSerial reads. The
	 *    supported legacy source: no SR call. */
	char source[512];
	if (leia_lnx_sr_device_store_serial(out_serial, cap, source, sizeof(source))) {
		static char logged_serial[64];
		if (strncmp(logged_serial, out_serial, sizeof(logged_serial)) != 0) {
			snprintf(logged_serial, sizeof(logged_serial), "%s", out_serial);
			U_LOG_I("leia_sr_sdk: FPC serial '%s' from the SR device store (%s)", out_serial, source);
		}
		return true;
	}

	/* 2. srLensGetSerialNumber (slot 48). A stub on the Linux line so far
	 *    (SR_ERROR_FEATURE_NOT_SUPPORTED on 1.38) — kept as a last resort for
	 *    a runtime that implements it; its failure is an INFO, once. */
	bool ok = false;
	pthread_mutex_lock(&g_ctx_lock);
	if (g_ctx.state == SR_CTX_READY && !atomic_load(&g_ctx.context_invalid) && g_ctx.lens != NULL) {
		uint32_t written = 0;
		const SrResult res = srLensGetSerialNumber(g_ctx.lens, out_serial, (uint32_t)cap, &written);
		if (SR_SUCCEEDED(res) && out_serial[0] != '\0') {
			ok = true;
			static bool lens_logged;
			if (!lens_logged) {
				lens_logged = true;
				U_LOG_I("leia_sr_sdk: FPC serial '%s' from srLensGetSerialNumber", out_serial);
			}
		} else {
			out_serial[0] = '\0';
		}
		if (!ok) {
			static bool fail_logged;
			if (!fail_logged) {
				fail_logged = true;
				U_LOG_I(
				    "leia_sr_sdk: no FPC serial: SR device store has no active device (%s or "
				    "$XDG_CACHE_HOME/leiasr/active) and srLensGetSerialNumber %s — claims stay at EDID "
				    "confidence",
				    LEIA_LNX_SR_DEVICE_STORE_ACTIVE,
				    SR_FAILED(res) ? srResultToString(res) : "returned an empty serial");
			}
		}
	}
	pthread_mutex_unlock(&g_ctx_lock);
	return ok;
}

#ifdef DXR_LEIA_LNX_HAVE_SR_DISPLAY_ENUM

/* Cache of the last enumeration, guarded by g_ctx_lock. Keyed by the context
 * generation: a new context (SRService restart) re-enumerates. */
static struct leia_lnx_sr_display g_sr_displays[LEIA_LNX_SR_MAX_DISPLAYS];
static int32_t g_sr_display_count = -1;
static uint32_t g_sr_displays_generation = 0; // 0 = never enumerated
static uint32_t g_sr_caps_logged_generation = 0;

/*! Capability query, once per context: logged for bring-up and gating. A
 *  runtime that predates the structs leaves them at "not supported". */
static void
sr_log_display_caps_locked(uint32_t gen)
{
	if (g_sr_caps_logged_generation == gen) {
		return;
	}
	g_sr_caps_logged_generation = gen;
#ifdef DXR_LEIA_LNX_HAVE_SR_ROUTING
	(void)sdk_multi_caps_locked(); // queries + logs once per context (shared with weaver creation)
#else
	SrDisplayBindingCapabilities bind_caps = SrDisplayBindingCapabilities();
	SrWeaverRoutingCapabilities route_caps = SrWeaverRoutingCapabilities();
	SrRuntimeCapabilities caps = SrRuntimeCapabilities();
	route_caps.pNext = &bind_caps;
	caps.pNext = &route_caps;
	const SrResult res = srGetRuntimeCapabilities(g_ctx.instance, &caps);
	if (SR_FAILED(res)) {
		U_LOG_W("leia_sr_sdk: srGetRuntimeCapabilities failed: %s", srResultToString(res));
		return;
	}
	U_LOG_W("leia_sr_sdk: SR multi-display caps: externalRouting=%u displayBinding=%u maxBoundDisplays=%u",
	        (unsigned)route_caps.externalRouting, (unsigned)bind_caps.displayBinding,
	        (unsigned)bind_caps.maxBoundDisplays);
#endif
}

static void
sr_display_from_descriptor(const SrDisplayDescriptor *d, struct leia_lnx_sr_display *out)
{
	memset(out, 0, sizeof(*out));
	out->display_id = d->displayId;
	out->fpc_verified = d->confidence == SR_DISPLAY_CONFIDENCE_FPC_VERIFIED;
	if (out->fpc_verified) {
		snprintf(out->serial, sizeof(out->serial), "%.*s", (int)sizeof(d->serial), d->serial);
	}
	snprintf(out->product_code, sizeof(out->product_code), "%.*s", (int)sizeof(d->productCode) - 1, d->productCode);
	out->manufacturer_id = leia_lnx_pnp_to_manufacturer_id(d->edidVendor);
	out->product_id = d->edidProduct;
	out->edid_serial = d->edidSerial;
	snprintf(out->connector, sizeof(out->connector), "%.*s", (int)sizeof(d->connector), d->connector);
	snprintf(out->output_name, sizeof(out->output_name), "%.*s", (int)sizeof(d->outputName), d->outputName);
	out->native_w = d->nativeWidth > 0 ? (uint32_t)d->nativeWidth : 0;
	out->native_h = d->nativeHeight > 0 ? (uint32_t)d->nativeHeight : 0;
	out->refresh_hz = d->refreshHz;
}

int32_t
leia_lnx_sr_enumerate_displays(struct leia_lnx_sr_display *out, uint32_t cap)
{
	int32_t ret = -1;
	pthread_mutex_lock(&g_ctx_lock);
	if (g_ctx.state != SR_CTX_READY || atomic_load(&g_ctx.context_invalid)) {
		goto out; // no live context — never create one just to probe
	}

	const uint32_t gen = atomic_load(&g_ctx.generation);
	sr_log_display_caps_locked(gen);

	const bool dirty = atomic_exchange(&g_ctx.display_topology_dirty, false);
	if (dirty || g_sr_displays_generation != gen) {
		// The cache is marked fresh for this context only once an answer
		// was read (review C): a transient failure must be retried on the
		// next probe, not stick until a topology event.
		g_sr_display_count = -1;
		g_sr_displays_generation = 0;

		uint32_t count = 0;
		SrResult res = srEnumerateDisplays(g_ctx.instance, &count, NULL);
		if (SR_FAILED(res)) {
			// SR_ERROR_FUNCTION_UNSUPPORTED = the installed runtime is older
			// than these headers (e.g. 1.38): the 1.38 path takes over. That
			// answer is final for this context; anything else is retried.
			LOG_SR_ONCE("srEnumerateDisplays (count)", res);
			if (res == SR_ERROR_FUNCTION_UNSUPPORTED) {
				g_sr_displays_generation = gen;
			}
			goto out;
		}
		SrDisplayDescriptor descs[LEIA_LNX_SR_MAX_DISPLAYS];
		if (count > LEIA_LNX_SR_MAX_DISPLAYS) {
			count = LEIA_LNX_SR_MAX_DISPLAYS;
		}
		for (uint32_t i = 0; i < count; i++) {
			descs[i] = SrDisplayDescriptor();
		}
		if (count > 0) {
			res = srEnumerateDisplays(g_ctx.instance, &count, descs);
			if (SR_FAILED(res)) { // SR_INCOMPLETE is a success code: keep the first `count`
				LOG_SR_ONCE("srEnumerateDisplays", res);
				goto out;
			}
		}
		for (uint32_t i = 0; i < count; i++) {
			sr_display_from_descriptor(&descs[i], &g_sr_displays[i]);
			U_LOG_W(
			    "leia_sr_sdk: SR display #%u id=0x%016llx %s connector=%s output=%s edid=%u/%u/%u "
			    "%ux%u %.2f Hz product=%s",
			    i, (unsigned long long)g_sr_displays[i].display_id,
			    g_sr_displays[i].fpc_verified ? "FPC_VERIFIED" : "EDID_ONLY", g_sr_displays[i].connector,
			    g_sr_displays[i].output_name, g_sr_displays[i].manufacturer_id, g_sr_displays[i].product_id,
			    g_sr_displays[i].edid_serial, g_sr_displays[i].native_w, g_sr_displays[i].native_h,
			    g_sr_displays[i].refresh_hz, g_sr_displays[i].product_code);
		}
		g_sr_display_count = (int32_t)count;
		g_sr_displays_generation = gen;
		// The first enumeration may pull in display-enumeration statics
		// (often on the runtime's display-hotplug thread): re-arm the exit
		// hook after them (leia_sr_exit_linux.h).
		sr_ctx_arm_exit_hook_locked(LEIA_SR_EXIT_SITE_DISPLAY_ENUM);
	}

	if (g_sr_display_count >= 0) {
		const uint32_t n = (uint32_t)g_sr_display_count < cap ? (uint32_t)g_sr_display_count : cap;
		if (out != NULL && n > 0) {
			memcpy(out, g_sr_displays, n * sizeof(out[0]));
		}
		ret = (int32_t)n;
	}

out:
	pthread_mutex_unlock(&g_ctx_lock);
	return ret;
}

uint64_t
leia_lnx_sr_active_display_id(void)
{
	uint64_t id = 0;
	pthread_mutex_lock(&g_ctx_lock);
	if (g_ctx.state == SR_CTX_READY && g_sr_displays_generation == atomic_load(&g_ctx.generation)) {
		for (int32_t i = 0; i < g_sr_display_count; i++) {
			if (g_sr_displays[i].fpc_verified) {
				id = g_sr_displays[i].display_id;
				break;
			}
		}
	}
	pthread_mutex_unlock(&g_ctx_lock);
	return id;
}

#else // !DXR_LEIA_LNX_HAVE_SR_DISPLAY_ENUM

uint64_t
leia_lnx_sr_active_display_id(void)
{
	return 0; // no srEnumerateDisplays in these SDK headers
}

int32_t
leia_lnx_sr_enumerate_displays(struct leia_lnx_sr_display *out, uint32_t cap)
{
	// SDK headers/loader predate srEnumerateDisplays (e.g. LeiaSR 1.38):
	// probe_displays falls back to the SR 1.38 evidence (lens serial).
	(void)out;
	(void)cap;
	return -1;
}

#endif // DXR_LEIA_LNX_HAVE_SR_DISPLAY_ENUM
