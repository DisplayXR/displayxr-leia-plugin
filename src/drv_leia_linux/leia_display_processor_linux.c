// Copyright 2026, Leia Inc / DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Linux Vulkan display processor — Track A skeleton over the
 *         weaver-backend seam (leia_sr_linux.h).
 *
 * Mirrors the shape of the Windows VK DP (../drv_leia/leia_display_processor.cpp)
 * and the runtime's sim_display VK DP, but drives the backend through the
 * contract-shaped seam so Track B swaps the stub for the real SDK without
 * touching this file. Per-frame trace = contract appendix §9:
 *
 *   - 1x1 grid  -> plain DP-side blit, weaver bypassed (2D path)
 *   - else      -> leiasr_lnx_weave() into the caller's command buffer
 *
 * @author David Fattal
 * @ingroup drv_leia_linux
 */

#include "leia_display_processor_linux.h"
#include "leia_sr_linux.h"
#include "leia_edid_probe_linux.h" // RandR panel desktop position (screen_left/top override)
#include "leia_bg_capture_linux.h"
#include "leia_bg_capture_worker_linux.h"
#include "leia_bg_capture_recovery_linux.h"
#include "leia_compose_push_linux.h"
#include "leia_screen_linux.h"
#include "leia_display_claims_linux.h"
#include "leia_lens_owner_linux.h" // struct leia_zone_wish: the mask's lens vote
#include "leia_zone_worker_linux.h" // the mask read's collector thread

#include "xrt/xrt_display_processor_vk.h"
#include "xrt/xrt_display_metrics.h"

#include "vk/vk_helpers.h"
#include "util/u_logging.h"

// SPIR-V for the compose-under-bg pass (shaders/ copied from ../drv_leia,
// compiled by spirv_shaders in CMakeLists → shaders_<name> byte arrays).
#include "shaders/fullscreen_tri.vert.h"
#include "shaders/compose_under_bg.frag.h"
#include "shaders/alpha_gate.frag.h"
#include "shaders/zone_mask_any.comp.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>


struct leia_dp_linux
{
	struct xrt_display_processor_vk base; //!< vtable, MUST be first (offset 0)
	struct vk_bundle *vk;                 //!< compositor's bundle — not owned
	struct leiasr_lnx *sr;                //!< weaver backend — owned
	uint32_t view_count;                  //!< from the last process_atlas grid

	//! Multi-screen M4: created for ONE screen (create_dp_vk_for_screen).
	//! Then the display getters answer from @ref screen — resolved once at
	//! creation, owned by this instance — and never from the process-wide SR
	//! display or the "first panel" caches; and the DP is a SEGMENT DP that
	//! confines every write to its canvas (a sibling DP may own the rest of
	//! the target). False = the plain factory: today's behaviour exactly.
	bool screen_bound;
	struct leia_lnx_screen screen;
	//! Multi-screen M4 (review 3): this segment DP must NOT weave — its screen
	//! is not the panel the SR context drives, or SR refused to bind the
	//! weaver to it and fell back to the active (other) display. Weaving
	//! would apply another panel's calibration and tracking (wrong-phase
	//! output), so every frame takes the flat blit path instead.
	bool flat_only;
	//! The last frame took the flat path because the lens is held off
	//! (leiasr_lnx_lens_held_2d) -- for the change-gated log only.
	bool lens_flat_logged;
	bool segment_alpha_gate_logged; //!< one line when a segment skips the alpha-gate

	//! XR_DXR_display_zones (ADR-027). Zones need NO special weaver support on
	//! Linux: the runtime composites every zone into the ONE content atlas and
	//! the standard process_atlas weave (0,0 offset) presents it — the same
	//! aggregate-into-a-single-pass model as the Windows DP. The published
	//! wish-mask drives the panel's global 2D/3D lens wish (single-zone panel:
	//! the union collapses to on/off, zone_grid 1x1). These fields cache the
	//! last-published geometry for change-gated logging.
	bool zone_active;
	int32_t zone_last_x, zone_last_y;
	uint32_t zone_last_w, zone_last_h;
	uint32_t zone_last_mask_w, zone_last_mask_h;
	uint64_t zone_last_seq;
	//! The mask's lens vote (leia_lens_owner_linux.h, "the local-zone mask as
	//! a vote"): a read mask with a non-zero cell = 3D, an all-zero one = 2D,
	//! a clear = back to the display mode. Under @ref zr.lock.
	struct leia_zone_wish zone_wish;
	//! The asynchronous mask read ("the mask read" below): a compute pass per
	//! new generation reduces the mask to one word, collected at a later
	//! publish or process_atlas once its fence signalled. Never waited for in
	//! publish. Lazily built at the first publish.
	struct
	{
		pthread_mutex_t lock; //!< zone_wish + reads + slots; never held across a wait
		bool lock_init;
		bool inited;
		bool init_failed; //!< could not build it: fall back to "a new generation = 3D"
		VkDescriptorSetLayout desc_layout;
		VkPipelineLayout pipeline_layout;
		VkPipeline pipeline;
		VkSampler sampler;
		VkDescriptorPool desc_pool;
		VkCommandPool cmd_pool;
		struct
		{
			VkDescriptorSet set;
			VkCommandBuffer cmd;
			VkFence fence;
			VkBuffer buf;
			VkDeviceMemory mem;
			volatile uint32_t *map; //!< the result word (host-visible, coherent)
		} slot[LEIA_ZONE_READ_SLOTS];
		struct leia_zone_reads reads;
		bool owed_logged;  //!< one WARN when a generation's read could not start
		bool start_logged; //!< one ERROR when a read could not be submitted
		//! The last collected result's cast failed (no lens handle yet, ...):
		//! retried by the collector thread a second later.
		bool cast_owed;
		bool owed_3d;
		uint64_t retry_ns;
		//! The collector thread: waits on the reads' fences and casts their
		//! results, so the vote lands even when no later call comes (an
		//! all-zero mask on the window-object route, where nothing is woven).
		//! When it runs it is the ONLY collector (nobody else resets a fence).
		struct leia_zone_worker worker;
		VkFence wait_fences[LEIA_ZONE_READ_SLOTS]; //!< snapshot for the worker's wait
		uint32_t wait_count;
	} zr;

	// --- Transparency: pre-weave compose-under-bg (runtime#757) ---------
	// The srSDK weaver flattens alpha (contract R-W12), so — exactly like the
	// Windows DP — transparency is reconstructed DP-side: composite the app
	// content OVER a background into an opaque intermediate the weaver then
	// interlaces. On Linux the background is sampled directly (shared VkDevice,
	// no import): today the runtime's flattened 2D-under backdrop (set_background_2d);
	// the window-excluded mutter desktop capture plugs the live desktop into the same
	// bg2d_view seam. Reuses ../drv_leia/shaders/compose_under_bg.frag.
	bool transparent_enabled;   //!< set_transparent_background, in-process path
	VkImageView bg2d_view;      //!< runtime's flattened 2D-under backdrop (or NULL)
	uint32_t bg2d_w, bg2d_h;    //!< backdrop dims (informational)
	struct leia_bg_capture_linux *bg_capture; //!< window-excluded live-desktop capture (or NULL)
	//! This frame's compose sampled a TRUSTED captured desktop, so the fringe is
	//! filled and the alpha-gate may use the every-view rule. Per frame, not per
	//! session: the capture can be distrusted mid-session (screen lock).
	bool composed_over_capture;
	//! The runtime's declared atlas encoding (runtime#1484) is LINEAR. The
	//! compose pass blends in linear light and must know what it is reading.
	bool atlas_linear;
	uint64_t bg_capture_retry_ns; //!< earliest time to re-create a capture that asked for a restart

	// --- Lazy transparency (runtime set_transparency_active) -------------
	// transparent_enabled is the session CAPABILITY; content_active is the
	// runtime's per-frame verdict that the content actually carries alpha < 1.
	// The capture, compose-under and alpha-gate run only while BOTH hold.
	// Defaults to true so a runtime that predates the slot (and never calls it)
	// gets exactly the old always-on behaviour.
	bool content_active;
	//! Starts and stops the capture off the frame thread (D-Bus + PipeWire).
	struct leia_bg_capture_worker *bg_worker;
	bool bg_create_inflight; //!< one start at a time
	//! A start declined (no extension / not GNOME / no PipeWire): do not retry
	//! until the next idle→active edge — it would only decline again.
	bool bg_create_declined;
	//! A live capture was LOST (GNOME closes the ScreenCast session at the
	//! lock screen, so every suspend): re-create it with backoff, and promptly
	//! on unlock, until a trusted frame flows again (#364).
	struct leia_bg_recovery bg_recovery;
	bool bg_recovery_awaiting_frame; //!< a re-created capture is up, first trusted frame not yet seen

	// HELD DESKTOP (#364). A DP-owned copy of the last TRUSTED captured frame,
	// refreshed on every fresh upload. While the live capture cannot be used
	// (exclusion down at the lock screen, session closed, re-create pending or
	// waiting for its first frame) the compose samples this instead, so the
	// fringe keeps the every-view punch rule and the app's own alpha edge —
	// instead of dropping to silhouette intersection, which visibly clips
	// content off the display plane (hands, hat brim) by the disparity width.
	// Dropped only when nothing wants a capture or the panel layout changed.
	VkImage held_image;
	VkDeviceMemory held_mem;
	VkImageView held_view;
	uint32_t held_w, held_h;        //!< stream size of the copy
	VkFormat held_format;
	uint32_t held_cap_w, held_cap_h; //!< panel DEVICE size the window rect maps into
	bool held_valid;                 //!< holds a trusted frame
	bool held_in_use;                //!< the last frame composed over it (one WARN per episode)
	uint64_t held_ns;                //!< when it was last refreshed
	//! Captures handed back while the GPU may still sample them: stopped only
	//! after a few more process_atlas calls (the compositor fences each frame).
	struct
	{
		struct leia_bg_capture_linux *capture;
		uint32_t frames_left;
	} bg_graveyard[4];

	// Compose pipeline (lazy, built on the first transparent multi-view frame).
	VkRenderPass compose_rp;              //!< R8G8B8A8_UNORM intermediate pass
	VkImage compose_fill_image;           //!< atlas-sized opaque intermediate
	VkImageView compose_fill_view;        //!< sampled by the weaver as its input
	VkDeviceMemory compose_fill_mem;
	VkFramebuffer compose_fill_fb;
	uint32_t compose_fill_w, compose_fill_h;
	VkSampler compose_sampler;
	VkDescriptorSetLayout compose_desc_layout;
	VkDescriptorPool compose_desc_pool;
	VkDescriptorSet compose_set;
	VkPipelineLayout compose_pipeline_layout;
	VkPipeline compose_pipeline;
	bool compose_inited;

	// Post-weave alpha-gate (runtime#757): the srSDK weave flattens alpha, so
	// after the weave we re-punch alpha=0 — the compositor (mutter) then shows
	// the live desktop through those holes. With a trusted, window-excluded
	// desktop capture composed under this frame it punches where EVERY view is
	// transparent and the de-occlusion band stays opaque, showing the captured
	// desktop compose-under-bg baked in (the Windows rule). Without one it
	// punches where ANY view is transparent (silhouette intersection — no
	// background needed anywhere).
	VkRenderPass ag_rp;            //!< renders into the target (its format, COLOR_ATTACHMENT in/out)
	VkFormat ag_target_format;     //!< format ag_rp was built for
	VkImage ag_strip_image;        //!< sampleable copy of the woven target
	VkImageView ag_strip_view;
	VkDeviceMemory ag_strip_mem;
	uint32_t ag_strip_w, ag_strip_h;
	VkSampler ag_sampler;
	VkDescriptorSetLayout ag_desc_layout;
	VkDescriptorPool ag_desc_pool;
	VkDescriptorSet ag_set;
	VkPipelineLayout ag_pipeline_layout;
	VkPipeline ag_pipeline;
	bool ag_inited;
	//! Framebuffer cache keyed by target image (the compositor's swapchain ring).
	struct {
		VkImage image;
		VkImageView view;
		VkFramebuffer fb;
		uint32_t w, h;
	} ag_fbs[4];
	uint32_t ag_fbs_count;

	// --- 2D path encode-on-output (issue #278, sibling of D3D11 #276) -----
	// The 1x1 path bypasses the weaver with a vkCmdBlitImage, which converts
	// by the two images' FORMATS and knows nothing of the declared encoding.
	// For a LINEAR atlas into a non-sRGB target that stores linear values
	// verbatim (gamma-dark 2D), so we blit into this `_SRGB` sibling of the
	// target format instead (the blit encodes on write) and copy the bytes
	// across (vkCmdCopyImage never converts). Allocated on first use only.
	VkImage flat_enc_image;
	VkDeviceMemory flat_enc_mem;
	uint32_t flat_enc_w, flat_enc_h;
	VkFormat flat_enc_format;
	bool flat_enc_warned; //!< one WARN when LINEAR arrives and we cannot encode
	bool flat_enc_announced; //!< first intermediate allocation WARNed; later ones are INFO (#280)

	//! Windowed weaving (runtime#757 / LeiaSR#85): the app window's client-area
	//! top-left in panel-relative pixels, pushed each frame by the compositor via
	//! the set_present_origin slot. (0,0) = full-panel/display-scoped (default).
	//! Combined with the per-atlas canvas offset at weave time (present + viewport).
	int32_t present_origin_x;
	int32_t present_origin_y;

	//! The grid of the last process_atlas: set_overlay_2d accepts a layer only
	//! while the content is the 2x1 stereo the SR weaver weaves (a 1x1 frame
	//! blits, an N-view grid falls back to a passthrough blit).
	uint32_t last_tile_columns, last_tile_rows;

	//! 2D under the lens (ADR-027 Amendment, runtime set_overlay_2d): the
	//! runtime's 2D over-layer for the NEXT process_atlas only. NOT owned.
	//! Stateless per frame: consumed and cleared at the top of process_atlas,
	//! before any early return, so it can never leak into a later weave.
	VkImageView overlay_view;
	VkFormat overlay_format;
	uint32_t overlay_w, overlay_h;
	bool overlay_unchanged;        //!< XR_DXR_weave v14
	float overlay_filter_strength; //!< XR_DXR_weave v15; negative = SR default. Consumed with the layer.
	bool overlay_lost_logged;      //!< one WARN for an accepted layer that missed its weave
};

static inline struct leia_dp_linux *
leia_dp_linux(struct xrt_display_processor *xdp)
{
	return (struct leia_dp_linux *)xdp;
}

// The asynchronous zone-mask read (XR_DXR_display_zones section below).
static void
zone_reads_poll(struct leia_dp_linux *ldp);
static void
zone_reads_fini(struct leia_dp_linux *ldp);


/*
 *
 * Transparency: pre-weave compose-under-bg (runtime#757).
 *
 * Ported from the Windows VK DP (../drv_leia/leia_display_processor.cpp), minus
 * the Windows-only pieces: no WGC capture / NT-handle import (that is the
 * mutter/PipeWire producer), no chroma-key fallback, no post-weave
 * alpha-gate. The background arrives already in the compositor's VkDevice via
 * set_background_2d, so it is sampled directly. Runs only for transparent
 * multi-view frames that have a background bound.
 *
 */

//! Free the held desktop copy (#364). Device-idle contexts only, like compose_release.
static void
held_release(struct leia_dp_linux *ldp)
{
	struct vk_bundle *vk = ldp->vk;
	if (vk == NULL) {
		return;
	}
	if (ldp->held_view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, ldp->held_view, NULL);
	}
	if (ldp->held_image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, ldp->held_image, NULL);
	}
	if (ldp->held_mem != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, ldp->held_mem, NULL);
	}
	ldp->held_view = VK_NULL_HANDLE;
	ldp->held_image = VK_NULL_HANDLE;
	ldp->held_mem = VK_NULL_HANDLE;
	ldp->held_w = ldp->held_h = 0;
	ldp->held_format = VK_FORMAT_UNDEFINED;
	ldp->held_valid = false;
	ldp->held_in_use = false;
}

static void
compose_release(struct leia_dp_linux *ldp)
{
	struct vk_bundle *vk = ldp->vk;
	if (vk == NULL) {
		return;
	}
	held_release(ldp);
	if (ldp->compose_pipeline != VK_NULL_HANDLE) {
		vk->vkDestroyPipeline(vk->device, ldp->compose_pipeline, NULL);
	}
	if (ldp->compose_pipeline_layout != VK_NULL_HANDLE) {
		vk->vkDestroyPipelineLayout(vk->device, ldp->compose_pipeline_layout, NULL);
	}
	if (ldp->compose_desc_pool != VK_NULL_HANDLE) {
		vk->vkDestroyDescriptorPool(vk->device, ldp->compose_desc_pool, NULL);
	}
	if (ldp->compose_desc_layout != VK_NULL_HANDLE) {
		vk->vkDestroyDescriptorSetLayout(vk->device, ldp->compose_desc_layout, NULL);
	}
	if (ldp->compose_sampler != VK_NULL_HANDLE) {
		vk->vkDestroySampler(vk->device, ldp->compose_sampler, NULL);
	}
	if (ldp->compose_fill_fb != VK_NULL_HANDLE) {
		vk->vkDestroyFramebuffer(vk->device, ldp->compose_fill_fb, NULL);
	}
	if (ldp->compose_fill_view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, ldp->compose_fill_view, NULL);
	}
	if (ldp->compose_fill_image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, ldp->compose_fill_image, NULL);
	}
	if (ldp->compose_fill_mem != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, ldp->compose_fill_mem, NULL);
	}
	if (ldp->compose_rp != VK_NULL_HANDLE) {
		vk->vkDestroyRenderPass(vk->device, ldp->compose_rp, NULL);
	}
	ldp->compose_pipeline = VK_NULL_HANDLE;
	ldp->compose_pipeline_layout = VK_NULL_HANDLE;
	ldp->compose_desc_pool = VK_NULL_HANDLE;
	ldp->compose_desc_layout = VK_NULL_HANDLE;
	ldp->compose_sampler = VK_NULL_HANDLE;
	ldp->compose_fill_fb = VK_NULL_HANDLE;
	ldp->compose_fill_view = VK_NULL_HANDLE;
	ldp->compose_fill_image = VK_NULL_HANDLE;
	ldp->compose_fill_mem = VK_NULL_HANDLE;
	ldp->compose_rp = VK_NULL_HANDLE;
	ldp->compose_fill_w = 0;
	ldp->compose_fill_h = 0;
	ldp->compose_inited = false;
}

// Create (or resize) the atlas-sized R8G8B8A8_UNORM intermediate the compose
// pass renders into and the weaver then samples.
static bool
compose_ensure_fill(struct leia_dp_linux *ldp, uint32_t w, uint32_t h)
{
	struct vk_bundle *vk = ldp->vk;
	if (ldp->compose_fill_image != VK_NULL_HANDLE && ldp->compose_fill_w == w && ldp->compose_fill_h == h) {
		return true;
	}

	if (ldp->compose_fill_fb != VK_NULL_HANDLE) {
		vk->vkDestroyFramebuffer(vk->device, ldp->compose_fill_fb, NULL);
		ldp->compose_fill_fb = VK_NULL_HANDLE;
	}
	if (ldp->compose_fill_view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, ldp->compose_fill_view, NULL);
		ldp->compose_fill_view = VK_NULL_HANDLE;
	}
	if (ldp->compose_fill_image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, ldp->compose_fill_image, NULL);
		ldp->compose_fill_image = VK_NULL_HANDLE;
	}
	if (ldp->compose_fill_mem != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, ldp->compose_fill_mem, NULL);
		ldp->compose_fill_mem = VK_NULL_HANDLE;
	}

	VkExtent2D ext = {w, h};
	VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	VkResult res =
	    vk_create_image_simple(vk, ext, VK_FORMAT_R8G8B8A8_UNORM, usage, &ldp->compose_fill_mem, &ldp->compose_fill_image);
	if (res != VK_SUCCESS) {
		U_LOG_E("leia_lnx_dp: compose fill image create failed: %d", res);
		return false;
	}
	VkImageSubresourceRange sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	res = vk_create_view(vk, ldp->compose_fill_image, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, sub,
	                     &ldp->compose_fill_view);
	if (res != VK_SUCCESS) {
		U_LOG_E("leia_lnx_dp: compose fill view create failed: %d", res);
		return false;
	}
	VkFramebufferCreateInfo fbi = {
	    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
	    .renderPass = ldp->compose_rp,
	    .attachmentCount = 1,
	    .pAttachments = &ldp->compose_fill_view,
	    .width = w,
	    .height = h,
	    .layers = 1,
	};
	res = vk->vkCreateFramebuffer(vk->device, &fbi, NULL, &ldp->compose_fill_fb);
	if (res != VK_SUCCESS) {
		U_LOG_E("leia_lnx_dp: compose fill fb create failed: %d", res);
		return false;
	}
	ldp->compose_fill_w = w;
	ldp->compose_fill_h = h;
	return true;
}

// Build the render pass + pipeline + descriptor plumbing once. Idempotent.
static bool
compose_ensure_pipeline(struct leia_dp_linux *ldp)
{
	if (ldp->compose_inited) {
		return true;
	}
	struct vk_bundle *vk = ldp->vk;
	VkResult res;

	// Render pass: opaque R8G8B8A8_UNORM intermediate, no presentation.
	{
		VkAttachmentDescription att = {
		    .format = VK_FORMAT_R8G8B8A8_UNORM,
		    .samples = VK_SAMPLE_COUNT_1_BIT,
		    .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
		    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
		    .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
		    .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
		    .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		    .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		};
		VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
		VkSubpassDescription sub = {
		    .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
		    .colorAttachmentCount = 1,
		    .pColorAttachments = &ref,
		};
		VkRenderPassCreateInfo rpi = {
		    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
		    .attachmentCount = 1,
		    .pAttachments = &att,
		    .subpassCount = 1,
		    .pSubpasses = &sub,
		};
		res = vk->vkCreateRenderPass(vk->device, &rpi, NULL, &ldp->compose_rp);
		if (res != VK_SUCCESS) {
			U_LOG_E("leia_lnx_dp: compose render pass failed: %d", res);
			return false;
		}
	}

	// 3-binding descriptor set: atlas (0) + bg/desktop (1) + 2D-under backdrop (2).
	{
		VkDescriptorSetLayoutBinding bs[3] = {
		    {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
		     .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT},
		    {.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
		     .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT},
		    {.binding = 2, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
		     .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT},
		};
		VkDescriptorSetLayoutCreateInfo ci = {
		    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = bs};
		res = vk->vkCreateDescriptorSetLayout(vk->device, &ci, NULL, &ldp->compose_desc_layout);
		if (res != VK_SUCCESS) {
			U_LOG_E("leia_lnx_dp: compose desc layout failed: %d", res);
			return false;
		}
	}

	// Push constants: struct leia_compose_push (matches compose_under_bg.frag).
	{
		VkPushConstantRange pc = {
		    .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT, .offset = 0, .size = sizeof(struct leia_compose_push)};
		VkPipelineLayoutCreateInfo pli = {
		    .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
		    .setLayoutCount = 1,
		    .pSetLayouts = &ldp->compose_desc_layout,
		    .pushConstantRangeCount = 1,
		    .pPushConstantRanges = &pc,
		};
		res = vk->vkCreatePipelineLayout(vk->device, &pli, NULL, &ldp->compose_pipeline_layout);
		if (res != VK_SUCCESS) {
			U_LOG_E("leia_lnx_dp: compose pipeline layout failed: %d", res);
			return false;
		}
	}

	res = vk_create_sampler(vk, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, &ldp->compose_sampler);
	if (res != VK_SUCCESS) {
		U_LOG_E("leia_lnx_dp: compose sampler failed: %d", res);
		return false;
	}

	{
		VkDescriptorPoolSize size = {.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 3};
		VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
		                                  .maxSets = 1,
		                                  .poolSizeCount = 1,
		                                  .pPoolSizes = &size};
		res = vk->vkCreateDescriptorPool(vk->device, &dpi, NULL, &ldp->compose_desc_pool);
		if (res != VK_SUCCESS) {
			U_LOG_E("leia_lnx_dp: compose desc pool failed: %d", res);
			return false;
		}
		VkDescriptorSetAllocateInfo ai = {
		    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
		    .descriptorPool = ldp->compose_desc_pool,
		    .descriptorSetCount = 1,
		    .pSetLayouts = &ldp->compose_desc_layout,
		};
		res = vk->vkAllocateDescriptorSets(vk->device, &ai, &ldp->compose_set);
		if (res != VK_SUCCESS) {
			U_LOG_E("leia_lnx_dp: compose desc set alloc failed: %d", res);
			return false;
		}
	}

	// Pipeline (fullscreen triangle + compose_under_bg, against compose_rp).
	VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
	VkShaderModuleCreateInfo vsi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
	                                .codeSize = sizeof(shaders_fullscreen_tri_vert),
	                                .pCode = shaders_fullscreen_tri_vert};
	res = vk->vkCreateShaderModule(vk->device, &vsi, NULL, &vs);
	if (res != VK_SUCCESS) {
		U_LOG_E("leia_lnx_dp: compose vs create failed: %d", res);
		return false;
	}
	VkShaderModuleCreateInfo fsi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
	                                .codeSize = sizeof(shaders_compose_under_bg_frag),
	                                .pCode = shaders_compose_under_bg_frag};
	res = vk->vkCreateShaderModule(vk->device, &fsi, NULL, &fs);
	if (res != VK_SUCCESS) {
		U_LOG_E("leia_lnx_dp: compose fs create failed: %d", res);
		vk->vkDestroyShaderModule(vk->device, vs, NULL);
		return false;
	}

	VkPipelineVertexInputStateCreateInfo vi = {.sType =
	                                               VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	VkPipelineInputAssemblyStateCreateInfo ia = {.sType =
	                                                 VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
	                                             .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
	VkPipelineViewportStateCreateInfo vps = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
	                                         .viewportCount = 1,
	                                         .scissorCount = 1};
	VkPipelineRasterizationStateCreateInfo rs = {.sType =
	                                                 VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
	                                             .polygonMode = VK_POLYGON_MODE_FILL,
	                                             .cullMode = VK_CULL_MODE_NONE,
	                                             .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
	                                             .lineWidth = 1.0f};
	VkPipelineMultisampleStateCreateInfo ms = {.sType =
	                                               VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
	                                           .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
	VkPipelineColorBlendAttachmentState ba = {.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
	                                                            VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT};
	VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
	                                          .attachmentCount = 1,
	                                          .pAttachments = &ba};
	VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
	VkPipelineDynamicStateCreateInfo dynstate = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
	                                             .dynamicStateCount = 2,
	                                             .pDynamicStates = dyn};
	VkPipelineShaderStageCreateInfo stages[2] = {
	    {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
	     .stage = VK_SHADER_STAGE_VERTEX_BIT,
	     .module = vs,
	     .pName = "main"},
	    {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
	     .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
	     .module = fs,
	     .pName = "main"},
	};
	VkGraphicsPipelineCreateInfo pi = {
	    .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
	    .stageCount = 2,
	    .pStages = stages,
	    .pVertexInputState = &vi,
	    .pInputAssemblyState = &ia,
	    .pViewportState = &vps,
	    .pRasterizationState = &rs,
	    .pMultisampleState = &ms,
	    .pColorBlendState = &cb,
	    .pDynamicState = &dynstate,
	    .layout = ldp->compose_pipeline_layout,
	    .renderPass = ldp->compose_rp,
	    .subpass = 0,
	};
	res = vk->vkCreateGraphicsPipelines(vk->device, VK_NULL_HANDLE, 1, &pi, NULL, &ldp->compose_pipeline);
	vk->vkDestroyShaderModule(vk->device, fs, NULL);
	vk->vkDestroyShaderModule(vk->device, vs, NULL);
	if (res != VK_SUCCESS) {
		U_LOG_E("leia_lnx_dp: compose pipeline create failed: %d", res);
		return false;
	}

	ldp->compose_inited = true;
	U_LOG_W("leia_lnx_dp: transparency compose-under-bg pipeline initialized");
	return true;
}

// DXR_LEIA_BG_DEBUG=1: compose outputs the captured background ONLY across the
// whole window and the post-weave alpha-gate is skipped — turns "is the
// captured desktop actually arriving (vs black), and is our own window really
// absent from it?" into a one-glance panel check.
static bool
dxr_leia_bg_debug(void)
{
	static int cached = -1;
	if (cached < 0) {
		const char *e = getenv("DXR_LEIA_BG_DEBUG");
		cached = (e != NULL && e[0] == '1') ? 1 : 0;
	}
	return cached == 1;
}

// LEIA_DP_DISABLE_BG_CAPTURE=1: never start the desktop capture — silhouette
// intersection only. Same name and meaning as the Windows arm's switch
// (leia_bg_capture_win.cpp env_disable), for A/B on the panel.
//
// The capture is ON by default because it is now SAFE by default: it starts
// only when the DisplayXR GNOME Shell extension (v2+) has excluded our windows
// from what mutter records, and it is distrusted whenever that exclusion is
// not live (leia_bg_capture_linux.h). The interim DXR_LEIA_BG_CAPTURE=1 opt-in
// existed only because the portal capture could not exclude us; it is gone.
static bool
leia_dp_bg_capture_disabled(void)
{
	static int cached = -1;
	if (cached < 0) {
		const char *e = getenv("LEIA_DP_DISABLE_BG_CAPTURE");
		cached = (e != NULL && (e[0] == '1' || e[0] == 't' || e[0] == 'T')) ? 1 : 0;
	}
	return cached == 1;
}

static uint64_t
dp_mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/*
 * Lazy transparency: capture lifecycle.
 *
 * The runtime declares the session transparency-capable once
 * (set_transparent_background) and then reports, on transitions, whether the
 * content is transparent right now (set_transparency_active). The desktop
 * capture — a full-panel mutter ScreenCast over PipeWire, re-uploaded every
 * frame — plus the compose-under and alpha-gate passes run only while both are
 * true. An opaque frame of a transparency-capable app therefore costs what an
 * opaque app's frame costs.
 *
 * Starting and stopping the capture happens on bg_worker, never on the frame
 * thread. Until a started capture delivers its first trusted frame, the
 * alpha-gate runs silhouette intersection (the rule for any frame without a
 * trusted capture); nothing stale is held over from an earlier capture — the
 * desktop behind the window has had all the idle time to change.
 */
static bool
dp_transparency_live(const struct leia_dp_linux *ldp)
{
	return ldp->transparent_enabled && ldp->content_active;
}

static bool
dp_capture_wanted(const struct leia_dp_linux *ldp)
{
	return dp_transparency_live(ldp) && !leia_dp_bg_capture_disabled();
}

//! Hand a capture back; it is stopped once the GPU cannot still be sampling it.
static void
dp_capture_bury(struct leia_dp_linux *ldp, struct leia_bg_capture_linux *capture)
{
	if (capture == NULL) {
		return;
	}
	for (uint32_t i = 0; i < ARRAY_SIZE(ldp->bg_graveyard); i++) {
		if (ldp->bg_graveyard[i].capture == NULL) {
			ldp->bg_graveyard[i].capture = capture;
			// The compositor waits each frame's fence before the next
			// process_atlas; 3 is margin for a frame still in flight.
			ldp->bg_graveyard[i].frames_left = 3;
			return;
		}
	}
	// Graveyard full (four stops inside three frames — not a real pattern):
	// stop it now rather than leak a ScreenCast session.
	leia_bg_capture_worker_retire(ldp->bg_worker, capture);
}

//! Stop every buried capture now (DP teardown; the device is idle by then).
static void
dp_capture_flush_graveyard(struct leia_dp_linux *ldp)
{
	for (uint32_t i = 0; i < ARRAY_SIZE(ldp->bg_graveyard); i++) {
		if (ldp->bg_graveyard[i].capture != NULL) {
			leia_bg_capture_worker_retire(ldp->bg_worker, ldp->bg_graveyard[i].capture);
			ldp->bg_graveyard[i].capture = NULL;
		}
	}
}

/*!
 * Bring the capture in line with dp_capture_wanted(). Frame thread only; cheap
 * and non-blocking (at most a mutex and a job post). Called at the top of every
 * process_atlas and on every state change.
 */
static void
dp_capture_reconcile(struct leia_dp_linux *ldp, bool age_graveyard)
{
	if (age_graveyard) {
		for (uint32_t i = 0; i < ARRAY_SIZE(ldp->bg_graveyard); i++) {
			if (ldp->bg_graveyard[i].capture != NULL && --ldp->bg_graveyard[i].frames_left == 0) {
				leia_bg_capture_worker_retire(ldp->bg_worker, ldp->bg_graveyard[i].capture);
				ldp->bg_graveyard[i].capture = NULL;
			}
		}
	}

	struct leia_bg_recovery *rec = &ldp->bg_recovery;

	// A live capture died: GNOME closed its ScreenCast session (the lock
	// screen does that — every suspend), or its stream errored. It never
	// comes back by itself, so bury it (stopped off the frame thread) and
	// re-run the whole start with backoff (#364). Until then: no captured
	// desktop, exactly as when it never started.
	const char *lost_why = NULL;
	if (ldp->bg_capture != NULL && dp_capture_wanted(ldp) && leia_bg_capture_linux_lost(ldp->bg_capture, &lost_why)) {
		const uint64_t now = dp_mono_ns();
		if (!rec->active) {
			U_LOG_W("leia_lnx_dp: capture session closed by the compositor (lock/stop) — will re-create (%s)",
			        lost_why != NULL ? lost_why : "?");
			leia_bg_recovery_begin(rec, now);
		} else {
			// A re-created capture died before its first trusted frame:
			// that attempt failed after all.
			const uint64_t d = leia_bg_recovery_attempt_failed(rec, now);
			if (leia_bg_recovery_should_log(rec->attempts)) {
				U_LOG_W("leia_lnx_dp: capture re-create attempt %u lost before its first frame (%s) — next "
				        "attempt in %.0f s or on session unlock",
				        rec->attempts, lost_why != NULL ? lost_why : "?", (double)d / 1e9);
			}
		}
		dp_capture_bury(ldp, ldp->bg_capture);
		ldp->bg_capture = NULL;
		ldp->bg_recovery_awaiting_frame = false;
		ldp->bg_create_declined = false;
		leia_bg_capture_worker_watch_unlock(ldp->bg_worker, true);
	}

	// Session unlocked while recovering: that is when a lock-closed capture
	// can come back, so try now rather than at the next backoff tick.
	if (rec->active && leia_bg_capture_worker_take_unlock(ldp->bg_worker) &&
	    !ldp->bg_recovery_awaiting_frame && ldp->bg_capture == NULL) {
		leia_bg_recovery_unlocked(rec, dp_mono_ns(), ldp->bg_create_inflight);
	}

	struct leia_bg_capture_linux *created = NULL;
	const char *fail_why = NULL;
	if (ldp->bg_create_inflight && leia_bg_capture_worker_poll_created(ldp->bg_worker, &created, &fail_why)) {
		ldp->bg_create_inflight = false;
		if (created == NULL && rec->active) {
			// Expected while the screen is still locked (the extension is
			// disabled behind the shield): keep trying — GNOME cannot tell us
			// a lock from a user's "Stop Screen Sharing", and one attempt per
			// 30 s is cheap.
			const uint64_t d = leia_bg_recovery_attempt_failed(rec, dp_mono_ns());
			if (leia_bg_recovery_should_log(rec->attempts)) {
				U_LOG_W("leia_lnx_dp: capture re-create attempt %u failed (%s) — next attempt in %.0f s or "
				        "on session unlock",
				        rec->attempts, fail_why != NULL ? fail_why : "?", (double)d / 1e9);
			}
		} else if (created == NULL) {
			ldp->bg_create_declined = true; // silhouette intersection until the next activation
		} else if (dp_capture_wanted(ldp) && ldp->bg_capture == NULL) {
			ldp->bg_capture = created;
			if (rec->active) {
				ldp->bg_recovery_awaiting_frame = true;
				U_LOG_W("leia_lnx_dp: capture re-create attempt %u succeeded — waiting for its first trusted "
				        "frame",
				        rec->attempts);
			} else {
				U_LOG_W(
				    "leia_lnx_dp: desktop capture running — compose-under-capture once its first trusted "
				    "frame arrives");
			}
		} else {
			dp_capture_bury(ldp, created); // went idle while it was starting
		}
	}

	if (!dp_capture_wanted(ldp)) {
		if (ldp->bg_capture != NULL) {
			dp_capture_bury(ldp, ldp->bg_capture);
			ldp->bg_capture = NULL;
		}
		// Nothing stale is held over an idle period (see the lifecycle note).
		ldp->held_valid = false;
		ldp->held_in_use = false;
		if (rec->active) {
			// Nothing wants a capture any more; the next activation starts
			// one afresh, so the recovery (and its unlock watch) ends here.
			leia_bg_recovery_restored(rec);
			ldp->bg_recovery_awaiting_frame = false;
			leia_bg_capture_worker_watch_unlock(ldp->bg_worker, false);
		}
		return;
	}

	if (ldp->bg_capture == NULL && !ldp->bg_create_inflight && !ldp->bg_create_declined &&
	    dp_mono_ns() >= ldp->bg_capture_retry_ns && leia_bg_recovery_due(rec, dp_mono_ns())) {
		if (ldp->bg_worker == NULL) {
			ldp->bg_worker = leia_bg_capture_worker_create(ldp->vk);
		}
		if (ldp->bg_worker == NULL) {
			ldp->bg_create_declined = true;
			U_LOG_W("leia_lnx_dp: could not start the capture worker thread — silhouette intersection");
			return;
		}
		// Panel size is read HERE, on the frame thread, and passed along:
		// the weaver backend is not called from the worker.
		struct leiasr_lnx_display_info info;
		uint32_t pw = 0, ph = 0;
		if (leiasr_lnx_query_display_info(&info) && info.valid) {
			pw = info.pixel_width; // DEVICE px — the space present_origin lives in
			ph = info.pixel_height;
		}
		const bool recreate = leia_bg_recovery_attempt_posted(rec) != 0;
		leia_bg_capture_worker_request_create(ldp->bg_worker, pw, ph, recreate);
		ldp->bg_create_inflight = true;
	}
}

/*!
 * Copy the frame the live capture uploaded THIS frame into the held image
 * (#364). Recorded on the compose command buffer right after poll(), outside
 * any render pass; mutter records on damage only, so this runs only when the
 * desktop behind actually changed.
 */
static void
held_refresh(struct leia_dp_linux *ldp, VkCommandBuffer cmd)
{
	struct leia_bg_capture_upload up;
	if (!leia_bg_capture_linux_get_fresh_upload(ldp->bg_capture, &up) || up.width == 0 || up.height == 0) {
		return;
	}
	struct vk_bundle *vk = ldp->vk;
	if (ldp->held_image == VK_NULL_HANDLE || ldp->held_w != up.width || ldp->held_h != up.height ||
	    ldp->held_format != up.format) {
		held_release(ldp);
		VkExtent2D ext = {up.width, up.height};
		VkResult res = vk_create_image_simple(vk, ext, up.format,
		                                      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
		                                      &ldp->held_mem, &ldp->held_image);
		if (res != VK_SUCCESS) {
			U_LOG_E("leia_lnx_dp: held desktop image create failed: %d", res);
			held_release(ldp);
			return;
		}
		VkImageSubresourceRange sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		res = vk_create_view(vk, ldp->held_image, VK_IMAGE_VIEW_TYPE_2D, up.format, sub, &ldp->held_view);
		if (res != VK_SUCCESS) {
			U_LOG_E("leia_lnx_dp: held desktop view create failed: %d", res);
			held_release(ldp);
			return;
		}
		ldp->held_w = up.width;
		ldp->held_h = up.height;
		ldp->held_format = up.format;
	}

	// A fresh allocation is UNDEFINED; afterwards the copy is only ever left
	// in SHADER_READ_ONLY_OPTIMAL (held_valid tracks which).
	VkImageMemoryBarrier to_dst = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = ldp->held_valid ? VK_ACCESS_SHADER_READ_BIT : 0,
	    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .oldLayout = ldp->held_valid ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
	    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = ldp->held_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
	                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_dst);
	VkBufferImageCopy region = {
	    .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .imageExtent = {up.width, up.height, 1},
	};
	vk->vkCmdCopyBufferToImage(cmd, up.staging, ldp->held_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	VkImageMemoryBarrier to_read = to_dst;
	to_read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	to_read.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	to_read.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	to_read.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
	                         NULL, 0, NULL, 1, &to_read);
	ldp->held_cap_w = up.panel_device_w;
	ldp->held_cap_h = up.panel_device_h;
	ldp->held_valid = true;
	ldp->held_ns = dp_mono_ns();
}

/*!
 * The window's sub-rect of the held desktop, by the same mapping
 * leia_bg_capture_linux_poll uses. False when the window is off the panel.
 */
static bool
held_uv(const struct leia_dp_linux *ldp, uint32_t win_w, uint32_t win_h, float uv_origin[2], float uv_extent[2])
{
	const int32_t cap_w = (int32_t)ldp->held_cap_w;
	const int32_t cap_h = (int32_t)ldp->held_cap_h;
	const int32_t wx = ldp->present_origin_x;
	const int32_t wy = ldp->present_origin_y;
	uv_origin[0] = uv_origin[1] = 0.0f;
	uv_extent[0] = uv_extent[1] = 1.0f;
	if (cap_w <= 0 || cap_h <= 0 || win_w == 0 || win_h == 0) {
		return true;
	}
	if (wx >= cap_w || wy >= cap_h || wx + (int32_t)win_w <= 0 || wy + (int32_t)win_h <= 0) {
		return false;
	}
	uv_origin[0] = (float)wx / (float)cap_w;
	uv_origin[1] = (float)wy / (float)cap_h;
	uv_extent[0] = (float)win_w / (float)cap_w;
	uv_extent[1] = (float)win_h / (float)cap_h;
	return true;
}

// Composite the tiled atlas OVER the bound background into the opaque
// intermediate, and return the intermediate view for the weaver to interlace.
// Returns VK_NULL_HANDLE (→ caller weaves the raw atlas) when disabled, when no
// background is bound, or on any setup failure.
static VkImageView
compose_pre_weave(struct leia_dp_linux *ldp,
                  VkCommandBuffer cmd,
                  VkImageView atlas_view,
                  uint32_t atlas_w,
                  uint32_t atlas_h,
                  uint32_t tile_columns,
                  uint32_t tile_rows,
                  uint32_t win_w,
                  uint32_t win_h)
{
	struct vk_bundle *vk = ldp->vk;
	if (!dp_transparency_live(ldp)) {
		return VK_NULL_HANDLE;
	}
	if (ldp->bg_capture == NULL && ldp->bg2d_view == VK_NULL_HANDLE && !ldp->held_valid) {
		return VK_NULL_HANDLE; // no background source → weave the raw atlas
	}
	if (!compose_ensure_pipeline(ldp) || !compose_ensure_fill(ldp, atlas_w, atlas_h)) {
		return VK_NULL_HANDLE;
	}

	// Pick the background under the atlas (Windows-parity): the live desktop
	// (WS1 capture) when a frame is available, else the runtime's flattened
	// 2D-under backdrop. When BOTH are present the 2D-under composites OVER the
	// desktop (has_backdrop=1) — a flat 2D plane behind the woven 3D that still
	// reveals the desktop where it is transparent.
	float uv_origin[2] = {0.0f, 0.0f};
	float uv_extent[2] = {1.0f, 1.0f};
	VkImageView bg = VK_NULL_HANDLE;
	VkImageView backdrop = VK_NULL_HANDLE;
	// The panel moved or rescaled under the recorded area: re-create (at most
	// once a second). Both halves run on the capture worker, so the frame
	// thread never blocks on D-Bus; dp_capture_reconcile posts the new start.
	if (ldp->bg_capture != NULL && leia_bg_capture_linux_wants_restart(ldp->bg_capture) &&
	    dp_mono_ns() >= ldp->bg_capture_retry_ns) {
		dp_capture_bury(ldp, ldp->bg_capture);
		ldp->bg_capture = NULL;
		ldp->bg_create_declined = false;
		ldp->bg_capture_retry_ns = dp_mono_ns() + 1000000000ull;
		ldp->held_valid = false; // recorded under the old layout: wrong geometry now
	}
	if (ldp->bg_capture != NULL &&
	    leia_bg_capture_linux_poll(ldp->bg_capture, cmd, ldp->present_origin_x, ldp->present_origin_y,
	                               win_w, win_h, uv_origin, uv_extent)) {
		bg = leia_bg_capture_linux_get_view(ldp->bg_capture); // captured panel, poll'd UV sub-rect
		backdrop = ldp->bg2d_view;                            // may be NULL → gated off below
		ldp->composed_over_capture = true;
		held_refresh(ldp, cmd);
		if (ldp->held_in_use) {
			ldp->held_in_use = false;
			U_LOG_W("leia_lnx_dp: live captured desktop back — no longer composing over the held frame");
		}
		if (ldp->bg_recovery.active && ldp->bg_recovery_awaiting_frame) {
			U_LOG_W("leia_lnx_dp: capture restored after %.1f s (%u attempt%s)",
			        (double)(dp_mono_ns() - ldp->bg_recovery.lost_ns) / 1e9, ldp->bg_recovery.attempts,
			        ldp->bg_recovery.attempts == 1 ? "" : "s");
			leia_bg_recovery_restored(&ldp->bg_recovery);
			ldp->bg_recovery_awaiting_frame = false;
			leia_bg_capture_worker_watch_unlock(ldp->bg_worker, false);
		}
	} else if (ldp->held_valid && held_uv(ldp, win_w, win_h, uv_origin, uv_extent)) {
		// Live capture unusable this frame (#364): compose over the last
		// trusted desktop so the every-view punch rule — and with it the
		// app's own alpha edge — holds, rather than silhouette intersection.
		bg = ldp->held_view;
		backdrop = ldp->bg2d_view;
		ldp->composed_over_capture = true;
		if (!ldp->held_in_use) {
			ldp->held_in_use = true;
			U_LOG_W("leia_lnx_dp: live captured desktop unavailable — composing over the last captured "
			        "frame (%.1f s old) so the app's alpha edge is kept",
			        (double)(dp_mono_ns() - ldp->held_ns) / 1e9);
		}
	} else if (ldp->bg2d_view != VK_NULL_HANDLE) {
		bg = ldp->bg2d_view; // 2D-under is the background; already canvas-space (UV 0..1)
	}
	if (bg == VK_NULL_HANDLE) {
		return VK_NULL_HANDLE; // capture not ready and no backdrop this frame
	}
	const bool have_backdrop = (backdrop != VK_NULL_HANDLE);

	// Bind atlas (0) + background (1) + backdrop (2). The backdrop slot is bound
	// to a valid image even when unused (gated by has_backdrop) so the set is
	// always complete. atlas + backdrop arrive in SHADER_READ_ONLY_OPTIMAL
	// (compositor + set_background_2d contract); the captured desktop is
	// transitioned to SHADER_READ inside poll().
	VkDescriptorImageInfo atlas_info = {.sampler = ldp->compose_sampler,
	                                    .imageView = atlas_view,
	                                    .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
	VkDescriptorImageInfo bg_info = {.sampler = ldp->compose_sampler,
	                                 .imageView = bg,
	                                 .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
	VkDescriptorImageInfo bd_info = {.sampler = ldp->compose_sampler,
	                                 .imageView = have_backdrop ? backdrop : bg,
	                                 .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
	VkWriteDescriptorSet writes[3] = {
	    {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ldp->compose_set, .dstBinding = 0,
	     .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &atlas_info},
	    {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ldp->compose_set, .dstBinding = 1,
	     .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &bg_info},
	    {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ldp->compose_set, .dstBinding = 2,
	     .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &bd_info},
	};
	vk->vkUpdateDescriptorSets(vk->device, 3, writes, 0, NULL);

	// Intermediate UNDEFINED → COLOR_ATTACHMENT (contents fully overwritten).
	VkImageMemoryBarrier pre = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = 0,
	    .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	    .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = ldp->compose_fill_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
	                         0, NULL, 0, NULL, 1, &pre);

	VkRenderPassBeginInfo rpbi = {
	    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
	    .renderPass = ldp->compose_rp,
	    .framebuffer = ldp->compose_fill_fb,
	    .renderArea = {{0, 0}, {atlas_w, atlas_h}},
	};
	vk->vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
	vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ldp->compose_pipeline);
	vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ldp->compose_pipeline_layout, 0, 1,
	                            &ldp->compose_set, 0, NULL);

	struct leia_compose_push push = {0};
	// UV maps the app-window region onto the background: (0,0)-(1,1) for the
	// canvas-space 2D-under backdrop, or the poll'd window-on-monitor sub-rect
	// for the captured desktop.
	push.bg_uv_origin[0] = uv_origin[0];
	push.bg_uv_origin[1] = uv_origin[1];
	push.bg_uv_extent[0] = uv_extent[0];
	push.bg_uv_extent[1] = uv_extent[1];
	push.tile_count[0] = tile_columns;
	push.tile_count[1] = tile_rows;
	push.has_backdrop = have_backdrop ? 1u : 0u;
	// DXR_LEIA_BG_DEBUG=1: shader outputs the background ONLY (one-glance
	// "is the capture black?" check); the caller also skips the alpha-gate.
	push.debug_bg_only = dxr_leia_bg_debug() ? 1u : 0u;
	// Colour (compose_under_bg.frag header): the blend runs in linear light, so
	// the shader must know how each input is encoded. The atlas + 2D-under
	// backdrop are the runtime's, in its DECLARED encoding (runtime#1484); the
	// captured desktop is scanout bytes, sRGB-encoded.
	push.atlas_linear = ldp->atlas_linear ? 1u : 0u;
	push.bg_is_atlas_space = ldp->composed_over_capture ? 0u : 1u;
	vk->vkCmdPushConstants(cmd, ldp->compose_pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);

	VkViewport vp = {0.0f, 0.0f, (float)atlas_w, (float)atlas_h, 0.0f, 1.0f};
	VkRect2D sc = {{0, 0}, {atlas_w, atlas_h}};
	vk->vkCmdSetViewport(cmd, 0, 1, &vp);
	vk->vkCmdSetScissor(cmd, 0, 1, &sc);
	vk->vkCmdDraw(cmd, 3, 1, 0, 0);
	vk->vkCmdEndRenderPass(cmd);

	// Intermediate COLOR_ATTACHMENT → SHADER_READ for the weaver.
	VkImageMemoryBarrier post = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = ldp->compose_fill_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
	                         0, 0, NULL, 0, NULL, 1, &post);

	return ldp->compose_fill_view;
}


/*
 *
 * Post-weave alpha-gate (runtime#757).
 *
 * The srSDK weave flattens alpha to opaque. After it runs, sample the woven
 * output + the ORIGINAL atlas and punch alpha=0 so the compositor (mutter)
 * shows the live desktop through the holes; elsewhere keep the woven RGB
 * opaque. Two punch rules (alpha_gate.frag, push constant punch_any):
 *
 *  - SILHOUETTE INTERSECTION (default; no desktop capture running): punch
 *    where ANY view is transparent. Only pixels opaque in every view survive,
 *    so no pixel ever needs a background composed under it and nothing
 *    captured is used — the desktop behind is shown by mutter through genuine
 *    holes in our 32-bit ARGB window. This is the Windows chroma-key fallback's
 *    "silhouette intersection" (docs/chroma-key-overlay.md §Limits). COST: the
 *    visible silhouette is the intersection of the per-view silhouettes, so it
 *    shrinks by the disparity width at its edges — nothing at the display
 *    plane, a few pixels for content near it, more the further content sits in
 *    front of or behind it.
 *
 *  - COMPOSE-UNDER-CAPTURE (this frame's compose sampled a trusted,
 *    window-excluded capture): punch only where EVERY view is transparent; the
 *    fringe (some views transparent, some not) stays opaque and shows the
 *    captured desktop that compose_pre_weave baked in — no halo, no shrink.
 *    Correct because the capture excludes our own window (the DisplayXR GNOME
 *    Shell extension's CaptureExclusion1; leia_bg_capture_linux.h).
 * Ported from ../drv_leia (Windows), minus the #602
 * high-water-mark strip and the swapchain PRESENT_SRC layout — the Linux target
 * is a COLOR_ATTACHMENT the runtime presents. Shares no state with the compose
 * pass except the vk_bundle.
 *
 */

static void
ag_release(struct leia_dp_linux *ldp)
{
	struct vk_bundle *vk = ldp->vk;
	if (vk == NULL) {
		return;
	}
	for (uint32_t i = 0; i < ldp->ag_fbs_count; i++) {
		if (ldp->ag_fbs[i].fb != VK_NULL_HANDLE) {
			vk->vkDestroyFramebuffer(vk->device, ldp->ag_fbs[i].fb, NULL);
		}
		if (ldp->ag_fbs[i].view != VK_NULL_HANDLE) {
			vk->vkDestroyImageView(vk->device, ldp->ag_fbs[i].view, NULL);
		}
	}
	ldp->ag_fbs_count = 0;
	memset(ldp->ag_fbs, 0, sizeof(ldp->ag_fbs));
	if (ldp->ag_pipeline != VK_NULL_HANDLE) {
		vk->vkDestroyPipeline(vk->device, ldp->ag_pipeline, NULL);
	}
	if (ldp->ag_pipeline_layout != VK_NULL_HANDLE) {
		vk->vkDestroyPipelineLayout(vk->device, ldp->ag_pipeline_layout, NULL);
	}
	if (ldp->ag_desc_pool != VK_NULL_HANDLE) {
		vk->vkDestroyDescriptorPool(vk->device, ldp->ag_desc_pool, NULL);
	}
	if (ldp->ag_desc_layout != VK_NULL_HANDLE) {
		vk->vkDestroyDescriptorSetLayout(vk->device, ldp->ag_desc_layout, NULL);
	}
	if (ldp->ag_sampler != VK_NULL_HANDLE) {
		vk->vkDestroySampler(vk->device, ldp->ag_sampler, NULL);
	}
	if (ldp->ag_strip_view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, ldp->ag_strip_view, NULL);
	}
	if (ldp->ag_strip_image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, ldp->ag_strip_image, NULL);
	}
	if (ldp->ag_strip_mem != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, ldp->ag_strip_mem, NULL);
	}
	if (ldp->ag_rp != VK_NULL_HANDLE) {
		vk->vkDestroyRenderPass(vk->device, ldp->ag_rp, NULL);
	}
	ldp->ag_pipeline = VK_NULL_HANDLE;
	ldp->ag_pipeline_layout = VK_NULL_HANDLE;
	ldp->ag_desc_pool = VK_NULL_HANDLE;
	ldp->ag_desc_layout = VK_NULL_HANDLE;
	ldp->ag_sampler = VK_NULL_HANDLE;
	ldp->ag_strip_view = VK_NULL_HANDLE;
	ldp->ag_strip_image = VK_NULL_HANDLE;
	ldp->ag_strip_mem = VK_NULL_HANDLE;
	ldp->ag_rp = VK_NULL_HANDLE;
	ldp->ag_strip_w = 0;
	ldp->ag_strip_h = 0;
	ldp->ag_inited = false;
}

// Sampleable copy of the woven target (target format), sized (w, h).
static bool
ag_ensure_strip(struct leia_dp_linux *ldp, uint32_t w, uint32_t h)
{
	struct vk_bundle *vk = ldp->vk;
	if (ldp->ag_strip_image != VK_NULL_HANDLE && ldp->ag_strip_w == w && ldp->ag_strip_h == h) {
		return true;
	}
	if (ldp->ag_strip_view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, ldp->ag_strip_view, NULL);
		ldp->ag_strip_view = VK_NULL_HANDLE;
	}
	if (ldp->ag_strip_image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, ldp->ag_strip_image, NULL);
		ldp->ag_strip_image = VK_NULL_HANDLE;
	}
	if (ldp->ag_strip_mem != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, ldp->ag_strip_mem, NULL);
		ldp->ag_strip_mem = VK_NULL_HANDLE;
	}
	VkExtent2D ext = {w, h};
	VkResult res = vk_create_image_simple(vk, ext, ldp->ag_target_format,
	                                      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
	                                      &ldp->ag_strip_mem, &ldp->ag_strip_image);
	if (res != VK_SUCCESS) {
		U_LOG_E("leia_lnx_dp: alpha-gate strip image failed: %d", res);
		return false;
	}
	VkImageSubresourceRange sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	res = vk_create_view(vk, ldp->ag_strip_image, VK_IMAGE_VIEW_TYPE_2D, ldp->ag_target_format, sub, &ldp->ag_strip_view);
	if (res != VK_SUCCESS) {
		U_LOG_E("leia_lnx_dp: alpha-gate strip view failed: %d", res);
		return false;
	}
	ldp->ag_strip_w = w;
	ldp->ag_strip_h = h;
	return true;
}

// View + framebuffer for the target image (cached; the target rotates over the
// compositor's swapchain ring).
static VkFramebuffer
ag_get_fb(struct leia_dp_linux *ldp, VkImage target_image, uint32_t w, uint32_t h)
{
	struct vk_bundle *vk = ldp->vk;
	for (uint32_t i = 0; i < ldp->ag_fbs_count; i++) {
		if (ldp->ag_fbs[i].image == target_image && ldp->ag_fbs[i].w == w && ldp->ag_fbs[i].h == h) {
			return ldp->ag_fbs[i].fb;
		}
	}
	VkImageSubresourceRange sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	VkImageView view = VK_NULL_HANDLE;
	if (vk_create_view(vk, target_image, VK_IMAGE_VIEW_TYPE_2D, ldp->ag_target_format, sub, &view) != VK_SUCCESS) {
		return VK_NULL_HANDLE;
	}
	VkFramebufferCreateInfo fbi = {
	    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
	    .renderPass = ldp->ag_rp,
	    .attachmentCount = 1,
	    .pAttachments = &view,
	    .width = w,
	    .height = h,
	    .layers = 1,
	};
	VkFramebuffer fb = VK_NULL_HANDLE;
	if (vk->vkCreateFramebuffer(vk->device, &fbi, NULL, &fb) != VK_SUCCESS) {
		vk->vkDestroyImageView(vk->device, view, NULL);
		return VK_NULL_HANDLE;
	}
	if (ldp->ag_fbs_count >= 4) { // LRU-evict the oldest
		vk->vkDestroyFramebuffer(vk->device, ldp->ag_fbs[0].fb, NULL);
		vk->vkDestroyImageView(vk->device, ldp->ag_fbs[0].view, NULL);
		for (uint32_t i = 1; i < ldp->ag_fbs_count; i++) {
			ldp->ag_fbs[i - 1] = ldp->ag_fbs[i];
		}
		ldp->ag_fbs_count--;
	}
	uint32_t idx = ldp->ag_fbs_count++;
	ldp->ag_fbs[idx].image = target_image;
	ldp->ag_fbs[idx].view = view;
	ldp->ag_fbs[idx].fb = fb;
	ldp->ag_fbs[idx].w = w;
	ldp->ag_fbs[idx].h = h;
	return fb;
}

// Build the alpha-gate render pass + descriptor plumbing + pipeline. Idempotent
// (rebuilds if the target format changes).
static bool
ag_ensure_pipeline(struct leia_dp_linux *ldp, VkFormat target_format)
{
	if (ldp->ag_inited && ldp->ag_target_format == target_format) {
		return true;
	}
	if (ldp->ag_inited) {
		ag_release(ldp); // format changed — rebuild
	}
	struct vk_bundle *vk = ldp->vk;
	VkResult res;
	ldp->ag_target_format = target_format;

	// Render pass: write the target format, no load (the gate overwrites every
	// pixel), COLOR_ATTACHMENT in/out (the runtime owns present, contract R-W5).
	{
		VkAttachmentDescription att = {
		    .format = target_format,
		    .samples = VK_SAMPLE_COUNT_1_BIT,
		    .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
		    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
		    .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
		    .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
		    .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		    .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		};
		VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
		VkSubpassDescription sub = {
		    .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
		    .colorAttachmentCount = 1,
		    .pColorAttachments = &ref,
		};
		VkRenderPassCreateInfo rpi = {
		    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
		    .attachmentCount = 1,
		    .pAttachments = &att,
		    .subpassCount = 1,
		    .pSubpasses = &sub,
		};
		res = vk->vkCreateRenderPass(vk->device, &rpi, NULL, &ldp->ag_rp);
		if (res != VK_SUCCESS) {
			U_LOG_E("leia_lnx_dp: alpha-gate render pass failed: %d", res);
			return false;
		}
	}

	// 3-binding descriptor set: woven backbuffer copy (0) + original atlas (1) +
	// 2D-under backdrop (2, dummy when absent — gated by has_backdrop).
	{
		VkDescriptorSetLayoutBinding bs[3] = {
		    {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
		     .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT},
		    {.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
		     .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT},
		    {.binding = 2, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
		     .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT},
		};
		VkDescriptorSetLayoutCreateInfo ci = {
		    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = bs};
		res = vk->vkCreateDescriptorSetLayout(vk->device, &ci, NULL, &ldp->ag_desc_layout);
		if (res != VK_SUCCESS) {
			U_LOG_E("leia_lnx_dp: alpha-gate desc layout failed: %d", res);
			return false;
		}
	}

	// Push constants: uvec2 tile_count + uint has_backdrop + uint punch_any + vec2
	// strip_uv_scale + vec2 canvas_px = 32 bytes (matches alpha_gate.frag).
	{
		VkPushConstantRange pc = {.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT, .offset = 0, .size = 32};
		VkPipelineLayoutCreateInfo pli = {
		    .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
		    .setLayoutCount = 1,
		    .pSetLayouts = &ldp->ag_desc_layout,
		    .pushConstantRangeCount = 1,
		    .pPushConstantRanges = &pc,
		};
		res = vk->vkCreatePipelineLayout(vk->device, &pli, NULL, &ldp->ag_pipeline_layout);
		if (res != VK_SUCCESS) {
			U_LOG_E("leia_lnx_dp: alpha-gate pipeline layout failed: %d", res);
			return false;
		}
	}

	res = vk_create_sampler(vk, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, &ldp->ag_sampler);
	if (res != VK_SUCCESS) {
		U_LOG_E("leia_lnx_dp: alpha-gate sampler failed: %d", res);
		return false;
	}

	{
		VkDescriptorPoolSize size = {.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 3};
		VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
		                                  .maxSets = 1,
		                                  .poolSizeCount = 1,
		                                  .pPoolSizes = &size};
		res = vk->vkCreateDescriptorPool(vk->device, &dpi, NULL, &ldp->ag_desc_pool);
		if (res != VK_SUCCESS) {
			U_LOG_E("leia_lnx_dp: alpha-gate desc pool failed: %d", res);
			return false;
		}
		VkDescriptorSetAllocateInfo ai = {
		    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
		    .descriptorPool = ldp->ag_desc_pool,
		    .descriptorSetCount = 1,
		    .pSetLayouts = &ldp->ag_desc_layout,
		};
		res = vk->vkAllocateDescriptorSets(vk->device, &ai, &ldp->ag_set);
		if (res != VK_SUCCESS) {
			U_LOG_E("leia_lnx_dp: alpha-gate desc set alloc failed: %d", res);
			return false;
		}
	}

	// Pipeline (fullscreen triangle + alpha_gate, against ag_rp).
	VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
	VkShaderModuleCreateInfo vsi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
	                                .codeSize = sizeof(shaders_fullscreen_tri_vert),
	                                .pCode = shaders_fullscreen_tri_vert};
	res = vk->vkCreateShaderModule(vk->device, &vsi, NULL, &vs);
	if (res != VK_SUCCESS) {
		U_LOG_E("leia_lnx_dp: alpha-gate vs failed: %d", res);
		return false;
	}
	VkShaderModuleCreateInfo fsi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
	                                .codeSize = sizeof(shaders_alpha_gate_frag),
	                                .pCode = shaders_alpha_gate_frag};
	res = vk->vkCreateShaderModule(vk->device, &fsi, NULL, &fs);
	if (res != VK_SUCCESS) {
		U_LOG_E("leia_lnx_dp: alpha-gate fs failed: %d", res);
		vk->vkDestroyShaderModule(vk->device, vs, NULL);
		return false;
	}

	VkPipelineVertexInputStateCreateInfo vi = {.sType =
	                                               VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	VkPipelineInputAssemblyStateCreateInfo ia = {.sType =
	                                                 VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
	                                             .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
	VkPipelineViewportStateCreateInfo vps = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
	                                         .viewportCount = 1,
	                                         .scissorCount = 1};
	VkPipelineRasterizationStateCreateInfo rs = {.sType =
	                                                 VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
	                                             .polygonMode = VK_POLYGON_MODE_FILL,
	                                             .cullMode = VK_CULL_MODE_NONE,
	                                             .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
	                                             .lineWidth = 1.0f};
	VkPipelineMultisampleStateCreateInfo ms = {.sType =
	                                               VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
	                                           .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
	VkPipelineColorBlendAttachmentState ba = {.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
	                                                            VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT};
	VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
	                                          .attachmentCount = 1,
	                                          .pAttachments = &ba};
	VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
	VkPipelineDynamicStateCreateInfo dynstate = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
	                                             .dynamicStateCount = 2,
	                                             .pDynamicStates = dyn};
	VkPipelineShaderStageCreateInfo stages[2] = {
	    {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
	     .stage = VK_SHADER_STAGE_VERTEX_BIT,
	     .module = vs,
	     .pName = "main"},
	    {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
	     .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
	     .module = fs,
	     .pName = "main"},
	};
	VkGraphicsPipelineCreateInfo pi = {
	    .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
	    .stageCount = 2,
	    .pStages = stages,
	    .pVertexInputState = &vi,
	    .pInputAssemblyState = &ia,
	    .pViewportState = &vps,
	    .pRasterizationState = &rs,
	    .pMultisampleState = &ms,
	    .pColorBlendState = &cb,
	    .pDynamicState = &dynstate,
	    .layout = ldp->ag_pipeline_layout,
	    .renderPass = ldp->ag_rp,
	    .subpass = 0,
	};
	res = vk->vkCreateGraphicsPipelines(vk->device, VK_NULL_HANDLE, 1, &pi, NULL, &ldp->ag_pipeline);
	vk->vkDestroyShaderModule(vk->device, fs, NULL);
	vk->vkDestroyShaderModule(vk->device, vs, NULL);
	if (res != VK_SUCCESS) {
		U_LOG_E("leia_lnx_dp: alpha-gate pipeline failed: %d", res);
		return false;
	}

	ldp->ag_inited = true;
	U_LOG_W("leia_lnx_dp: post-weave alpha-gate initialized");
	return true;
}

// Post-weave: copy the woven target to a sampleable strip, then render the gate
// back into the target — punching alpha=0 where every view's ORIGINAL atlas was
// transparent (→ live desktop), keeping woven RGB opaque elsewhere. The target
// enters and leaves in COLOR_ATTACHMENT_OPTIMAL (contract R-W5).
static void
alpha_gate_run(struct leia_dp_linux *ldp,
               VkCommandBuffer cmd,
               VkImage target_image,
               VkImageView atlas_view,
               VkFormat target_format,
               uint32_t w,
               uint32_t h,
               uint32_t tile_columns,
               uint32_t tile_rows)
{
	struct vk_bundle *vk = ldp->vk;
	if (!dp_transparency_live(ldp) || target_image == VK_NULL_HANDLE || atlas_view == VK_NULL_HANDLE) {
		return;
	}
	if (!ag_ensure_pipeline(ldp, target_format)) {
		return;
	}
	if (!ag_ensure_strip(ldp, w, h)) {
		return;
	}
	VkFramebuffer fb = ag_get_fb(ldp, target_image, w, h);
	if (fb == VK_NULL_HANDLE) {
		return;
	}

	// Descriptors: 0 = strip (woven copy), 1 = atlas (original), 2 = backdrop
	// (dummy = strip; gated by has_backdrop=0 — no 2D-under on Linux yet).
	VkDescriptorImageInfo infos[3] = {
	    {.sampler = ldp->ag_sampler, .imageView = ldp->ag_strip_view,
	     .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
	    {.sampler = ldp->ag_sampler, .imageView = atlas_view,
	     .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
	    {.sampler = ldp->ag_sampler, .imageView = ldp->ag_strip_view,
	     .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
	};
	VkWriteDescriptorSet writes[3];
	for (uint32_t i = 0; i < 3; i++) {
		writes[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
		                                   .dstSet = ldp->ag_set,
		                                   .dstBinding = i,
		                                   .descriptorCount = 1,
		                                   .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		                                   .pImageInfo = &infos[i]};
	}
	vk->vkUpdateDescriptorSets(vk->device, 3, writes, 0, NULL);

	// target COLOR_ATTACHMENT → TRANSFER_SRC; strip UNDEFINED → TRANSFER_DST.
	VkImageMemoryBarrier pre[2] = {
	    {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	     .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	     .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
	     .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	     .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	     .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	     .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	     .image = target_image,
	     .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
	    {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	     .srcAccessMask = 0,
	     .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	     .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	     .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	     .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	     .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	     .image = ldp->ag_strip_image,
	     .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
	                         NULL, 0, NULL, 2, pre);

	VkImageCopy region = {
	    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .extent = {w, h, 1},
	};
	vk->vkCmdCopyImage(cmd, target_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ldp->ag_strip_image,
	                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

	// target TRANSFER_SRC → COLOR_ATTACHMENT (gate draws into it); strip
	// TRANSFER_DST → SHADER_READ.
	VkImageMemoryBarrier mid[2] = {
	    {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	     .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
	     .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	     .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	     .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	     .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	     .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	     .image = target_image,
	     .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
	    {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	     .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	     .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
	     .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	     .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	     .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	     .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	     .image = ldp->ag_strip_image,
	     .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
	                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
	                         0, NULL, 0, NULL, 2, mid);

	VkRenderPassBeginInfo rpbi = {
	    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
	    .renderPass = ldp->ag_rp,
	    .framebuffer = fb,
	    .renderArea = {{0, 0}, {w, h}},
	};
	vk->vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
	vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ldp->ag_pipeline);
	vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ldp->ag_pipeline_layout, 0, 1, &ldp->ag_set, 0,
	                            NULL);

	struct
	{
		uint32_t tile_count[2];
		uint32_t has_backdrop;
		uint32_t punch_any; //!< 1 = punch where ANY view is transparent
		float strip_uv_scale[2];
		float canvas_px[2]; //!< gate viewport size in px (exact-texel read when a tile is 1:1)
	} push = {0};
	push.tile_count[0] = tile_columns;
	push.tile_count[1] = tile_rows;
	push.has_backdrop = 0u;    // no 2D-under backdrop on Linux yet
	// Silhouette intersection unless THIS frame's compose filled the fringe
	// with a trusted captured desktop (see the section comment above). Keyed
	// per frame, not on the capture object: a capture that exists but is
	// distrusted (lock screen, no frame yet, window off the panel) composed
	// nothing, and the every-view rule would then weave a background-less
	// fringe — the halo.
	push.punch_any = ldp->composed_over_capture ? 0u : 1u;
	push.strip_uv_scale[0] = 1.0f; // strip sized exactly (w,h) — no high-water-mark
	push.strip_uv_scale[1] = 1.0f;
	push.canvas_px[0] = (float)w;
	push.canvas_px[1] = (float)h;
	vk->vkCmdPushConstants(cmd, ldp->ag_pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);

	VkViewport vp = {0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
	VkRect2D sc = {{0, 0}, {w, h}};
	vk->vkCmdSetViewport(cmd, 0, 1, &vp);
	vk->vkCmdSetScissor(cmd, 0, 1, &sc);
	vk->vkCmdDraw(cmd, 3, 1, 0, 0);
	vk->vkCmdEndRenderPass(cmd);
}


/*
 *
 * 2D path: honour a LINEAR atlas handoff (issue #278, sibling of #276).
 *
 * The 1x1 path presents without the weaver, by vkCmdBlitImage. A blit converts
 * between the two images' creation formats and nothing else: UNORM source ->
 * UNORM target stores the bytes verbatim, UNORM source -> `_SRGB` target
 * encodes them. So when the runtime declares the atlas LINEAR (ADR-021,
 * set_atlas_encoding) the blit is already right into an `_SRGB` target and
 * shows linear values un-encoded (gamma-dark) into a UNORM one — the case this
 * section covers. ENCODED never enters it, so the ENCODED blit is untouched.
 *
 * The swapchain image is not MUTABLE_FORMAT (the runtime creates it without
 * VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR), and a blit ignores views anyway,
 * so we cannot "blit into an _SRGB view of the target". Instead: blit into a
 * DP-owned image of the target's `_SRGB` sibling format (the hardware applies
 * the standard sRGB OETF on write, alpha untouched, filtering done on the
 * linear values), then vkCmdCopyImage it into the target — a copy between
 * size-compatible formats moves bits and never converts.
 *
 */

static bool
flat_format_is_srgb(VkFormat format)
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

//! The `_SRGB` format with the same texel layout as @p format, or UNDEFINED.
static VkFormat
flat_srgb_sibling(VkFormat format)
{
	switch (format) {
	case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;
	case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB;
	case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return VK_FORMAT_A8B8G8R8_SRGB_PACK32;
	default: return VK_FORMAT_UNDEFINED;
	}
}

static void
flat_enc_release(struct leia_dp_linux *ldp)
{
	struct vk_bundle *vk = ldp->vk;
	if (vk == NULL) {
		return;
	}
	if (ldp->flat_enc_image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, ldp->flat_enc_image, NULL);
	}
	if (ldp->flat_enc_mem != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, ldp->flat_enc_mem, NULL);
	}
	ldp->flat_enc_image = VK_NULL_HANDLE;
	ldp->flat_enc_mem = VK_NULL_HANDLE;
	ldp->flat_enc_w = 0;
	ldp->flat_enc_h = 0;
	ldp->flat_enc_format = VK_FORMAT_UNDEFINED;
}

/*!
 * The `_SRGB` intermediate for a LINEAR 2D frame into @p target_format, sized
 * (w, h), or VK_NULL_HANDLE when the target has no 8-bit `_SRGB` sibling or the
 * device cannot blit into it — the caller then keeps the plain blit (the
 * pre-#278 behaviour) and one WARN says so.
 */
static VkImage
flat_enc_ensure(struct leia_dp_linux *ldp, VkFormat target_format, uint32_t w, uint32_t h)
{
	struct vk_bundle *vk = ldp->vk;
	const VkFormat srgb = flat_srgb_sibling(target_format);
	if (srgb == VK_FORMAT_UNDEFINED) {
		return VK_NULL_HANDLE;
	}
	if (ldp->flat_enc_image != VK_NULL_HANDLE && ldp->flat_enc_format == srgb && ldp->flat_enc_w == w &&
	    ldp->flat_enc_h == h) {
		return ldp->flat_enc_image;
	}
	VkFormatProperties props = {0};
	vk->vkGetPhysicalDeviceFormatProperties(vk->physical_device, srgb, &props);
	if ((props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) == 0) {
		return VK_NULL_HANDLE;
	}
	// Same pattern as ag_ensure_strip: a size change means the compositor
	// recreated its target, so the previous frame's use of this image is done.
	flat_enc_release(ldp);
	VkExtent2D ext = {w, h};
	VkResult res = vk_create_image_simple(vk, ext, srgb,
	                                      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
	                                      &ldp->flat_enc_mem, &ldp->flat_enc_image);
	if (res != VK_SUCCESS) {
		U_LOG_E("leia_lnx_dp: 2D encode intermediate (%ux%u, format %d) failed: %d", w, h, srgb, res);
		flat_enc_release(ldp);
		return VK_NULL_HANDLE;
	}
	ldp->flat_enc_format = srgb;
	ldp->flat_enc_w = w;
	ldp->flat_enc_h = h;
	// #280: the first activation is a lifecycle event (WARN); every later
	// reallocation follows a target resize — a live window drag produced 51 of
	// them — so it is INFO.
	if (!ldp->flat_enc_announced) {
		ldp->flat_enc_announced = true;
		U_LOG_W("leia_lnx_dp: 2D path encodes the LINEAR atlas via a %ux%u _SRGB intermediate "
		        "(target format %d); later resizes log at INFO",
		        w, h, target_format);
	} else {
		U_LOG_I("leia_lnx_dp: 2D encode intermediate reallocated at %ux%u (target format %d)", w, h,
		        target_format);
	}
	return ldp->flat_enc_image;
}

/*!
 * Blit + copy for a LINEAR atlas into a non-sRGB target. Expects the atlas in
 * TRANSFER_SRC_OPTIMAL and the target in TRANSFER_DST_OPTIMAL (the caller's
 * barriers, shared with the plain blit), leaves both there.
 */
static void
flat_enc_blit_copy(struct leia_dp_linux *ldp,
                   VkCommandBuffer cmd,
                   VkImage atlas_image,
                   const VkImageBlit *blit,
                   VkImage enc_image,
                   VkImage target_image,
                   VkRect2D rect)
{
	struct vk_bundle *vk = ldp->vk;

	// Discard last frame's contents (fully overwritten) and order after its copy.
	VkImageMemoryBarrier to_dst = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = 0,
	    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = enc_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0,
	                         NULL, 1, &to_dst);

	// UNORM -> _SRGB: the blit filters the linear values, then encodes on write.
	vk->vkCmdBlitImage(cmd, atlas_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, enc_image,
	                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, blit, VK_FILTER_LINEAR);

	VkImageMemoryBarrier to_src = to_dst;
	to_src.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	to_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	to_src.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0,
	                         NULL, 1, &to_src);

	// _SRGB -> UNORM sibling: same texel block, so the copy moves the encoded
	// bytes as they are.
	VkImageCopy region = {
	    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .srcOffset = {rect.offset.x, rect.offset.y, 0},
	    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .dstOffset = {rect.offset.x, rect.offset.y, 0},
	    .extent = {rect.extent.width, rect.extent.height, 1},
	};
	vk->vkCmdCopyImage(cmd, enc_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target_image,
	                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
}

/*!
 * Issue #280: hand the target back in PRESENT_SRC_KHR.
 *
 * That is the layout contract the runtime's vk_native compositor holds a
 * command-recording DP to: after process_atlas it declares PRESENT_SRC_KHR as
 * the oldLayout of every post-weave overlay (off-panel 2D bands, Local2D/zones
 * composite, HUD) and presents without a transition of its own ("Render pass
 * finalLayout handles transition to PRESENT_SRC_KHR"). sim_display meets it
 * with finalLayout = PRESENT_SRC_KHR; the Windows Leia DP with an explicit
 * barrier after the weave (runtime#879). This DP left the target in
 * COLOR_ATTACHMENT_OPTIMAL, which validation reported as
 * VUID-VkPresentInfoKHR-pImageIndices-01430 at present and
 * VUID-VkImageMemoryBarrier-oldLayout-01197 on the runtime's first overlay.
 *
 * Every weave-path producer (our render pass, the SDK's own pass in the
 * DXR_LEIA_SR_FB_SDK mode, the passthrough blit, the alpha-gate) ends in
 * COLOR_ATTACHMENT_OPTIMAL, and the runtime's pre-weave barrier puts the target
 * there before process_atlas, so an early-out inside the backend leaves it
 * there too. The destination scope covers the runtime's overlays (colour
 * attachment and transfer); the present itself is ordered by the submit.
 */
static void
dp_target_to_present(struct leia_dp_linux *ldp, VkCommandBuffer cmd, VkImage target_image)
{
	struct vk_bundle *vk = ldp->vk;
	VkImageMemoryBarrier to_present = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
	                     VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = target_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
	                         NULL, 0, NULL, 1, &to_present);
}


/*
 *
 * Vtable callbacks.
 *
 */

static void
leia_lnx_dp_process_atlas(struct xrt_display_processor *xdp,
                          VkCommandBuffer cmd_buffer,
                          VkImage_XDP atlas_image,
                          VkImageView atlas_view,
                          uint32_t view_width,
                          uint32_t view_height,
                          uint32_t tile_columns,
                          uint32_t tile_rows,
                          VkFormat_XDP view_format,
                          VkFramebuffer target_fb,
                          VkImage_XDP target_image,
                          uint32_t target_width,
                          uint32_t target_height,
                          VkFormat_XDP target_format,
                          int32_t canvas_offset_x,
                          int32_t canvas_offset_y,
                          uint32_t canvas_width,
                          uint32_t canvas_height)
{
	struct leia_dp_linux *ldp = leia_dp_linux(xdp);
	struct vk_bundle *vk = ldp->vk;

	// 2D under the lens (ADR-027 Amendment): the over-layer applies to THIS
	// call only. Taken here, before any early return, so it never leaks.
	const VkImageView overlay_view = ldp->overlay_view;
	const VkFormat overlay_format = ldp->overlay_format;
	const uint32_t overlay_w = ldp->overlay_w;
	const uint32_t overlay_h = ldp->overlay_h;
	const bool overlay_unchanged = ldp->overlay_unchanged;
	const float overlay_filter_strength = ldp->overlay_filter_strength;
	ldp->overlay_view = VK_NULL_HANDLE;
	ldp->overlay_unchanged = false;
	ldp->overlay_filter_strength = -1.0f;

	// Lazy transparency: adopt a capture the worker finished starting, stop
	// one that is no longer wanted, age the ones waiting on the GPU.
	dp_capture_reconcile(ldp, /*age_graveyard=*/true);

	// The zone mask's asynchronous read: its collector thread casts results;
	// here only the hold-expiry tick, or (no collector thread) the collection
	// itself. Never waits.
	zone_reads_poll(ldp);

	// Multi-screen M4: a SEGMENT DP (created for one screen) writes only its
	// canvas — a sibling DP may already have woven the rest of the target
	// this frame. The canvas is clamped to the target (a rect outside it is
	// nothing any weaver can honour). A plain-factory DP keeps today's
	// behaviour exactly: segment_confined stays false.
	VkRect2D out_rect = {.offset = {0, 0}, .extent = {target_width, target_height}};
	bool segment_confined = false;
	if (ldp->screen_bound && canvas_width != 0 && canvas_height != 0) {
		int64_t x0 = canvas_offset_x, y0 = canvas_offset_y;
		int64_t x1 = x0 + canvas_width, y1 = y0 + canvas_height;
		x0 = x0 < 0 ? 0 : x0;
		y0 = y0 < 0 ? 0 : y0;
		x1 = x1 > (int64_t)target_width ? (int64_t)target_width : x1;
		y1 = y1 > (int64_t)target_height ? (int64_t)target_height : y1;
		if (x1 <= x0 || y1 <= y0) {
			// Nothing of the canvas is on the target: write nothing, but
			// leave the target in the layout every DP hands back (#280).
			if (target_image != (VkImage_XDP)0) {
				dp_target_to_present(ldp, cmd_buffer, (VkImage)target_image);
			}
			return;
		}
		out_rect.offset.x = (int32_t)x0;
		out_rect.offset.y = (int32_t)y0;
		out_rect.extent.width = (uint32_t)(x1 - x0);
		out_rect.extent.height = (uint32_t)(y1 - y0);
		segment_confined =
		    !(x0 == 0 && y0 == 0 && (uint32_t)x1 == target_width && (uint32_t)y1 == target_height);
	}

	// runtime#542: atlas processing follows the CONTENT, not the lens —
	// the grid the runtime packed decides weave vs flat blit. One exception,
	// the display processor's own decision: while it holds the lens off (no
	// live instance votes 3D, leiasr_lnx_lens_held_2d), a weave would show
	// the interlace pattern on a flat panel, so every frame takes the flat
	// path below (the first view across the whole canvas). Votes and masks
	// keep coming in meanwhile, so the first 3D vote turns the lens on and
	// this frame's successor weaves again. A frame whose 2D over-layer this DP
	// already accepted (set_overlay_2d saw the lens on) weaves: the flip shows
	// one frame later rather than losing the layer.
	const bool lens_flat = overlay_view == VK_NULL_HANDLE && ldp->sr != NULL && leiasr_lnx_lens_held_2d(ldp->sr);
	if (lens_flat != ldp->lens_flat_logged) {
		ldp->lens_flat_logged = lens_flat;
		U_LOG_W("leia_lnx_dp: %s", lens_flat ? "lens held off — flat picture (first view, no weave)"
		                                     : "lens no longer held off — weaving again");
	}
	ldp->view_count = (tile_columns * tile_rows > 1) ? tile_columns * tile_rows : 1;
	ldp->last_tile_columns = tile_columns;
	ldp->last_tile_rows = tile_rows;

	// set_overlay_2d already told the runtime we would composite this layer,
	// so a frame that cannot weave it loses it once (logged once). The checks
	// mirror set_overlay_2d's, re-made against THIS frame.
	VkImageView compose_view = VK_NULL_HANDLE;
	if (overlay_view != VK_NULL_HANDLE) {
		const uint32_t vp_w = canvas_width != 0 ? canvas_width : target_width;
		const uint32_t vp_h = canvas_height != 0 ? canvas_height : target_height;
		const char *why = NULL;
		if (ldp->flat_only || tile_columns != 2 || tile_rows != 1 || target_image == (VkImage_XDP)0) {
			why = "this frame is not a 2x1 weave";
		} else if (overlay_w != vp_w || overlay_h != vp_h) {
			why = "layer size != weave viewport";
		} else if (dp_transparency_live(ldp)) {
			why = "transparency went live (the alpha-gate would punch the layer out)";
		} else {
			compose_view = overlay_view;
		}
		if (why != NULL && !ldp->overlay_lost_logged) {
			ldp->overlay_lost_logged = true;
			U_LOG_W("leia_lnx_dp: 2D over-layer accepted but not composited: %s — dropped this frame "
			        "(logged once)",
			        why);
		}
	}

	// Single-view content: bypass the weaver, blit atlas content to target
	// (same convention as the Windows DP's 2D path). A flat-only segment DP
	// (review 3), and any DP while the lens is held off, takes this path for
	// every frame: the blit's source is the first view tile, i.e. the left
	// eye, shown flat across the whole canvas.
	if ((ldp->view_count == 1 || ldp->flat_only || lens_flat) && target_image != (VkImage_XDP)0) {
		VkImageMemoryBarrier pre[2] = {
		    {
		        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		        .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
		        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
		        .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		        .image = (VkImage)atlas_image,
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
		        .image = (VkImage)target_image,
		        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
		    },
		};
		vk->vkCmdPipelineBarrier(
		    cmd_buffer, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		    VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, pre);

		VkImageBlit blit = {
		    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
		    .srcOffsets = {{0, 0, 0}, {(int32_t)view_width, (int32_t)view_height, 1}},
		    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
		    // The whole target, or (segment DP) just its canvas.
		    .dstOffsets = {{out_rect.offset.x, out_rect.offset.y, 0},
		                   {out_rect.offset.x + (int32_t)out_rect.extent.width,
		                    out_rect.offset.y + (int32_t)out_rect.extent.height, 1}},
		};
		// Issue #278: the declared encoding is read per frame (set_atlas_encoding
		// runs before every process_atlas). A LINEAR atlas into a target that
		// does not encode on store goes through the _SRGB intermediate; every
		// other case — including all ENCODED frames — is the plain blit, as before.
		VkImage enc_image = VK_NULL_HANDLE;
		if (ldp->atlas_linear && !flat_format_is_srgb((VkFormat)target_format)) {
			enc_image = flat_enc_ensure(ldp, (VkFormat)target_format, target_width, target_height);
			if (enc_image == VK_NULL_HANDLE && !ldp->flat_enc_warned) {
				U_LOG_W("leia_lnx_dp: LINEAR atlas into target format %d with no blittable 8-bit _SRGB "
				        "sibling — 2D shows it un-encoded (issue #278)",
				        (int)target_format);
				ldp->flat_enc_warned = true;
			}
		}
		if (enc_image != VK_NULL_HANDLE) {
			flat_enc_blit_copy(ldp, cmd_buffer, (VkImage)atlas_image, &blit, enc_image,
			                   (VkImage)target_image, out_rect);
		} else {
			vk->vkCmdBlitImage(cmd_buffer, (VkImage)atlas_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			                   (VkImage)target_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
			                   VK_FILTER_LINEAR);
		}

		VkImageMemoryBarrier post[2] = {
		    {
		        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		        .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
		        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
		        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		        .image = (VkImage)atlas_image,
		        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
		    },
		    {
		        // #280: straight to PRESENT_SRC_KHR — see dp_target_to_present.
		        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
		        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
		                         VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
		        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		        .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
		        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		        .image = (VkImage)target_image,
		        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
		    },
		};
		vk->vkCmdPipelineBarrier(cmd_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
		                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
		                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		                         0, 0, NULL, 0, NULL, 2, post);
		return;
	}

	// Transparency (runtime#757): the weaver flattens alpha, so composite the
	// atlas OVER the bound background into an opaque intermediate FIRST and weave
	// that. No-op (returns NULL) unless transparency is enabled and a background
	// is bound — then the raw atlas is woven as before. The intermediate is
	// R8G8B8A8_UNORM, so the weave input format is overridden to match.
	ldp->composed_over_capture = false; // set by compose_pre_weave when it samples the capture
	VkImage weave_atlas_image = (VkImage)atlas_image;
	VkImageView weave_atlas_view = (VkImageView)atlas_view;
	VkFormat weave_view_format = (VkFormat)view_format;
	VkImageView composed = compose_pre_weave(ldp, cmd_buffer, (VkImageView)atlas_view, view_width * tile_columns,
	                                         view_height * tile_rows, tile_columns, tile_rows,
	                                         target_width, target_height);
	if (composed != VK_NULL_HANDLE) {
		weave_atlas_image = ldp->compose_fill_image;
		weave_atlas_view = composed;
		weave_view_format = VK_FORMAT_R8G8B8A8_UNORM;
	}

	// Multi-view: hand the whole tiled atlas to the backend (contract R-W4:
	// one atlas image + explicit grid). The atlas is guaranteed content-sized
	// by the compositor's crop-blit (ADR-030).
	struct leiasr_lnx_weave_input input = {
	    .atlas_image = weave_atlas_image,
	    .atlas_view = weave_atlas_view,
	    .view_width = view_width,
	    .view_height = view_height,
	    .view_format = weave_view_format,
	    .tile_columns = tile_columns,
	    .tile_rows = tile_rows,
	    /* The handle app already renders a right-side-up atlas into the swapchain
	     * (GL-Y-up projection + Vulkan negative-height viewport), and the srSDK
	     * weaver samples it in the same convention — so NO extra weave-side flip.
	     * (An earlier y_flip=true here double-flipped: the scene showed the floor
	     * above the cube. If a future producer supplies a bottom-up atlas, gate
	     * this per-input rather than hardcoding.) */
	    .y_flip = false,
	    // ADR-027 Amendment: the runtime's 2D over-layer, composited and
	    // lens-filtered by the weaver (VK_NULL_HANDLE = none).
	    .compose_view = compose_view,
	    .compose_format = overlay_format,
	    .compose_unchanged = overlay_unchanged,
	    .compose_strength = overlay_filter_strength,
	};
	struct leiasr_lnx_weave_output output = {
	    .framebuffer = (VkFramebuffer)target_fb,
	    .image = (VkImage)target_image,
	    .width = target_width,
	    .height = target_height,
	    .format = (VkFormat)target_format,
	    .confine_to_viewport = segment_confined,
	};

	// Viewport and phase origin decoupled (contract R-W7): the woven pixels
	// land in the canvas rect; the lens phase anchors at the canvas position
	// on the panel. Zero canvas = full target (display-scoped weaving).
	VkRect2D viewport = {
	    .offset = {canvas_offset_x, canvas_offset_y},
	    .extent = {canvas_width != 0 ? canvas_width : target_width,
	               canvas_height != 0 ? canvas_height : target_height},
	};
	if (segment_confined) {
		// The clamped canvas: a render area must lie inside the framebuffer.
		viewport = out_rect;
	}
	// Windowed weaving (runtime#757 / LeiaSR#85): the phase origin is the app
	// WINDOW's panel-relative top-left (pushed by the compositor via
	// set_present_origin; 0,0 = display-scoped default). The weave adds the
	// viewport (canvas) offset on top — phase = present_origin + canvas_offset —
	// so this must carry the window term ONLY, not the canvas offset (which the
	// `viewport` above already supplies), or the two would double-count.
	struct leiasr_lnx_phase_origin phase = {
	    .x = ldp->present_origin_x,
	    .y = ldp->present_origin_y,
	};

	leiasr_lnx_weave(ldp->sr, cmd_buffer, &input, &output, viewport, phase);

	// Post-weave alpha-gate (runtime#757): the weave flattened alpha to opaque,
	// so re-punch alpha=0 where the ORIGINAL atlas was transparent — in EVERY
	// view when compose_pre_weave baked a trusted captured desktop into the
	// de-occlusion band this frame, else in ANY view (silhouette intersection). Pass the ORIGINAL atlas_view (pre-compose) — that carries the app's
	// per-view alpha the gate keys on.
	if (segment_confined && dp_transparency_live(ldp)) {
		// The alpha-gate re-punches the WHOLE target from the atlas; on a
		// segment it would punch the sibling segments too. A transparent
		// window spanning screens stays opaque on this one (multi-screen M4).
		if (!ldp->segment_alpha_gate_logged) {
			ldp->segment_alpha_gate_logged = true;
			U_LOG_W(
			    "leia_lnx_dp: segment DP with transparency — post-weave alpha-gate skipped (it is "
			    "whole-target); this segment presents opaque (logged once)");
		}
	} else if (dp_transparency_live(ldp) && target_image != (VkImage_XDP)0 && !dxr_leia_bg_debug()) {
		alpha_gate_run(ldp, cmd_buffer, (VkImage)target_image, (VkImageView)atlas_view,
		               (VkFormat)target_format, target_width, target_height, tile_columns, tile_rows);
	}

	// #280: last, after every writer on this path (weave, alpha-gate).
	if (target_image != (VkImage_XDP)0) {
		dp_target_to_present(ldp, cmd_buffer, (VkImage)target_image);
	}
}

static bool
leia_lnx_dp_get_predicted_eye_positions(struct xrt_display_processor *xdp, struct xrt_eye_positions *out_eye_pos)
{
	struct leia_dp_linux *ldp = leia_dp_linux(xdp);

	struct leiasr_lnx_eye_pair_mm pair;
	bool is_tracking = false;
	int64_t ts_ns = 0;
	if (!leiasr_lnx_get_predicted_eyes(ldp->sr, &pair, &is_tracking, &ts_ns)) {
		return false;
	}

	// Contract R-T1: backend reports millimeters, display-center; the DP
	// converts to meters. Center the pair for view counts != 2 the same way
	// the runtime expects stereo anchors (Track A only ever fills 2).
	memset(out_eye_pos, 0, sizeof(*out_eye_pos));
	out_eye_pos->eyes[0].x = pair.left_mm[0] / 1000.0f;
	out_eye_pos->eyes[0].y = pair.left_mm[1] / 1000.0f;
	out_eye_pos->eyes[0].z = pair.left_mm[2] / 1000.0f;
	out_eye_pos->eyes[1].x = pair.right_mm[0] / 1000.0f;
	out_eye_pos->eyes[1].y = pair.right_mm[1] / 1000.0f;
	out_eye_pos->eyes[1].z = pair.right_mm[2] / 1000.0f;
	out_eye_pos->count = 2;
	out_eye_pos->timestamp_ns = ts_ns;
	out_eye_pos->valid = true;
	out_eye_pos->is_tracking = is_tracking; // explicit state (R-T3), no collapse heuristic

	// ADR-066: the 2D mode (a 1x1 atlas) is UNTRACKED (mode 0 carries no
	// HAS_TRACKING, leia_device.c). Report "no tracker answer": the runtime
	// frames 2D for the screen's nominal viewer, so the flat image does not
	// follow the head and isTracking stays false through 2D. 3D unchanged.
	if (ldp->view_count == 1) {
		out_eye_pos->valid = false;
		out_eye_pos->is_tracking = false;
		out_eye_pos->count = 0;
		static bool logged_2d = false;
		if (!logged_2d) {
			logged_2d = true;
			U_LOG_W("leia_lnx_dp: 2D mode is untracked (ADR-066) - no eyes reported; the runtime frames 2D "
			        "for the nominal viewer. Logged once.");
		}
	}
	return true;
}

static bool
leia_lnx_dp_get_display_dimensions(struct xrt_display_processor *xdp, float *out_width_m, float *out_height_m)
{
	struct leia_dp_linux *ldp = leia_dp_linux(xdp);
	if (ldp->screen_bound) {
		// Multi-screen M4: THIS DP's screen, resolved at creation.
		if (!ldp->screen.valid) {
			return false;
		}
		*out_width_m = ldp->screen.width_m;
		*out_height_m = ldp->screen.height_m;
		return true;
	}
	struct leiasr_lnx_display_info info;
	if (!leiasr_lnx_query_display_info(&info) || !info.valid) {
		return false;
	}
	*out_width_m = info.width_m;
	*out_height_m = info.height_m;
	return true;
}

static bool
leia_lnx_dp_get_display_pixel_info(struct xrt_display_processor *xdp,
                                   uint32_t *out_pixel_width,
                                   uint32_t *out_pixel_height,
                                   int32_t *out_screen_left,
                                   int32_t *out_screen_top)
{
	struct leia_dp_linux *ldp = leia_dp_linux(xdp);
	if (ldp->screen_bound) {
		// Multi-screen M4: the bound screen's device pixels and the
		// desktop origin the runtime gave it (out_screen_left/top = the
		// binding's origin, per the create_dp_vk_for_screen contract).
		if (!ldp->screen.valid) {
			return false;
		}
		*out_pixel_width = ldp->screen.pixel_width;
		*out_pixel_height = ldp->screen.pixel_height;
		*out_screen_left = ldp->screen.screen_left;
		*out_screen_top = ldp->screen.screen_top;
		return true;
	}
	struct leiasr_lnx_display_info info;
	if (!leiasr_lnx_query_display_info(&info) || !info.valid) {
		return false;
	}
	*out_pixel_width = info.pixel_width;
	*out_pixel_height = info.pixel_height;
	// MUST match get_display_info's coordinate frame: the SR backend reports
	// screen (0,0) on Linux, but the app opens its window at the panel's real
	// desktop position (RandR). The runtime's window-metrics computes the eye
	// offset as (window_screen_left - display_screen_left); if this returns 0
	// while the window is at desktop 3072, a huge phantom lateral eye offset
	// shoves the content off-screen. Apply the SAME RandR override the plugin's
	// get_display_info uses (leia_plugin_linux.c), cached once.
	int32_t sl = info.screen_left, st = info.screen_top;
	// Same per-connector cache as get_display_info (NULL = first panel until
	// the DP is bound to its own connector, M4/M5).
	{
		int32_t randr_left = 0, randr_top = 0;
		if (leia_lnx_edid_panel_desktop_position_cached(NULL, &randr_left, &randr_top)) {
			sl = randr_left;
			st = randr_top;
		}
	}
	*out_screen_left = sl;
	*out_screen_top = st;
	return true;
}

static bool
leia_lnx_dp_request_display_mode(struct xrt_display_processor *xdp, bool enable_3d)
{
	struct leia_dp_linux *ldp = leia_dp_linux(xdp);
	// The display mode is the instance's own vote; the zone wish remembers it,
	// so a later clear_local_zone_mask hands the lens back to it. Under the
	// zone lock, so a mask result collected meanwhile cannot slip in between.
	if (ldp->zr.lock_init) {
		pthread_mutex_lock(&ldp->zr.lock);
	}
	leia_zone_wish_on_mode_request(&ldp->zone_wish, enable_3d);
	ldp->zr.cast_owed = false; // an older mask result than this request
	const bool ok = leiasr_lnx_request_display_mode(ldp->sr, enable_3d); // R-D2
	if (ldp->zr.lock_init) {
		pthread_mutex_unlock(&ldp->zr.lock);
	}
	return ok;
}

static bool
leia_lnx_dp_get_hardware_3d_state(struct xrt_display_processor *xdp, bool *out_is_3d)
{
	struct leia_dp_linux *ldp = leia_dp_linux(xdp);
	return leiasr_lnx_get_hardware_3d_state(ldp->sr, out_is_3d); // R-D2
}

static VkRenderPass
leia_lnx_dp_get_render_pass(struct xrt_display_processor *xdp)
{
	struct leia_dp_linux *ldp = leia_dp_linux(xdp);
	return (VkRenderPass)leiasr_lnx_get_render_pass(ldp->sr); // VK_NULL_HANDLE for the blit stub
}

static void
leia_lnx_dp_set_eye_tracking_mode(struct xrt_display_processor *xdp, uint32_t mode)
{
	struct leia_dp_linux *ldp = leia_dp_linux(xdp);
	(void)leiasr_lnx_set_eye_tracking_mode(ldp->sr, (enum leiasr_lnx_tracking_mode)mode); // R-T4/R-T5
}

static void
leia_lnx_dp_notify_target_recreated(struct xrt_display_processor_vk *xdp_vk, uint32_t generation)
{
	struct leia_dp_linux *ldp = (struct leia_dp_linux *)xdp_vk;
	(void)generation;
	leiasr_lnx_output_invalidated(ldp->sr); // R-W8 (idempotent)
}

static bool
leia_lnx_dp_is_alpha_native(struct xrt_display_processor *xdp)
{
	(void)xdp;
	// The srSDK Vulkan weaver flattens alpha (contract R-W12); transparency is
	// reconstructed by the DP-side compose-under-bg pass, not a native-alpha
	// weave. Matches the Windows/D3D/GL DPs.
	return false;
}

static void
leia_lnx_dp_vk_set_transparent_background(struct xrt_display_processor_vk *xdp, bool enabled, bool client_presents)
{
	struct leia_dp_linux *ldp = (struct leia_dp_linux *)xdp;

	// client_presents: the runtime owns a transparent present and blends the
	// live desktop into the holes itself, so the DP must NOT compose-under.
	// (Not used by the desktop vk_native path today — client_presents=false —
	// but honored for symmetry with the Windows slot.)
	bool want = enabled && !client_presents;
	if (ldp->transparent_enabled == want) {
		return;
	}
	ldp->transparent_enabled = want;
	ldp->bg_create_declined = false;
	// Window-excluded desktop capture (runtime#757). Starts — on the capture
	// worker, never this thread — only when the DisplayXR GNOME Shell
	// extension can exclude our windows; otherwise the module logs why once
	// and the alpha-gate runs silhouette intersection.
	// LEIA_DP_DISABLE_BG_CAPTURE=1 forces that. Deferred entirely while the
	// runtime reports the content opaque (set_transparency_active).
	dp_capture_reconcile(ldp, /*age_graveyard=*/false);
	if (!want) {
		compose_release(ldp);
		ag_release(ldp);
	}
	U_LOG_W("leia_lnx_dp: transparency %s",
	        !want ? "disabled"
	        : !ldp->content_active
	            ? "enabled, IDLE until the content is transparent (lazy transparency: no desktop capture, "
	              "compose-under or alpha-gate on opaque frames)"
	        : dxr_leia_bg_debug() ? "= compose-under-capture (DXR_LEIA_BG_DEBUG: window shows the captured "
	                                "background only, alpha-gate skipped)"
	        : leia_dp_bg_capture_disabled()
	            ? "= silhouette intersection (LEIA_DP_DISABLE_BG_CAPTURE=1)"
	            : "= compose-under-capture once the window-excluded desktop capture starts; silhouette "
	              "intersection until then and on any frame the capture is not trusted");
}

#ifdef XRT_DP_VK_HAS_TRANSPARENCY_ACTIVE
/*
 * Lazy transparency (runtime set_transparency_active): the runtime probes the
 * atlas' alpha every app frame and reports transitions — ACTIVE on the first
 * frame with alpha < 1, IDLE after a run of fully opaque frames. Idle skips the
 * compose-under and the alpha-gate (opaque content needs neither: the weave's
 * flattened alpha is already right) and stops the desktop capture. The
 * compose/alpha-gate pipelines are kept: a later toggle must not pay their
 * creation again, and destroying them here could free objects the previous
 * frame's commands still reference.
 */
static void
leia_lnx_dp_vk_set_transparency_active(struct xrt_display_processor_vk *xdp, bool active)
{
	struct leia_dp_linux *ldp = (struct leia_dp_linux *)xdp;
	if (ldp->content_active == active) {
		return;
	}
	ldp->content_active = active;
	if (active) {
		ldp->bg_create_declined = false; // a new activation earns a new attempt
	}
	dp_capture_reconcile(ldp, /*age_graveyard=*/false);
	if (ldp->transparent_enabled) {
		U_LOG_W("leia_lnx_dp: content transparency %s",
		        active ? (leia_dp_bg_capture_disabled()
		                      ? "ACTIVE — alpha-gate on (silhouette intersection; LEIA_DP_DISABLE_BG_CAPTURE=1)"
		                      : "ACTIVE — alpha-gate on, desktop capture starting off the frame thread "
		                        "(silhouette intersection until its first trusted frame)")
		               : "IDLE — desktop capture stopped; compose-under and alpha-gate skipped");
	}
}
#endif

// Store the runtime's flattened 2D-under backdrop as the background to compose
// under (#491 part 3). Shared VkDevice, so the view is sampled directly — no
// import. NULL clears (no background → compose no-ops, weaves the raw atlas).
// The window-excluded mutter capture feeds the live desktop through the
// same seam.
static void
leia_lnx_dp_set_background_2d(struct xrt_display_processor *xdp,
                             VkImageView background_view,
                             uint32_t width,
                             uint32_t height)
{
	struct leia_dp_linux *ldp = leia_dp_linux(xdp);
	ldp->bg2d_view = background_view;
	ldp->bg2d_w = width;
	ldp->bg2d_h = height;
}

// The runtime DECLARES the transfer function of the atlas it is about to send
// (ADR-021 / runtime#1484) — base slot 14, present since runtime v2.0.0, so no
// #ifdef gate and no pin change; struct_size already spans it. Back-compat
// contract: only == LINEAR is special, anything else is ENCODED. The backend
// combines this with the target format (which the runtime cannot see) and logs
// on change, so log nothing here. An absent call leaves the ENCODED default.
static void
leia_lnx_dp_set_atlas_encoding(struct xrt_display_processor *xdp, enum xrt_atlas_encoding enc)
{
	struct leia_dp_linux *ldp = leia_dp_linux(xdp);
	ldp->atlas_linear = (enc == XRT_ATLAS_ENCODING_LINEAR); // compose-under reads it (same thread as process_atlas)
	leiasr_lnx_set_atlas_linear(ldp->sr, enc == XRT_ATLAS_ENCODING_LINEAR);
}

#ifdef XRT_DP_VK_HAS_PRESENT_ORIGIN
// Windowed weaving (runtime#757 / LeiaSR#85): store the app window's panel-relative
// origin; process_atlas forwards it as the weave phase origin. Guarded so the
// plug-in still compiles against a runtime that predates the slot (the vtable
// assignment below is then skipped and the DP weaves display-scoped).
static void
leia_lnx_dp_set_present_origin(struct xrt_display_processor_vk *xdp_vk, int32_t panel_x, int32_t panel_y)
{
	struct leia_dp_linux *ldp = (struct leia_dp_linux *)xdp_vk;
	ldp->present_origin_x = panel_x;
	ldp->present_origin_y = panel_y;
}
#endif

#ifdef XRT_DP_VK_HAS_SNAP_WINDOW_RECT
// Drag phase-snap (runtime#1588) — the Vulkan twin of the D3D11 arm's slot 18,
// same signature and same semantics, so the two arms differ only in which
// backend they forward to. A false return leaves the caller on its raw target
// (already written back below). Pure query: no window is moved, no weaver
// re-phased, no lens touched.
//
// COORDINATE FRAME — both pairs pass through in whatever frame the runtime
// gave them (desktop-absolute / caller-frame; the runtime converts nothing),
// and neither is ever translated here. That is safe by construction, not by
// luck: the vendor snap consumes only the DISPLACEMENT, target minus origin,
// so a constant offset between frames cancels and desktop-absolute and
// panel-relative produce the same answer. Translating one pair "into panel
// space" would therefore not fix anything — it would only risk the one error
// that does NOT cancel, an origin in one frame with a target in the other.
//
// The other non-cancelling property is the UNIT: these must be DEVICE pixels.
// The displacement is measured against a physical lens pitch, so logical /
// fractionally-scaled coordinates arrive multiplied by the scale factor and
// snap to the wrong lattice position — silently, since the result is still a
// plausible nearby integer.
//
// Rotation needs no handling either: the SR runtime converts into and out of
// its canonical landscape space using the orientation it is weaving for.
//
// Guarded so the plug-in still compiles against a runtime that predates the
// slot — the vtable assignment below is then skipped and struct_size, which is
// sizeof(the variant), shrinks with it, so the runtime's presence gate agrees.
static bool
leia_lnx_dp_snap_window_rect(struct xrt_display_processor_vk *xdp_vk,
                             int32_t origin_x,
                             int32_t origin_y,
                             int32_t target_x,
                             int32_t target_y,
                             int32_t *out_x,
                             int32_t *out_y)
{
	struct leia_dp_linux *ldp = (struct leia_dp_linux *)xdp_vk;
	return leiasr_lnx_snap_to_phase(ldp->sr, origin_x, origin_y, target_x, target_y, out_x, out_y);
}
#endif

#ifdef XRT_DP_VK_HAS_OVERLAY_2D
/*
 * 2D under the lens (ADR-027 Amendment) — the Vulkan twin of the D3D11 arm's
 * leia_dp_d3d11_set_overlay_2d: the runtime's 2D over-layer for the next
 * process_atlas. Accept it only when that weave can actually take it: the
 * content is the 2x1 stereo the SR weaver weaves (a 1x1 frame blits, an N-view
 * grid falls back to a passthrough blit — both judged on the last frame's grid,
 * as Windows judges on view_count), transparency is not live (the post-weave
 * alpha-gate would punch the layer out wherever the atlas is transparent), the
 * layer is in a format the SR contract names, ENCODED, and the weaver's SR
 * runtime has the Vulkan compose (probed once per weaver). Otherwise return
 * false and the runtime composites the layer post-weave itself, as before.
 */
static bool
leia_lnx_dp_set_overlay_2d(struct xrt_display_processor_vk *xdp_vk,
                           VkImageView overlay_view,
                           VkFormat_XDP format,
                           uint32_t width,
                           uint32_t height,
                           enum xrt_atlas_encoding encoding,
                           bool layer_unchanged)
{
	struct leia_dp_linux *ldp = (struct leia_dp_linux *)xdp_vk;
	ldp->overlay_view = VK_NULL_HANDLE;
	ldp->overlay_unchanged = false;
	if (overlay_view == VK_NULL_HANDLE || width == 0 || height == 0 || encoding != XRT_ATLAS_ENCODING_ENCODED) {
		return false;
	}
	switch ((VkFormat)format) {
	case VK_FORMAT_R8G8B8A8_UNORM:
	case VK_FORMAT_R8G8B8A8_SRGB:
	case VK_FORMAT_B8G8R8A8_UNORM:
	case VK_FORMAT_B8G8R8A8_SRGB: break;
	default: return false; // srWeaverSetComposeInputsVulkan names exactly these four
	}
	if (ldp->last_tile_columns != 2 || ldp->last_tile_rows != 1 || dp_transparency_live(ldp) ||
	    !leiasr_lnx_compose_available(ldp->sr)) {
		return false;
	}
	// The lens is held off: this frame is a flat blit, not a weave. Decline,
	// so the runtime blends the layer over the flat picture post-weave
	// (nothing of the 2D is lost).
	if (leiasr_lnx_lens_held_2d(ldp->sr)) {
		return false;
	}
	ldp->overlay_view = (VkImageView)overlay_view;
	ldp->overlay_format = (VkFormat)format;
	ldp->overlay_w = width;
	ldp->overlay_h = height;
	ldp->overlay_unchanged = layer_unchanged;
	return true;
}
#endif

#ifdef XRT_DP_VK_HAS_OVERLAY_2D_FILTER_STRENGTH
/*
 * XR_DXR_weave v15 — the app's lens-filter strength for the next weave's 2D
 * layer. The runtime calls this right before set_overlay_2d every frame the
 * layer goes to the DP; negative = the SR runtime's own default. Consumed with
 * the layer at process_atlas; the backend forwards it only on change.
 */
static void
leia_lnx_dp_set_overlay_2d_filter_strength(struct xrt_display_processor_vk *xdp_vk, float strength)
{
	((struct leia_dp_linux *)xdp_vk)->overlay_filter_strength = strength;
}
#endif

#ifdef XRT_DP_VK_HAS_BACKGROUND_PREVIEW
/*
 * Rear depth budget background source (runtime ADR-040 / XR_DXR_depth_budget,
 * Windows parity with leia_dp_vk_get_background_preview). Pure forward to the
 * capture module, which produces the preview from the SAME window-excluded
 * capture compose-under-bg samples; no policy in vendor code. No capture — the
 * extension is absent, LEIA_DP_DISABLE_BG_CAPTURE, transparency off — reports
 * "no source", and the runtime keeps clipping at the display plane.
 */
static bool
leia_lnx_dp_get_background_preview(struct xrt_display_processor_vk *xdp_vk, struct xrt_dp_background_preview *out)
{
	struct leia_dp_linux *ldp = (struct leia_dp_linux *)xdp_vk;
	if (ldp == NULL || !dp_transparency_live(ldp) || ldp->bg_capture == NULL) {
		return false;
	}
	return leia_bg_capture_linux_get_preview(ldp->bg_capture, out);
}
#endif

#ifdef XRT_DP_VK_HAS_SCANOUT_CAPS
/*
 * Scanout caps, stated explicitly rather than left to the absent-slot default
 * (which is the same answer): a GPU weaver that writes final pixels into the
 * canvas it is handed (weave scope CANVAS), whose output does NOT survive a
 * display-server resample — a lenticular weave is a 1-pixel-period pattern
 * that a fractional scale turns into a uniform double image. So flags = 0,
 * i.e. no XRT_DP_SCANOUT_FLAG_TOLERATES_RESAMPLE (multi-screen M2/M4): the
 * runtime's refuse-rather-than-resample gates (#1595, #1831, the per-segment
 * gate) keep degrading a resampled Leia surface to flat 2D. Writes only within
 * the caller's struct_size and zeroes everything else in it.
 */
static bool
leia_lnx_dp_get_scanout_caps(struct xrt_display_processor_vk *xdp_vk, struct xrt_dp_scanout_caps *out_caps)
{
	(void)xdp_vk;
	if (out_caps == NULL || out_caps->struct_size < XRT_DP_SCANOUT_CAPS_SIZE_V1) {
		return false;
	}
	const uint32_t caller_size = out_caps->struct_size;
	const size_t n = caller_size < sizeof(*out_caps) ? caller_size : sizeof(*out_caps);
	memset((uint8_t *)out_caps + sizeof(out_caps->struct_size), 0, n - sizeof(out_caps->struct_size));
	out_caps->weave_scope = XRT_DP_WEAVE_SCOPE_CANVAS;
	// flags (multi-screen M2, carved out of reserved[0]) stay 0: needs 1:1 pixels.
	return true;
}
#endif

static void
leia_lnx_dp_destroy(struct xrt_display_processor *xdp)
{
	struct leia_dp_linux *ldp = leia_dp_linux(xdp);
	// WS1 capture (runtime#757): stop the live one, the buried ones and any
	// start still in flight; destroy() drains the worker's queue and joins it.
	if (ldp->bg_capture != NULL) {
		leia_bg_capture_worker_retire(ldp->bg_worker, ldp->bg_capture);
		ldp->bg_capture = NULL;
	}
	dp_capture_flush_graveyard(ldp);
	leia_bg_capture_worker_destroy(&ldp->bg_worker);
	zone_reads_fini(ldp);        // waits for a mask read still in flight
	if (ldp->zr.lock_init) {
		pthread_mutex_destroy(&ldp->zr.lock);
		ldp->zr.lock_init = false;
	}
	compose_release(ldp);        // transparency resources (runtime#757)
	ag_release(ldp);             // post-weave alpha-gate (runtime#757)
	flat_enc_release(ldp);       // 2D LINEAR-encode intermediate (#278)
	leiasr_lnx_destroy(ldp->sr); // R-W10
	free(ldp);
}


/*
 *
 * XR_DXR_display_zones (ADR-027).
 *
 * Zones need NO special weaver support: the runtime composites every zone into
 * the ONE content atlas and the standard process_atlas weave (0,0 offset,
 * already implemented above) presents it — identical to the Windows DP's
 * aggregate-into-a-single-pass model. So the DP only has to (1) advertise the
 * capability and (2) accept the published wish-mask (which drives the panel's
 * global 2D/3D lens wish). The Odyssey is a single-zone panel, so the wish
 * union collapses to a global on/off, exactly like the Windows leia DPs
 * (zone_grid 1x1). Mirrors leia_dp_d3d11_get_local_zone_caps + the
 * sim_display record-and-return publish.
 *
 */

static bool
leia_lnx_dp_get_local_zone_caps(struct xrt_display_processor *xdp, struct xrt_dp_local_zone_caps *out_caps)
{
	struct leia_dp_linux *ldp = leia_dp_linux(xdp);
	if (out_caps == NULL || out_caps->struct_size < XRT_DP_LOCAL_ZONE_CAPS_SIZE_V1) {
		// V1 floor only — see the D3D11 variant for the append rationale.
		return false;
	}
	// Zones ride the same SR lens the mode switch drives; require the backend.
	if (ldp->sr == NULL) {
		return false;
	}
	out_caps->supported = 1;
	out_caps->zone_grid_width = 1;  // single-zone panel: union collapses to global on/off
	out_caps->zone_grid_height = 1;
	out_caps->max_mask_width = 0;  // no preference — content is reduced to one bit
	out_caps->max_mask_height = 0;
	out_caps->max_update_hz = 0;  // edge-triggered internally (verdict changes only)
	if (out_caps->struct_size >= sizeof(struct xrt_dp_local_zone_caps)) {
		// SR weaver drives a binary panel state — the wish is consumed by the
		// conformant any-nonzero quantization, not driven fractionally.
		out_caps->wish_fractional = 0;
		out_caps->switch_granularity = (uint32_t)XRT_DP_SWITCH_GRANULARITY_UNKNOWN;
		memset(out_caps->reserved, 0, sizeof(out_caps->reserved));
	}
	return true;
}

/*
 *
 * The mask read (runtime #3172, ADR-067 R8).
 *
 * A publish with a new generation declares what the screen's mask holds now:
 * any non-zero cell = some area is 3D, ALL-ZERO = no 3D area on this screen.
 * The mask arrives as a view only (R8_UNORM, SHADER_READ_ONLY_OPTIMAL), so its
 * content is read on the GPU: a compute pass (shaders/zone_mask_any.comp)
 * reduces every cell to one host-visible word, recorded and submitted DURING
 * the publish (the view is the runtime's only for that call) and never waited
 * for there. The result is collected by this instance's collector thread
 * (leia_zone_worker_linux.h), which waits on the slot's fence and casts the
 * vote within a few ms of the publish, also when NO later call comes: on the
 * window-object route an all-zero mask is published once and then nothing is
 * woven, so neither a publish nor a process_atlas follows (DS1 probe, #706).
 * Only if that thread could not start, the next publish or process_atlas
 * collects instead. struct leia_zone_reads keeps the slots: a newer
 * generation makes every read in flight stale, and a stale result is dropped.
 *
 * Ordering on the runtime's queue (the one the weaver uses too, so every
 * submit holds its lock, vk_bundle_queue::mutex, like #706's SR calls): the
 * pass starts after every earlier write (global barrier), and ends with a
 * barrier whose second scope is ALL_COMMANDS of every later submission, so
 * the runtime's next upload into the mask image waits for this read. Only the
 * lock around the submit is taken; no fence is waited for outside destroy.
 *
 */

//! Free the mask read's objects. Waits for a read still in flight (destroy
//! and init-failure paths only, never publish).
static void
zone_reads_fini(struct leia_dp_linux *ldp)
{
	struct vk_bundle *vk = ldp->vk;
	if (vk == NULL) {
		return;
	}
	// The collector first (zr.lock NOT held here: destroy path; the init
	// failure path never started it), so nothing waits on what is freed below.
	leia_zone_worker_stop(&ldp->zr.worker);
	for (int i = 0; i < LEIA_ZONE_READ_SLOTS; i++) {
		if (ldp->zr.slot[i].fence == VK_NULL_HANDLE || !ldp->zr.reads.busy[i]) {
			continue;
		}
		VkResult r = vk->vkWaitForFences(vk->device, 1, &ldp->zr.slot[i].fence, VK_TRUE, 1000000000ull);
		if (r != VK_SUCCESS) {
			pthread_mutex_lock(&vk->main_queue->mutex.mutex);
			(void)vk->vkQueueWaitIdle(vk->main_queue->queue);
			pthread_mutex_unlock(&vk->main_queue->mutex.mutex);
		}
		(void)leia_zone_reads_on_done(&ldp->zr.reads, i);
		if (ldp->sr != NULL) {
			leiasr_lnx_zone_read_done(ldp->sr);
		}
	}
	for (int i = 0; i < LEIA_ZONE_READ_SLOTS; i++) {
		if (ldp->zr.slot[i].map != NULL) {
			vk->vkUnmapMemory(vk->device, ldp->zr.slot[i].mem);
		}
		if (ldp->zr.slot[i].buf != VK_NULL_HANDLE) {
			vk->vkDestroyBuffer(vk->device, ldp->zr.slot[i].buf, NULL);
		}
		if (ldp->zr.slot[i].mem != VK_NULL_HANDLE) {
			vk->vkFreeMemory(vk->device, ldp->zr.slot[i].mem, NULL);
		}
		if (ldp->zr.slot[i].fence != VK_NULL_HANDLE) {
			vk->vkDestroyFence(vk->device, ldp->zr.slot[i].fence, NULL);
		}
	}
	if (ldp->zr.cmd_pool != VK_NULL_HANDLE) {
		vk->vkDestroyCommandPool(vk->device, ldp->zr.cmd_pool, NULL); // frees the command buffers
	}
	if (ldp->zr.desc_pool != VK_NULL_HANDLE) {
		vk->vkDestroyDescriptorPool(vk->device, ldp->zr.desc_pool, NULL); // frees the sets
	}
	if (ldp->zr.pipeline != VK_NULL_HANDLE) {
		vk->vkDestroyPipeline(vk->device, ldp->zr.pipeline, NULL);
	}
	if (ldp->zr.pipeline_layout != VK_NULL_HANDLE) {
		vk->vkDestroyPipelineLayout(vk->device, ldp->zr.pipeline_layout, NULL);
	}
	if (ldp->zr.desc_layout != VK_NULL_HANDLE) {
		vk->vkDestroyDescriptorSetLayout(vk->device, ldp->zr.desc_layout, NULL);
	}
	if (ldp->zr.sampler != VK_NULL_HANDLE) {
		vk->vkDestroySampler(vk->device, ldp->zr.sampler, NULL);
	}
	memset(ldp->zr.slot, 0, sizeof(ldp->zr.slot));
	ldp->zr.cmd_pool = VK_NULL_HANDLE;
	ldp->zr.desc_pool = VK_NULL_HANDLE;
	ldp->zr.pipeline = VK_NULL_HANDLE;
	ldp->zr.pipeline_layout = VK_NULL_HANDLE;
	ldp->zr.desc_layout = VK_NULL_HANDLE;
	ldp->zr.sampler = VK_NULL_HANDLE;
	ldp->zr.inited = false;
}

static void
zone_reads_collect_locked(struct leia_dp_linux *ldp);

// The collector thread's callbacks (leia_zone_worker_linux.h).
static bool
zw_has_work(void *ctx)
{
	return leia_zone_reads_any_busy(&((struct leia_dp_linux *)ctx)->zr.reads);
}

static void
zw_prepare(void *ctx)
{
	struct leia_dp_linux *ldp = (struct leia_dp_linux *)ctx;
	ldp->zr.wait_count = 0;
	for (int i = 0; i < LEIA_ZONE_READ_SLOTS; i++) {
		if (ldp->zr.reads.busy[i]) {
			ldp->zr.wait_fences[ldp->zr.wait_count++] = ldp->zr.slot[i].fence;
		}
	}
}

static void
zw_wait(void *ctx, uint64_t timeout_ns)
{
	// No lock: only this thread resets these fences, and destroy stops it
	// before they are freed. Any one signalled is enough to collect.
	struct leia_dp_linux *ldp = (struct leia_dp_linux *)ctx;
	if (ldp->zr.wait_count != 0) {
		(void)ldp->vk->vkWaitForFences(ldp->vk->device, ldp->zr.wait_count, ldp->zr.wait_fences, VK_FALSE,
		                               timeout_ns);
	}
}

static void
zw_collect(void *ctx)
{
	zone_reads_collect_locked((struct leia_dp_linux *)ctx);
}

static bool
zw_owed(void *ctx, uint64_t *out_at_ns)
{
	struct leia_dp_linux *ldp = (struct leia_dp_linux *)ctx;
	*out_at_ns = ldp->zr.retry_ns;
	return ldp->zr.cast_owed;
}

static void
zw_tick(void *ctx)
{
	// A clear held for this instance's read expires even if the read is stuck.
	if (((struct leia_dp_linux *)ctx)->sr != NULL) {
		leiasr_lnx_zone_tick();
	}
}

//! Build the compute pass, its descriptor sets, command buffers, fences and
//! result words (first publish only). zr.lock held.
static bool
zone_reads_init(struct leia_dp_linux *ldp)
{
	struct vk_bundle *vk = ldp->vk;
	VkResult res;

	{
		VkDescriptorSetLayoutBinding bs[2] = {
		    {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
		     .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
		    {.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1,
		     .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
		};
		VkDescriptorSetLayoutCreateInfo ci = {
		    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = bs};
		res = vk->vkCreateDescriptorSetLayout(vk->device, &ci, NULL, &ldp->zr.desc_layout);
		if (res != VK_SUCCESS) {
			U_LOG_E("leia_lnx_dp: zone mask read: descriptor set layout failed: %d", res);
			return false;
		}
	}
	{
		VkPipelineLayoutCreateInfo pli = {
		    .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
		    .setLayoutCount = 1,
		    .pSetLayouts = &ldp->zr.desc_layout,
		};
		res = vk->vkCreatePipelineLayout(vk->device, &pli, NULL, &ldp->zr.pipeline_layout);
		if (res != VK_SUCCESS) {
			U_LOG_E("leia_lnx_dp: zone mask read: pipeline layout failed: %d", res);
			return false;
		}
	}
	{
		VkShaderModule cs = VK_NULL_HANDLE;
		VkShaderModuleCreateInfo csi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		                                .codeSize = sizeof(shaders_zone_mask_any_comp),
		                                .pCode = shaders_zone_mask_any_comp};
		res = vk->vkCreateShaderModule(vk->device, &csi, NULL, &cs);
		if (res != VK_SUCCESS) {
			U_LOG_E("leia_lnx_dp: zone mask read: shader module failed: %d", res);
			return false;
		}
		VkComputePipelineCreateInfo pi = {
		    .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
		    .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
		              .stage = VK_SHADER_STAGE_COMPUTE_BIT,
		              .module = cs,
		              .pName = "main"},
		    .layout = ldp->zr.pipeline_layout,
		};
		res = vk->vkCreateComputePipelines(vk->device, VK_NULL_HANDLE, 1, &pi, NULL, &ldp->zr.pipeline);
		vk->vkDestroyShaderModule(vk->device, cs, NULL);
		if (res != VK_SUCCESS) {
			U_LOG_E("leia_lnx_dp: zone mask read: compute pipeline failed: %d", res);
			return false;
		}
	}
	res = vk_create_sampler(vk, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, &ldp->zr.sampler);
	if (res != VK_SUCCESS) {
		U_LOG_E("leia_lnx_dp: zone mask read: sampler failed: %d", res);
		return false;
	}
	{
		VkDescriptorPoolSize sizes[2] = {
		    {.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = LEIA_ZONE_READ_SLOTS},
		    {.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = LEIA_ZONE_READ_SLOTS},
		};
		VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
		                                  .maxSets = LEIA_ZONE_READ_SLOTS,
		                                  .poolSizeCount = 2,
		                                  .pPoolSizes = sizes};
		res = vk->vkCreateDescriptorPool(vk->device, &dpi, NULL, &ldp->zr.desc_pool);
		if (res != VK_SUCCESS) {
			U_LOG_E("leia_lnx_dp: zone mask read: descriptor pool failed: %d", res);
			return false;
		}
	}
	{
		VkCommandPoolCreateInfo cpi = {
		    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
		    .queueFamilyIndex = vk->main_queue->family_index,
		};
		res = vk->vkCreateCommandPool(vk->device, &cpi, NULL, &ldp->zr.cmd_pool);
		if (res != VK_SUCCESS) {
			U_LOG_E("leia_lnx_dp: zone mask read: command pool failed: %d", res);
			return false;
		}
	}
	for (int i = 0; i < LEIA_ZONE_READ_SLOTS; i++) {
		VkDescriptorSetAllocateInfo ai = {
		    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
		    .descriptorPool = ldp->zr.desc_pool,
		    .descriptorSetCount = 1,
		    .pSetLayouts = &ldp->zr.desc_layout,
		};
		VkCommandBufferAllocateInfo cbi = {
		    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		    .commandPool = ldp->zr.cmd_pool,
		    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
		    .commandBufferCount = 1,
		};
		VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		const VkDeviceSize bytes = 4 * sizeof(uint32_t);
		void *map = NULL;
		if (vk->vkAllocateDescriptorSets(vk->device, &ai, &ldp->zr.slot[i].set) != VK_SUCCESS ||
		    vk->vkAllocateCommandBuffers(vk->device, &cbi, &ldp->zr.slot[i].cmd) != VK_SUCCESS ||
		    vk->vkCreateFence(vk->device, &fi, NULL, &ldp->zr.slot[i].fence) != VK_SUCCESS ||
		    !vk_buffer_init(vk, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
		                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
		                    &ldp->zr.slot[i].buf, &ldp->zr.slot[i].mem) ||
		    vk->vkMapMemory(vk->device, ldp->zr.slot[i].mem, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS) {
			U_LOG_E("leia_lnx_dp: zone mask read: slot %d objects failed", i);
			return false;
		}
		ldp->zr.slot[i].map = (volatile uint32_t *)map;
		// The result word never changes: bind it once.
		VkDescriptorBufferInfo bi = {.buffer = ldp->zr.slot[i].buf, .offset = 0, .range = VK_WHOLE_SIZE};
		VkWriteDescriptorSet w = {
		    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
		    .dstSet = ldp->zr.slot[i].set,
		    .dstBinding = 1,
		    .descriptorCount = 1,
		    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		    .pBufferInfo = &bi,
		};
		vk->vkUpdateDescriptorSets(vk->device, 1, &w, 0, NULL);
	}
	ldp->zr.inited = true;
	ldp->zr.worker.ctx = ldp;
	ldp->zr.worker.has_work = zw_has_work;
	ldp->zr.worker.prepare = zw_prepare;
	ldp->zr.worker.wait = zw_wait;
	ldp->zr.worker.collect = zw_collect;
	ldp->zr.worker.owed = zw_owed;
	ldp->zr.worker.tick = zw_tick;
	const bool worker = leia_zone_worker_start(&ldp->zr.worker, &ldp->zr.lock);
	U_LOG_W("leia_lnx_dp: zone mask read initialized (asynchronous, %d slots, %s)", LEIA_ZONE_READ_SLOTS,
	        worker ? "collected by its own thread"
	               : "NO collector thread: collected at the next publish or process_atlas only");
	return true;
}

/*!
 * Record and submit the read of @p view into slot @p i. No wait: the result is
 * collected by zone_reads_collect_locked once the slot's fence signals.
 * zr.lock held; takes only the queue's lock around the submit.
 */
static bool
zone_read_start(struct leia_dp_linux *ldp, int i, VkImageView view, uint32_t w, uint32_t h)
{
	struct vk_bundle *vk = ldp->vk;
	VkCommandBuffer cmd = ldp->zr.slot[i].cmd;

	VkDescriptorImageInfo ii = {
	    .sampler = ldp->zr.sampler,
	    .imageView = view,
	    .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	};
	VkWriteDescriptorSet wr = {
	    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
	    .dstSet = ldp->zr.slot[i].set,
	    .dstBinding = 0,
	    .descriptorCount = 1,
	    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
	    .pImageInfo = &ii,
	};
	vk->vkUpdateDescriptorSets(vk->device, 1, &wr, 0, NULL);
	// A host write before the submit is visible to it (coherent memory; the
	// submit is the host-to-device dependency).
	*ldp->zr.slot[i].map = 0u;

	VkCommandBufferBeginInfo begin = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	if (vk->vkResetCommandBuffer(cmd, 0) != VK_SUCCESS || vk->vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS) {
		return false;
	}
	// After every earlier write (the runtime's upload of this mask).
	VkMemoryBarrier in = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
	                         &in, 0, NULL, 0, NULL);
	vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ldp->zr.pipeline);
	vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ldp->zr.pipeline_layout, 0, 1,
	                            &ldp->zr.slot[i].set, 0, NULL);
	vk->vkCmdDispatch(cmd, (w + 15) / 16, (h + 15) / 16, 1);
	// The result to the host, and every later command on this queue (the
	// runtime's next upload into the mask image) after this read.
	VkMemoryBarrier out = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
	};
	vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
	                         VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &out, 0, NULL, 0,
	                         NULL);
	if (vk->vkEndCommandBuffer(cmd) != VK_SUCCESS) {
		return false;
	}
	VkSubmitInfo si = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .commandBufferCount = 1,
	    .pCommandBuffers = &cmd,
	};
	// Submitted HERE, inside publish_local_zone_mask, never recorded for later:
	// the view is the runtime's only for this call. The read runs after we
	// return, which relies on the runtime waiting for this same queue before it
	// frees or replaces a mask image (displayxr-runtime #3191: the engine waits
	// for the bundle's main queue under the shared queue lock). That wait
	// covers only vk->main_queue, so this must stay on vk->main_queue, under
	// its lock (vk_queue_lock), as the SR calls are (#706).
	pthread_mutex_lock(&vk->main_queue->mutex.mutex);
	VkResult res = vk->vkQueueSubmit(vk->main_queue->queue, 1, &si, ldp->zr.slot[i].fence);
	pthread_mutex_unlock(&vk->main_queue->mutex.mutex);
	if (res != VK_SUCCESS && !ldp->zr.start_logged) {
		U_LOG_E("leia_lnx_dp: zone mask read: submit failed: %d (retried at the next publish)", res);
		ldp->zr.start_logged = true;
	}
	return res == VK_SUCCESS;
}

/*!
 * Cast a collected result (@p want_3d: the mask had a non-zero cell) as this
 * instance's vote, on an edge only (leia_zone_wish_on_result). A failed cast is
 * retried a second later (by the collector thread).
 * zr.lock held.
 */
static void
zone_cast_result_locked(struct leia_dp_linux *ldp, bool want_3d)
{
	ldp->zr.cast_owed = false;
	if (ldp->sr == NULL) {
		return;
	}
	const enum leia_zone_cast c = leia_zone_wish_on_result(&ldp->zone_wish, want_3d);
	if (c == LEIA_ZONE_CAST_NONE) {
		return;
	}
	const bool ok = leiasr_lnx_set_zone_mask_wish(ldp->sr, want_3d);
	leia_zone_wish_record_mask(&ldp->zone_wish, want_3d, ok);
	if (ok) {
		// An edge of this instance's mask vote, not a per-frame line.
		U_LOG_W("leia_lnx_dp: zone mask %s -> lens vote %s",
		        want_3d ? "has a 3D area" : "is empty (no 3D area on this screen)", want_3d ? "3D" : "2D");
	} else {
		ldp->zr.cast_owed = true;
		ldp->zr.owed_3d = want_3d;
		ldp->zr.retry_ns = dp_mono_ns() + 1000000000ull;
		leia_zone_worker_notify(&ldp->zr.worker);
	}
}

//! Collect every finished read (no wait), cast the newest generation's result,
//! and retry an owed cast. zr.lock held.
static void
zone_reads_collect_locked(struct leia_dp_linux *ldp)
{
	struct vk_bundle *vk = ldp->vk;
	if (ldp->zr.inited) {
		for (int i = 0; i < LEIA_ZONE_READ_SLOTS; i++) {
			if (!ldp->zr.reads.busy[i]) {
				continue;
			}
			const VkResult st = vk->vkGetFenceStatus(vk->device, ldp->zr.slot[i].fence);
			if (st == VK_NOT_READY) {
				continue;
			}
			const bool nonzero = st == VK_SUCCESS && *ldp->zr.slot[i].map != 0u;
			(void)vk->vkResetFences(vk->device, 1, &ldp->zr.slot[i].fence);
			if (!leia_zone_reads_on_done(&ldp->zr.reads, i)) {
				// a newer generation was published, or a clear came: dropped
			} else if (st != VK_SUCCESS) {
				U_LOG_E("leia_lnx_dp: zone mask read lost (%d); the next generation is read again", st);
			} else {
				zone_cast_result_locked(ldp, nonzero);
			}
			// After the cast: a clear of another instance held for this read
			// (make before break) is applied now, never before our vote.
			if (ldp->sr != NULL) {
				leiasr_lnx_zone_read_done(ldp->sr);
			}
		}
	}
	if (ldp->zr.cast_owed && dp_mono_ns() >= ldp->zr.retry_ns) {
		zone_cast_result_locked(ldp, ldp->zr.owed_3d);
	}
}

//! process_atlas's collection: never blocks the frame (trylock; a publish or a
//! clear holding the lock collects itself).
static void
zone_reads_poll(struct leia_dp_linux *ldp)
{
	// A clear held for another instance's read expires here too (~100 ms),
	// so a stuck read never pins the lens. Atomic check unless one is held.
	if (ldp->sr != NULL) {
		leiasr_lnx_zone_tick();
	}
	if (ldp->zr.worker.running) {
		return; // the collector thread does it, and is the only one to reset fences
	}
	if (!ldp->zr.lock_init || pthread_mutex_trylock(&ldp->zr.lock) != 0) {
		return;
	}
	if (leia_zone_reads_any_busy(&ldp->zr.reads) || ldp->zr.cast_owed) {
		zone_reads_collect_locked(ldp);
	}
	pthread_mutex_unlock(&ldp->zr.lock);
}

static bool
leia_lnx_dp_publish_local_zone_mask(struct xrt_display_processor *xdp,
                                    VkImageView mask_view,
                                    uint32_t mask_width,
                                    uint32_t mask_height,
                                    int32_t screen_x,
                                    int32_t screen_y,
                                    uint32_t screen_w,
                                    uint32_t screen_h,
                                    uint64_t seq)
{
	struct leia_dp_linux *ldp = leia_dp_linux(xdp);
	if (mask_view == VK_NULL_HANDLE || mask_width == 0 || mask_height == 0 || !ldp->zr.lock_init) {
		return false;
	}
	// The zone content itself is already composited into the atlas the weaver
	// samples; what the mask decides here is the panel's lens. The Odyssey /
	// DS1 are single-zone panels, so the wish collapses to one global on/off,
	// cast as this instance's vote in the per-DP lens table (#705) -- the SAME
	// vote request_display_mode writes. A new generation is a declaration:
	// any non-zero cell = 3D, ALL-ZERO = "no 3D area on this screen" (2D)
	// (runtime #3172). Its content is read asynchronously ("the mask read").
	pthread_mutex_lock(&ldp->zr.lock);
	bool geo_changed = !ldp->zone_active || screen_x != ldp->zone_last_x || screen_y != ldp->zone_last_y ||
	                   screen_w != ldp->zone_last_w || screen_h != ldp->zone_last_h ||
	                   mask_width != ldp->zone_last_mask_w || mask_height != ldp->zone_last_mask_h;
	if (geo_changed) {
		U_LOG_W("leia_lnx_dp: zone publish mask=%ux%u screen=(%d,%d %ux%u) seq=%llu", mask_width, mask_height,
		        screen_x, screen_y, screen_w, screen_h, (unsigned long long)seq);
	}
	ldp->zone_active = true;
	ldp->zone_last_x = screen_x;
	ldp->zone_last_y = screen_y;
	ldp->zone_last_w = screen_w;
	ldp->zone_last_h = screen_h;
	ldp->zone_last_mask_w = mask_width;
	ldp->zone_last_mask_h = mask_height;
	ldp->zone_last_seq = seq;

	if (!ldp->zr.inited && !ldp->zr.init_failed && ldp->vk != NULL) {
		if (!zone_reads_init(ldp)) {
			zone_reads_fini(ldp);
			ldp->zr.init_failed = true;
			U_LOG_E("leia_lnx_dp: zone mask read unavailable -- every new mask generation counts as a 3D "
			        "area (an all-zero mask cannot turn the lens off)");
		}
	}

	if (ldp->zr.init_failed || ldp->vk == NULL) {
		// Fallback without a read: a new generation votes 3D (the behaviour
		// before runtime #3172).
		const bool fresh = !ldp->zr.reads.have_seq || ldp->zr.reads.seq != seq;
		ldp->zr.reads.have_seq = true;
		ldp->zr.reads.seq = seq;
		if (fresh || ldp->zr.cast_owed) {
			zone_cast_result_locked(ldp, true);
		}
		pthread_mutex_unlock(&ldp->zr.lock);
		return true;
	}

	// Newer wins: mark the reads of older generations stale BEFORE collecting,
	// so an older result never casts after a newer generation arrived.
	(void)leia_zone_reads_on_publish(&ldp->zr.reads, seq);
	if (!ldp->zr.worker.running) {
		zone_reads_collect_locked(ldp); // no collector thread: collect here
	}
	const int slot = leia_zone_reads_on_publish(&ldp->zr.reads, seq);
	if (slot >= 0) {
		const bool ok = zone_read_start(ldp, slot, mask_view, mask_width, mask_height);
		leia_zone_reads_started(&ldp->zr.reads, slot, ok);
		if (ok && ldp->sr != NULL) {
			// Counted BEFORE publish returns: the runtime clears the former
			// carrier only after this publish, so that clear sees this read
			// in flight and is held until it is collected.
			leiasr_lnx_zone_read_started(ldp->sr);
		}
		if (ok) {
			// The collector waits on the fence and casts the result within
			// a few ms, also when no later call comes (an all-zero mask on
			// the window-object route is published once, then nothing is
			// woven).
			leia_zone_worker_notify(&ldp->zr.worker);
		}
	} else if (!ldp->zr.reads.started && !ldp->zr.owed_logged) {
		// Every slot still reads an older generation: this one is read at the
		// next publish (the runtime republishes the same generation then).
		U_LOG_W("leia_lnx_dp: zone mask generation %llu: every read slot busy, read at the next publish",
		        (unsigned long long)seq);
		ldp->zr.owed_logged = true;
	}
	pthread_mutex_unlock(&ldp->zr.lock);
	return true;
}

static bool
leia_lnx_dp_clear_local_zone_mask(struct xrt_display_processor *xdp)
{
	struct leia_dp_linux *ldp = leia_dp_linux(xdp);
	if (!ldp->zr.lock_init) {
		return false;
	}
	pthread_mutex_lock(&ldp->zr.lock);
	if (ldp->zone_active) {
		U_LOG_W("leia_lnx_dp: zone cleared");
	}
	ldp->zone_active = false;
	// A clear is NOT an empty mask (runtime #3172): this instance no longer
	// speaks for the screen, so the lens goes back to its display mode -- the
	// vote request_display_mode cast last, or no vote at all if it never asked
	// (Windows parity: leia_dp_d3d11_clear_local_zone_mask). A read still in
	// flight is dropped with it.
	leia_zone_reads_on_clear(&ldp->zr.reads);
	ldp->zr.cast_owed = false;
	const enum leia_zone_cast c = leia_zone_wish_on_clear(&ldp->zone_wish);
	bool ok = true;
	if (ldp->sr != NULL && c != LEIA_ZONE_CAST_NONE) {
		ok = leiasr_lnx_zone_clear(ldp->sr, c == LEIA_ZONE_CAST_WITHDRAW ? -1 : (c == LEIA_ZONE_CAST_3D ? 1 : 0));
		U_LOG_W("leia_lnx_dp: zone mask cleared -> lens back to the display mode: %s (%s)",
		        c == LEIA_ZONE_CAST_WITHDRAW ? "no mode requested, vote withdrawn"
		        : c == LEIA_ZONE_CAST_3D     ? "vote 3D"
		                                     : "vote 2D",
		        ok ? "cast" : "not cast, retried at the next clear");
	}
	leia_zone_wish_record_clear(&ldp->zone_wish, ok);
	pthread_mutex_unlock(&ldp->zr.lock);
	return true;
}



/*
 *
 * Factory.
 *
 */

static xrt_result_t
leia_lnx_dp_create(void *vk_bundle,
                   void *vk_cmd_pool,
                   void *window_handle,
                   int32_t target_format,
                   const struct leia_lnx_screen_binding *binding,
                   struct xrt_display_processor **out_xdp)
{
	struct vk_bundle *vk = (struct vk_bundle *)vk_bundle;
	if (vk == NULL || out_xdp == NULL) {
		return XRT_ERROR_ALLOCATION;
	}

	// Allocate + fill the vtable BEFORE creating the backend (mirrors the
	// Windows factory's heap-churn ordering, drv_leia).
	struct leia_dp_linux *ldp = calloc(1, sizeof(*ldp));
	if (ldp == NULL) {
		return XRT_ERROR_ALLOCATION;
	}

	// ADR-020 rule 1: advertise the _vk variant so the runtime recognizes
	// the appended notify_target_recreated slot.
	ldp->base.base.struct_size = (uint32_t)sizeof(struct xrt_display_processor_vk);
	ldp->base.base.process_atlas = leia_lnx_dp_process_atlas;
	ldp->base.base.get_predicted_eye_positions = leia_lnx_dp_get_predicted_eye_positions;
	ldp->base.base.get_display_dimensions = leia_lnx_dp_get_display_dimensions;
	ldp->base.base.get_display_pixel_info = leia_lnx_dp_get_display_pixel_info;
	ldp->base.base.request_display_mode = leia_lnx_dp_request_display_mode;
	ldp->base.base.get_hardware_3d_state = leia_lnx_dp_get_hardware_3d_state;
	ldp->base.base.get_render_pass = leia_lnx_dp_get_render_pass;
	ldp->base.base.set_eye_tracking_mode = leia_lnx_dp_set_eye_tracking_mode;
	// ADR-021 / runtime#1484: consume the runtime's per-frame atlas-encoding
	// declaration instead of guessing it in the backend. Base slot, unguarded.
	ldp->base.base.set_atlas_encoding = leia_lnx_dp_set_atlas_encoding;
	ldp->base.base.destroy = leia_lnx_dp_destroy;
	ldp->base.notify_target_recreated = leia_lnx_dp_notify_target_recreated;
	// XR_DXR_display_zones (ADR-027): zones aggregate into the one content
	// atlas + standard 0,0 weave (process_atlas), so no special weaver support
	// is needed — just advertise caps + accept the wish-mask (Windows parity).
	ldp->base.base.get_local_zone_caps = leia_lnx_dp_get_local_zone_caps;
	ldp->base.base.publish_local_zone_mask = leia_lnx_dp_publish_local_zone_mask;
	ldp->base.base.clear_local_zone_mask = leia_lnx_dp_clear_local_zone_mask;
	// Transparency stack (runtime#757): compose-under-bg reconstructs the
	// alpha the weaver flattens (R-W12). set_transparent_background enables it,
	// set_background_2d supplies the background, is_alpha_native reports false.
	ldp->base.base.is_alpha_native = leia_lnx_dp_is_alpha_native;
	ldp->base.base.set_background_2d = leia_lnx_dp_set_background_2d;
	ldp->base.set_transparent_background = leia_lnx_dp_vk_set_transparent_background;
	// Lazy transparency: ACTIVE until the runtime says otherwise, so a runtime
	// that predates set_transparency_active keeps the always-on behaviour.
	ldp->content_active = true;
#ifdef XRT_DP_VK_HAS_TRANSPARENCY_ACTIVE
	ldp->base.set_transparency_active = leia_lnx_dp_vk_set_transparency_active;
#endif
#ifdef XRT_DP_VK_HAS_PRESENT_ORIGIN
	// Windowed weaving (runtime#757 / LeiaSR#85) — the R-W7 window-scoped phase.
	// Only wired when built against a runtime whose xrt_display_processor_vk
	// carries the slot; sizeof(base) (→ struct_size above) grows with it, so the
	// runtime's presence gate matches.
	ldp->base.set_present_origin = leia_lnx_dp_set_present_origin;
#endif
#ifdef XRT_DP_VK_HAS_SNAP_WINDOW_RECT
	// Drag phase-snap (runtime#1588) — Windows parity (D3D11 slot 18).
	ldp->base.snap_window_rect = leia_lnx_dp_snap_window_rect;
#endif
#ifdef XRT_DP_VK_HAS_BACKGROUND_PREVIEW
	// Rear depth budget (ADR-040): the captured desktop, downsampled, so the
	// runtime can clip only when the background actually carries a
	// horizontal-disparity cue. Appended VK-variant slot; struct_size above
	// (sizeof the variant) covers it only when the headers carry it.
	ldp->base.get_background_preview = leia_lnx_dp_get_background_preview;
#endif
#ifdef XRT_DP_VK_HAS_OVERLAY_2D
	// 2D under the lens (ADR-027 Amendment): the runtime's 2D over-layer is
	// composited and lens-filtered inside the SR weave.
	ldp->base.set_overlay_2d = leia_lnx_dp_set_overlay_2d;
#endif
#ifdef XRT_DP_VK_HAS_OVERLAY_2D_FILTER_STRENGTH
	ldp->base.set_overlay_2d_filter_strength = leia_lnx_dp_set_overlay_2d_filter_strength; // XR_DXR_weave v15
#endif
#ifdef XRT_DP_VK_HAS_SCANOUT_CAPS
	// Weave scope CANVAS, flags 0 = needs 1:1 pixels (multi-screen M2/M4).
	ldp->base.get_scanout_caps = leia_lnx_dp_get_scanout_caps;
#endif
	// The struct is calloc'd: 0.0 would mean "no lens filtering". Start (and,
	// against a runtime without the v15 slot, stay) at "SR default".
	ldp->overlay_filter_strength = -1.0f;
	// TODO(Track B): get_window_metrics (window-scoped Kooima, needs the
	// X11 window position).
	ldp->vk = vk;
	ldp->zr.lock_init = pthread_mutex_init(&ldp->zr.lock, NULL) == 0;
	ldp->view_count = 2;

	// Multi-screen M4: the SR display this DP's screen is, for the weaver's
	// display binding — the runtime's binding (opaque to it), else this
	// plug-in's own probe_displays table. 0 for the plain factory.
	struct leia_lnx_claim_binding claim = {0};
	const bool have_claim = binding != NULL && leia_lnx_claims_lookup(binding->monitor_id, &claim);
	uint64_t sr_display_id = 0;
	if (binding != NULL) {
		sr_display_id = binding->display_id != 0 ? binding->display_id : claim.sr_display_id;
	}

	// Backend creation on the compositor's Vulkan objects (R-W2). The window
	// handle is carried on the seam, but the SDK weaver is ALWAYS created
	// windowless (multi-screen M4 / ADR-033 — leia_sr_linux.h): the phase
	// origin comes from set_present_origin every frame.
	struct leiasr_lnx_create_info info = {
	    .physical_device = vk->physical_device,
	    .device = vk->device,
	    .graphics_queue = vk->main_queue->queue,
	    .graphics_queue_family = vk->main_queue->family_index,
	    .command_pool = (VkCommandPool)(uintptr_t)vk_cmd_pool,
	    // The runtime's lock for this queue (vk_queue_lock). Its pthread member
	    // is taken directly: struct os_mutex starts with it in every build
	    // (NDEBUG appends debug fields after it), so this does not depend on the
	    // runtime and the plug-in agreeing on NDEBUG, and os_mutex_lock's
	    // debug-only `initialized` assert is not reached through a bundle whose
	    // mutexes were never initialised (zeroed = a default glibc mutex).
	    .queue_lock = &vk->main_queue->mutex.mutex,
	    .x11_window = window_handle,
	    .x11_connection = NULL,
	    .retry_budget_s = 5.0, // Windows-parity connect budget (R-W1)
	    .target_format = (VkFormat)target_format,
	    .sr_display_id = sr_display_id,
	};
	struct leiasr_lnx *sr = NULL;
	enum leiasr_lnx_result res = leiasr_lnx_create(&info, &sr);
	if (res != LEIASR_LNX_SUCCESS || sr == NULL) {
		U_LOG_W("leia_lnx_dp: weaver backend creation failed (%s)",
		        res == LEIASR_LNX_ERROR_SERVICE_UNAVAILABLE ? "SR service unavailable" : "error");
		free(ldp);
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}
	ldp->sr = sr;

	if (binding != NULL) {
		// Resolve this DP's screen ONCE, into state it owns: the binding, the
		// EDID panel list (cached per process, sysfs + RandR once), and — only
		// if this screen is the panel the SR context drives — SR's numbers.
		struct leia_lnx_edid_panel panels[LEIA_LNX_EDID_MAX_PANELS];
		const uint32_t panel_count = leia_lnx_edid_panels_cached(panels, LEIA_LNX_EDID_MAX_PANELS);
		struct leiasr_lnx_display_info sr_info = {0};
		if (!leiasr_lnx_query_display_info(&sr_info)) {
			sr_info.valid = false;
		}
		leia_lnx_screen_resolve(binding, have_claim ? &claim : NULL, panels, panel_count, &sr_info,
		                        leia_lnx_sr_active_display_id(), &ldp->screen);
		ldp->screen_bound = true;
		const bool binding_refused = leiasr_lnx_display_binding_refused(sr);
		ldp->flat_only = !ldp->screen.is_sr_panel || binding_refused;
		if (ldp->flat_only) {
			U_LOG_W("leia_lnx_dp: segment DP for monitor 0x%016llx presents FLAT (no weave): %s",
			        (unsigned long long)binding->monitor_id,
			        binding_refused
			            ? "SR refused to bind the weaver to this display, and the active display "
			              "it fell back to is another panel"
			            : "this screen is not the panel the SR context drives (no calibration or "
			              "tracking for it until LeiaSR phase D)");
		}
		U_LOG_W(
		    "leia_lnx_dp: segment DP for monitor 0x%016llx ('%s', connector '%s'): %ux%u px at (%d,%d), "
		    "%.3fx%.3f m, %s, SR display 0x%016llx%s",
		    (unsigned long long)binding->monitor_id, binding->device_name, ldp->screen.connector,
		    ldp->screen.pixel_width, ldp->screen.pixel_height, ldp->screen.screen_left, ldp->screen.screen_top,
		    ldp->screen.width_m, ldp->screen.height_m,
		    ldp->screen.is_sr_panel ? "the SR-driven panel"
		                            : "NOT the SR-driven panel (no tracking/calibration)",
		    (unsigned long long)ldp->screen.sr_display_id,
		    ldp->screen.valid ? "" : " — INCOMPLETE (getters will report false)");
	}

	// WARN not INFO: one-off lifecycle line (docs/reference/debug-logging.md)
	// — aux INFO is dropped from the hot path, which is exactly how this line
	// went missing in George's on-hardware trace (#81 smoke-test note).
	U_LOG_W("leia_lnx_dp: Linux VK display processor created (backend: %s)",
	        leiasr_lnx_get_render_pass(sr) == VK_NULL_HANDLE ? "stub passthrough" : "weaver");

	// Which optional runtime slots this build carries — they compile in or out
	// with the runtime headers the plug-in was pinned to, so say it once.
	//
	// The drag phase-snap needs BOTH halves: the runtime slot (runtime headers)
	// AND srWeaverSnapToPhase on the SR side (SR SDK). The line used to report
	// only the runtime half, so v2.7.3 said "YES" while every snap returned
	// identity (#271) — the SR half is stated here too, and its absence gets
	// its own WARN below. Never spell the SR function name in these always-
	// compiled strings: CI and package_deb_leia.sh detect the compiled-in call
	// by grepping the .so's strings for it, and a literal here would satisfy
	// that check on a build that cannot snap.
	static bool built_logged = false;
	if (!built_logged) {
		built_logged = true;
		const char *sr_snap_reason = NULL;
		const bool sr_snap = leiasr_lnx_has_sr_snap(&sr_snap_reason);
		U_LOG_W(
		    "leia_lnx_dp: built with rear-depth-budget background preview: %s; drag phase-snap slot: %s "
		    "(SR-side snap call: %s); lazy transparency slot: %s; 2D-under-the-lens slot: %s",
#ifdef XRT_DP_VK_HAS_BACKGROUND_PREVIEW
		    "YES",
#else
		    "NO (runtime headers predate XRT_DP_VK_HAS_BACKGROUND_PREVIEW / v2.17.0 — the runtime stays "
		    "in its no-source, clip-at-the-display-plane state)",
#endif
#ifdef XRT_DP_VK_HAS_SNAP_WINDOW_RECT
		    "YES",
#else
		    "NO (runtime headers predate XRT_DP_VK_HAS_SNAP_WINDOW_RECT)",
#endif
		    sr_snap ? "YES" : "NO",
#ifdef XRT_DP_VK_HAS_TRANSPARENCY_ACTIVE
		    "YES",
#else
		    "NO (runtime headers predate XRT_DP_VK_HAS_TRANSPARENCY_ACTIVE — a transparency-capable session "
		    "runs its desktop capture for its whole lifetime)",
#endif
#ifdef XRT_DP_VK_HAS_OVERLAY_2D
		    "YES (the SR side is probed on the first layer)"
#else
		    "NO (runtime headers predate XRT_DP_VK_HAS_OVERLAY_2D — the runtime blends its 2D over-layer "
		    "post-weave)"
#endif
		);
		if (!sr_snap) {
			U_LOG_W("leia_lnx_dp: drag phase-snap UNAVAILABLE — %s; every snap returns the raw target, so "
			        "dragged windows will not phase-snap (3D stutters while moving)",
			        sr_snap_reason != NULL ? sr_snap_reason : "unknown reason");
		}
	}

	*out_xdp = &ldp->base.base;
	return XRT_SUCCESS;
}

xrt_result_t
leia_lnx_dp_factory_vk(void *vk_bundle,
                       void *vk_cmd_pool,
                       void *window_handle,
                       int32_t target_format,
                       struct xrt_display_processor **out_xdp)
{
	// The plain factory: the primary (first) panel, today's behaviour.
	return leia_lnx_dp_create(vk_bundle, vk_cmd_pool, window_handle, target_format, NULL, out_xdp);
}

xrt_result_t
leia_lnx_dp_factory_vk_for_screen(void *vk_bundle,
                                  void *vk_cmd_pool,
                                  void *window_handle,
                                  int32_t target_format,
                                  const struct leia_lnx_screen_binding *binding,
                                  struct xrt_display_processor **out_xdp)
{
	if (binding == NULL) {
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}
	return leia_lnx_dp_create(vk_bundle, vk_cmd_pool, window_handle, target_format, binding, out_xdp);
}
