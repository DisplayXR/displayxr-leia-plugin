// Copyright 2025, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Leia display processor: wraps SR SDK Vulkan weaver
 *         as an @ref xrt_display_processor.
 *
 * The display processor owns the leiasr handle — it creates it
 * via the factory function and destroys it on cleanup.
 *
 * The SR SDK weaver expects side-by-side (SBS) stereo input. The Leia
 * device defines its 3D mode as tile_columns=2, tile_rows=1, so the
 * compositor always delivers SBS. The compositor crop-blit guarantees
 * the atlas texture dimensions match exactly 2*view_width x view_height.
 *
 * @author David Fattal
 * @ingroup drv_leia
 */

#include "leia_display_processor.h"
#include "leia_sr.h"
#include "leia_platform_state.h"
#include "leia_sr_ready.h" // #475: the hot-plug heartbeat runs on the refresher
#include "leia_display_claims_win.h" // multi-screen M6: monitor -> SR display id
#include "leia_sr_multi_win.h"       // multi-screen M6: the per-screen DP's desktop origin

#include "xrt/xrt_plugin.h" // struct xrt_screen_binding (create_dp_vk_for_screen)

#include "xrt/xrt_display_processor_vk.h" // #573 — the Vulkan transparency-enable variant
#include "xrt/xrt_display_metrics.h"
#include "vk/vk_helpers.h"
#include "util/u_logging.h"
#include "os/os_time.h"
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#ifndef XRT_DP_SCANOUT_FLAG_PHASE_FROM_PRESENT_ORIGIN
// runtime ADR-060 R2: from xrt_display_scanout.h once the runtime pin includes
// it (XRT_PLUGIN_HAS_WINDOWLESS_PHASE_HINT). Same value.
#define XRT_DP_SCANOUT_FLAG_PHASE_FROM_PRESENT_ORIGIN (1u << 1)
#endif

// SPIR-V shaders (generated at build time by spirv_shaders()). The fullscreen
// triangle vertex shader is shared by the compose-under-bg + alpha-gate passes.
#include "shaders/fullscreen_tri.vert.h"

#ifdef _WIN32
#include <windows.h>
#include <cwchar>
#include "leia_bg_capture_win.h"
#include "shaders/compose_under_bg.frag.h"
#include "shaders/alpha_gate.frag.h"
#endif

// Maximum number of cached strip framebuffers (one per swapchain image view).
// Typical swapchains have 2–3 images; 8 is a safe upper bound.
static constexpr uint32_t kMaxStripFramebuffers = 8;


/*!
 * Implementation struct wrapping leiasr as xrt_display_processor.
 */
struct leia_display_processor
{
	// #573 — the Vulkan variant: the generic base at offset 0 plus the appended
	// set_transparent_background slot (the v4 transparency enable that replaced
	// set_chroma_key). Base vtable members are reached via base.base.
	struct xrt_display_processor_vk base;
	struct leiasr *leiasr; //!< Owned — destroyed in leia_dp_destroy.
	struct vk_bundle *vk;  //!< Cached vk_bundle (not owned).

	//! P-c: os_monotonic_get_ns() of the last ~1 Hz platform-state poll (0 =
	//! never) and the NO_DISPLAY pass-through state last logged.
	uint64_t display_poll_ns;
	bool display_absent_logged;

	//! #529: os_monotonic_get_ns() of the last ~1 Hz SR backend poll (0 =
	//! never) and its result. The runtime's vk_native compositor never calls
	//! get_backend_state, so process_atlas polls by itself. Atomic: written on
	//! the compositor thread, read by get_predicted_eye_positions on the app's
	//! xrLocateViews thread. calloc's zero is LEIA_SR_BACKEND_OK.
	uint64_t backend_poll_ns;
	std::atomic<uint32_t> backend_state;

	VkRenderPass render_pass;   //!< Render pass for framebuffer compatibility.
	uint32_t view_count; //!< Active mode view count (1=2D, 2=stereo).

	//
	// Shared render targets + render passes for the transparency passes
	// (compose-under-bg pre-weave + alpha-gate post-weave). #573 removed the
	// chroma-key fill/strip passes; the `ck_`-named resources below survive
	// because the compose/alpha-gate passes reuse them:
	//   - ck_fill_image / ck_fill_view / ck_fill_fb / ck_fill_rp — the
	//     R8G8B8A8_UNORM intermediate the compose pass renders into and the
	//     weaver then samples (ck_ensure_fill_target).
	//   - ck_strip_image / ck_strip_view + ck_strip_fbs + ck_strip_rp — the
	//     back-buffer copy the alpha-gate samples and the per-target framebuffer
	//     cache it renders back through (ck_ensure_strip_source / ck_get_strip_fb).
	// All lazy-allocated; ck_init_pipeline builds the two render passes once.
	//
	bool ck_inited;                //!< True once the render passes are built.
	VkRenderPass ck_fill_rp;       //!< Render pass writing to ck_fill_image (compose intermediate).
	VkRenderPass ck_strip_rp;      //!< Render pass writing the swapchain image (final layout PRESENT_SRC_KHR; alpha-gate output).
	VkFormat ck_strip_target_format; //!< Swapchain format the strip render pass was built for.

	// Compose intermediate target — RT-bindable and SRV-readable.
	VkImage ck_fill_image;
	VkImageView ck_fill_view;
	VkDeviceMemory ck_fill_mem;
	VkFramebuffer ck_fill_fb;
	uint32_t ck_fill_w, ck_fill_h;

	// Alpha-gate back-buffer copy — sampled by the alpha-gate pass.
	VkImage ck_strip_image;
	VkImageView ck_strip_view;
	VkDeviceMemory ck_strip_mem;
	uint32_t ck_strip_w, ck_strip_h;

	// Per-swapchain-image alpha-gate output cache. The DP vtable doesn't expose a
	// VkImageView for the target, only the target VkImage — so we own a view
	// per image and cache the framebuffer alongside it.
	struct {
		VkImage image;               //!< Cache key: target swapchain VkImage.
		VkImageView view;            //!< Owned by the DP.
		VkFramebuffer fb;            //!< Owned by the DP.
		uint32_t w, h;
	} ck_strip_fbs[kMaxStripFramebuffers];
	uint32_t ck_strip_fbs_count;

	//! #602: last target image-set generation we flushed ck_strip_fbs for.
	//! The compositor bumps its generation on every resize and notifies us via
	//! notify_target_recreated; we drop the (now-dangling) strip cache once per
	//! new generation. Init 0 matches the compositor's freshly-created target.
	uint32_t ck_target_generation;

	//
	// Compose-under-bg transparency support (Windows, when WGC desktop capture
	// is available). Reuses ck_fill_image / ck_fill_view / ck_fill_fb / ck_fill_rp
	// as the intermediate target — same R8G8B8A8_UNORM format. Distinct pipeline
	// (2 SRVs + 24-byte push constants for bg_uv + tile_count) and descriptor set.
	//
	// On non-Windows or WGC-init failure, bg_compose_enabled stays false and the
	// DP stays opaque.
	//
	void *hwnd_opaque;                       //!< HWND from factory (Win-only). void* so the struct stays cross-platform.
	struct leia_bg_capture *bg_capture;      //!< Owned (Win-only). NULL → DP stays opaque.
	bool bg_compose_enabled;
	//! Client-present mode (#904): the RUNTIME owns a transparent present and
	//! DWM blends the live desktop into the α==0 holes — no compose-under-bg,
	//! but the post-weave alpha-gate MUST still run (the SR weaver interlaces
	//! into opaque RGB; without the gate the window is solid black). Mirrors
	//! the D3D11 DP's #551 client_present_mode.
	bool client_present_mode;

	VkImage bg_image;
	VkImageView bg_view;
	float bg_uv_last[4]; //!< #116 — this frame's window-on-monitor UV rect (origin, extent).
	VkDeviceMemory bg_mem;
	uint32_t bg_w, bg_h;

	// #539 — CPU staging-upload fallback for bg_image. When the D3D11 shared
	// texture cannot be imported (Adreno on Windows-on-ARM: vkAllocateMemory
	// with the imported handle returns -3), bg_image is instead a plug-in-owned
	// DEVICE_LOCAL image fed from the capture's CPU readback: Map on the
	// capture's D3D11 device (once per capture generation, <= 15 Hz) → one of
	// two persistently mapped host-visible VkBuffers → vkCmdCopyBufferToImage
	// recorded into the compositor's command buffer. A VkEvent set by the GPU
	// right after each copy tells us when that buffer may be written again
	// (the DP records into the runtime's command buffer and never sees its
	// fence). Function pointers are resolved locally — vk_bundle crosses the
	// plug-in ABI and must not grow (ADR-020).
	bool bg_cpu;             //!< bg_image is CPU-fed, not imported.
	bool bg_cpu_initialized; //!< bg_image has left VK_IMAGE_LAYOUT_UNDEFINED.
	bool bg_cpu_first_logged;
	bool bg_cpu_stuck_logged;
	bool bg_cpu_coherent;
	uint32_t bg_cpu_row_bytes;
	VkDeviceSize bg_cpu_buf_size;
	struct
	{
		VkBuffer buf;
		VkDeviceMemory mem;
		void *map;
		VkEvent ev;
		bool in_flight;      //!< copy recorded; buffer busy until ev is SET.
		uint64_t record_ns;  //!< os_monotonic_get_ns() when the copy was recorded.
	} bg_cpu_buf[2];
	PFN_vkCreateEvent pfn_create_event;
	PFN_vkDestroyEvent pfn_destroy_event;
	PFN_vkGetEventStatus pfn_get_event_status;
	PFN_vkResetEvent pfn_reset_event;
	PFN_vkCmdSetEvent pfn_cmd_set_event;

	// #491 part 3 — the runtime's flattened 2D-under backdrop for the next
	// process_atlas (set via set_background_2d). The Leia VK DP shares the
	// compositor's VkDevice (ldp->vk), so this is sampled directly — no import
	// dance like bg_image (which crosses the WGC D3D11 producer device). When
	// set, the compose pass composites `backdrop over captured-desktop` before
	// the atlas-over. VK_NULL_HANDLE ⟹ desktop-only background (today's path).
	VkImageView backdrop_view;
	uint32_t backdrop_w, backdrop_h;

	VkSampler compose_sampler;               //!< Linear/clamp.
	VkDescriptorSetLayout compose_desc_layout;
	VkPipelineLayout compose_pipeline_layout;
	VkDescriptorPool compose_desc_pool;
	VkDescriptorSet compose_set;
	VkPipeline compose_pipeline;
	bool compose_inited;

	// Post-weave alpha-gate (compose-mode replacement for ck_strip).
	// 2-binding descriptor set (back-buffer copy + atlas), 16-byte push
	// constants (tile_count). Uses ck_strip_rp as the output render pass
	// (writes the swap-chain image, finalLayout = PRESENT_SRC_KHR).
	VkDescriptorSetLayout alpha_gate_desc_layout;
	VkPipelineLayout alpha_gate_pipeline_layout;
	VkDescriptorPool alpha_gate_desc_pool;
	VkDescriptorSet alpha_gate_set;
	VkPipeline alpha_gate_pipeline;
};

static inline struct leia_display_processor *
leia_display_processor(struct xrt_display_processor *xdp)
{
	return (struct leia_display_processor *)xdp;
}

/*!
 * #529: record a backend poll result; WARN once on each edge into / out of
 * STALE. The poll itself logs why (generation change / dead connection); this
 * line says what the DP does about it.
 */
static uint32_t
leia_dp_vk_store_backend_state(struct leia_display_processor *ldp, uint32_t state)
{
	const uint32_t prev = ldp->backend_state.exchange(state, std::memory_order_relaxed);
	if ((prev == LEIA_SR_BACKEND_STALE) != (state == LEIA_SR_BACKEND_STALE)) {
		U_LOG_W("Leia VK DP: SR backend %s", state == LEIA_SR_BACKEND_STALE
		                                         ? "STALE — reporting eye tracking as lost until the "
		                                           "display processor is recreated (#529)"
		                                         : "no longer STALE — eye tracking reported again");
	}
	return state;
}

/*!
 * #529: ~1 Hz SR-platform health poll, the Vulkan twin of the D3D11 DP's #158
 * block. The runtime's vk_native compositor never calls get_backend_state, so
 * without this a restarted SR platform went unnoticed and the app kept
 * trusting frozen eye positions. Detection only on this arm — no in-place
 * reconnect. Cheap: the generation token is cached ~1 s in the sr layer.
 */
static void
leia_dp_vk_poll_backend(struct leia_display_processor *ldp)
{
	const uint64_t now_ns = os_monotonic_get_ns();
	if (ldp->backend_poll_ns == 0 || (now_ns - ldp->backend_poll_ns) > 1000000000ull) {
		ldp->backend_poll_ns = now_ns;
		(void)leia_dp_vk_store_backend_state(ldp, leiasr_poll_backend_state(ldp->leiasr));
	}
}


/*
 *
 * Transparency render-target helpers (compose-under-bg + alpha-gate support).
 *
 * Lazy-allocated on the first transparent frame. ck_init_pipeline builds the
 * two render passes (fill = R8G8B8A8_UNORM compose intermediate; strip =
 * swapchain-format alpha-gate output → PRESENT_SRC_KHR); the compose pass renders
 * ck_fill_image (which the weaver then samples) and the alpha-gate pass copies the
 * presented swapchain image to ck_strip_image and renders it back through a
 * per-target-view framebuffer. (#573 removed the chroma-key fill/strip passes; the
 * `ck_`-named resources are retained because the compose/alpha-gate passes reuse
 * them.)
 *
 */


// #116 — the runtime presents opaque (DXR_PRESENT_OPAQUE, runtime #833): DWM
// completes no blends, so the alpha-gate must flatten everything itself. Same
// process env, read once.
static bool
env_present_opaque(void)
{
	static int cached = -1;
	if (cached < 0) {
		const char *v = getenv("DXR_PRESENT_OPAQUE");
		cached = (v != NULL && (v[0] == '1' || v[0] == 't' || v[0] == 'T')) ? 1 : 0;
	}
	return cached == 1;
}

static VkResult
ck_create_shader_module(struct vk_bundle *vk,
                        const uint32_t *code,
                        size_t code_size,
                        VkShaderModule *out_module)
{
	VkShaderModuleCreateInfo ci = {
	    .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
	    .codeSize = code_size,
	    .pCode = code,
	};
	return vk->vkCreateShaderModule(vk->device, &ci, NULL, out_module);
}

// Build the two render passes the transparency passes render into (fill = compose
// intermediate, strip = alpha-gate swapchain output). Idempotent: returns true if
// already inited.
static bool
ck_init_pipeline(struct leia_display_processor *ldp, VkFormat target_format)
{
	if (ldp->ck_inited && ldp->ck_strip_target_format == target_format) {
		return true;
	}
	if (ldp->ck_inited) {
		// Target format changed (rare — swapchain re-created with different
		// format). Tear down strip pipeline only; rebuild below.
		// In the common case the format never changes; the cleanup happens
		// in ck_release_resources at destroy time.
		U_LOG_W("Leia VK DP: ck strip render pass format change %d -> %d not supported (no rebuild)",
		        (int)ldp->ck_strip_target_format, (int)target_format);
		return false;
	}

	struct vk_bundle *vk = ldp->vk;
	VkResult res;

	// Render pass for the fill pass: writes R8G8B8A8_UNORM, no presentation.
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
		res = vk->vkCreateRenderPass(vk->device, &rpi, NULL, &ldp->ck_fill_rp);
		if (res != VK_SUCCESS) {
			U_LOG_E("Leia VK DP: ck_fill_rp create failed: %d", res);
			return false;
		}
	}

	// Render pass for the strip pass: writes the swapchain format and
	// transitions to PRESENT_SRC_KHR so the swapchain image is presentable
	// when we end the render pass.
	// #121 — loadOp LOAD (was DONT_CARE): the alpha-gate now draws only over
	// the canvas sub-rect, so the woven surround outside it must be preserved
	// through the pass instead of left formally undefined.
	{
		VkAttachmentDescription att = {
		    .format = target_format,
		    .samples = VK_SAMPLE_COUNT_1_BIT,
		    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
		    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
		    .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
		    .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
		    .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		    .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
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
		res = vk->vkCreateRenderPass(vk->device, &rpi, NULL, &ldp->ck_strip_rp);
		if (res != VK_SUCCESS) {
			U_LOG_E("Leia VK DP: ck_strip_rp create failed: %d", res);
			return false;
		}
		ldp->ck_strip_target_format = target_format;
	}

	ldp->ck_inited = true;
	U_LOG_W("Leia VK DP: transparency render passes initialized (target_fmt=%d)", (int)target_format);
	return true;
}

// Create or recreate the fill image+view+framebuffer to match (w, h).
static bool
ck_ensure_fill_target(struct leia_display_processor *ldp, uint32_t w, uint32_t h)
{
	if (ldp->ck_fill_image != VK_NULL_HANDLE && ldp->ck_fill_w == w && ldp->ck_fill_h == h) {
		return true;
	}

	struct vk_bundle *vk = ldp->vk;

	// Tear down existing.
	if (ldp->ck_fill_fb != VK_NULL_HANDLE) {
		vk->vkDestroyFramebuffer(vk->device, ldp->ck_fill_fb, NULL);
		ldp->ck_fill_fb = VK_NULL_HANDLE;
	}
	if (ldp->ck_fill_view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, ldp->ck_fill_view, NULL);
		ldp->ck_fill_view = VK_NULL_HANDLE;
	}
	if (ldp->ck_fill_image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, ldp->ck_fill_image, NULL);
		ldp->ck_fill_image = VK_NULL_HANDLE;
	}
	if (ldp->ck_fill_mem != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, ldp->ck_fill_mem, NULL);
		ldp->ck_fill_mem = VK_NULL_HANDLE;
	}

	VkExtent2D ext = {w, h};
	VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
	                          VK_IMAGE_USAGE_SAMPLED_BIT;
	VkResult res = vk_create_image_simple(
	    vk, ext, VK_FORMAT_R8G8B8A8_UNORM, usage,
	    &ldp->ck_fill_mem, &ldp->ck_fill_image);
	if (res != VK_SUCCESS) {
		U_LOG_E("Leia VK DP: ck_fill_image create failed: %d", res);
		return false;
	}

	VkImageSubresourceRange sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	res = vk_create_view(vk, ldp->ck_fill_image, VK_IMAGE_VIEW_TYPE_2D,
	                     VK_FORMAT_R8G8B8A8_UNORM, sub, &ldp->ck_fill_view);
	if (res != VK_SUCCESS) {
		U_LOG_E("Leia VK DP: ck_fill_view create failed: %d", res);
		return false;
	}

	VkFramebufferCreateInfo fbi = {
	    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
	    .renderPass = ldp->ck_fill_rp,
	    .attachmentCount = 1,
	    .pAttachments = &ldp->ck_fill_view,
	    .width = w,
	    .height = h,
	    .layers = 1,
	};
	res = vk->vkCreateFramebuffer(vk->device, &fbi, NULL, &ldp->ck_fill_fb);
	if (res != VK_SUCCESS) {
		U_LOG_E("Leia VK DP: ck_fill_fb create failed: %d", res);
		return false;
	}

	ldp->ck_fill_w = w;
	ldp->ck_fill_h = h;
	return true;
}

// Ensure the strip sampling image+view can hold at least (w, h). #602: the
// runtime hands a content-fit display zone (P6) a target size that renegotiates
// ~6x/sec; previously this recreated the image+view on every change. Allocate
// at a high-water-mark and never shrink so it stops churning — the alpha-gate
// copies/samples only the top-left (w, h) sub-rect (the shader applies a UV
// scale), so an over-allocated backing image is correct. ck_strip_w/h hold the
// ALLOCATED extent.
static bool
ck_ensure_strip_source(struct leia_display_processor *ldp, uint32_t w, uint32_t h)
{
	if (ldp->ck_strip_image != VK_NULL_HANDLE && ldp->ck_strip_w >= w && ldp->ck_strip_h >= h) {
		return true;
	}

	struct vk_bundle *vk = ldp->vk;

	// Grow to the per-dimension high-water-mark; never shrink.
	uint32_t alloc_w = w > ldp->ck_strip_w ? w : ldp->ck_strip_w;
	uint32_t alloc_h = h > ldp->ck_strip_h ? h : ldp->ck_strip_h;

	if (ldp->ck_strip_view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, ldp->ck_strip_view, NULL);
		ldp->ck_strip_view = VK_NULL_HANDLE;
	}
	if (ldp->ck_strip_image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, ldp->ck_strip_image, NULL);
		ldp->ck_strip_image = VK_NULL_HANDLE;
	}
	if (ldp->ck_strip_mem != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, ldp->ck_strip_mem, NULL);
		ldp->ck_strip_mem = VK_NULL_HANDLE;
	}

	VkExtent2D ext = {alloc_w, alloc_h};
	VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT |
	                          VK_IMAGE_USAGE_SAMPLED_BIT;
	// Use the swapchain target format for the sampling image so vkCmdCopyImage
	// is a straight format-matched copy.
	VkResult res = vk_create_image_simple(
	    vk, ext, ldp->ck_strip_target_format, usage,
	    &ldp->ck_strip_mem, &ldp->ck_strip_image);
	if (res != VK_SUCCESS) {
		U_LOG_E("Leia VK DP: ck_strip_image create failed: %d", res);
		return false;
	}

	VkImageSubresourceRange sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	res = vk_create_view(vk, ldp->ck_strip_image, VK_IMAGE_VIEW_TYPE_2D,
	                     ldp->ck_strip_target_format, sub, &ldp->ck_strip_view);
	if (res != VK_SUCCESS) {
		U_LOG_E("Leia VK DP: ck_strip_view create failed: %d", res);
		return false;
	}

	ldp->ck_strip_w = alloc_w;
	ldp->ck_strip_h = alloc_h;
	return true;
}

// Build a fresh VkImageView+VkFramebuffer for (target_image, w, h). Both are
// owned by the cache and torn down in ck_release_resources or when an entry
// is evicted. On failure both fb and view are NULL and false is returned.
static bool
ck_build_strip_entry(struct leia_display_processor *ldp,
                     VkImage target_image,
                     uint32_t w,
                     uint32_t h,
                     VkImageView *out_view,
                     VkFramebuffer *out_fb)
{
	struct vk_bundle *vk = ldp->vk;

	VkImageSubresourceRange sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	VkImageView view = VK_NULL_HANDLE;
	VkResult r = vk_create_view(vk, target_image, VK_IMAGE_VIEW_TYPE_2D,
	                            ldp->ck_strip_target_format, sub, &view);
	if (r != VK_SUCCESS) {
		U_LOG_E("Leia VK DP: ck strip target view failed: %d", r);
		return false;
	}

	VkFramebufferCreateInfo fbi = {
	    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
	    .renderPass = ldp->ck_strip_rp,
	    .attachmentCount = 1,
	    .pAttachments = &view,
	    .width = w,
	    .height = h,
	    .layers = 1,
	};
	VkFramebuffer fb = VK_NULL_HANDLE;
	r = vk->vkCreateFramebuffer(vk->device, &fbi, NULL, &fb);
	if (r != VK_SUCCESS) {
		U_LOG_E("Leia VK DP: ck strip fb create failed: %d", r);
		vk->vkDestroyImageView(vk->device, view, NULL);
		return false;
	}
	*out_view = view;
	*out_fb = fb;
	return true;
}

// Get (or lazily create) the strip output framebuffer for the given target
// image. Cached; the DP owns both the view and the framebuffer.
static VkFramebuffer
ck_get_strip_fb(struct leia_display_processor *ldp,
                VkImage target_image,
                uint32_t w,
                uint32_t h)
{
	struct vk_bundle *vk = ldp->vk;

	// #602: the cached entry's w/h are the ALLOCATED framebuffer extent (a
	// high-water-mark). The alpha-gate renders only a (w, h) top-left sub-rect
	// (renderArea/viewport/scissor), so a larger framebuffer over the same
	// target image is reused as long as it covers (w, h) — only a genuine grow
	// rebuilds. This stops the per-frame rebuild as a content-fit zone resizes.
	for (uint32_t i = 0; i < ldp->ck_strip_fbs_count; i++) {
		if (ldp->ck_strip_fbs[i].image == target_image) {
			if (ldp->ck_strip_fbs[i].w >= w && ldp->ck_strip_fbs[i].h >= h) {
				return ldp->ck_strip_fbs[i].fb;
			}
			// Needs a bigger framebuffer — grow to the high-water-mark.
			uint32_t alloc_w = w > ldp->ck_strip_fbs[i].w ? w : ldp->ck_strip_fbs[i].w;
			uint32_t alloc_h = h > ldp->ck_strip_fbs[i].h ? h : ldp->ck_strip_fbs[i].h;
			vk->vkDestroyFramebuffer(vk->device, ldp->ck_strip_fbs[i].fb, NULL);
			vk->vkDestroyImageView(vk->device, ldp->ck_strip_fbs[i].view, NULL);
			VkImageView v = VK_NULL_HANDLE;
			VkFramebuffer f = VK_NULL_HANDLE;
			if (!ck_build_strip_entry(ldp, target_image, alloc_w, alloc_h, &v, &f)) {
				ldp->ck_strip_fbs[i].view = VK_NULL_HANDLE;
				ldp->ck_strip_fbs[i].fb = VK_NULL_HANDLE;
				return VK_NULL_HANDLE;
			}
			ldp->ck_strip_fbs[i].view = v;
			ldp->ck_strip_fbs[i].fb = f;
			ldp->ck_strip_fbs[i].w = alloc_w;
			ldp->ck_strip_fbs[i].h = alloc_h;
			return f;
		}
	}

	if (ldp->ck_strip_fbs_count >= kMaxStripFramebuffers) {
		// LRU eviction. This recurs when the present target is recreated as a
		// content-fit zone (P6 XR_DXR_display_zones, e.g. the avatar tracking
		// its silhouette) renegotiates size every few frames: each fresh present
		// image adds an entry keyed by image, so the bounded cache cycles. The
		// eviction is correct and harmless — only the per-occurrence WARN is
		// noise (runtime convention: never spam WARN). Log it once for
		// visibility, then stay silent.
		static bool warned_cache_full = false;
		if (!warned_cache_full) {
			warned_cache_full = true;
			U_LOG_W("Leia VK DP: ck strip fb cache full (%u entries) — evicting oldest (LRU). "
			        "Recurs as a content-fit zone resizes; subsequent evictions are not logged.",
			        ldp->ck_strip_fbs_count);
		}
		vk->vkDestroyFramebuffer(vk->device, ldp->ck_strip_fbs[0].fb, NULL);
		vk->vkDestroyImageView(vk->device, ldp->ck_strip_fbs[0].view, NULL);
		for (uint32_t i = 1; i < ldp->ck_strip_fbs_count; i++) {
			ldp->ck_strip_fbs[i - 1] = ldp->ck_strip_fbs[i];
		}
		ldp->ck_strip_fbs_count--;
	}

	VkImageView v = VK_NULL_HANDLE;
	VkFramebuffer f = VK_NULL_HANDLE;
	if (!ck_build_strip_entry(ldp, target_image, w, h, &v, &f)) {
		return VK_NULL_HANDLE;
	}
	uint32_t idx = ldp->ck_strip_fbs_count++;
	ldp->ck_strip_fbs[idx].image = target_image;
	ldp->ck_strip_fbs[idx].view = v;
	ldp->ck_strip_fbs[idx].fb = f;
	ldp->ck_strip_fbs[idx].w = w;
	ldp->ck_strip_fbs[idx].h = h;
	return f;
}

static void
ck_release_resources(struct leia_display_processor *ldp)
{
	if (ldp == NULL || ldp->vk == NULL) return;
	struct vk_bundle *vk = ldp->vk;

	for (uint32_t i = 0; i < ldp->ck_strip_fbs_count; i++) {
		if (ldp->ck_strip_fbs[i].fb != VK_NULL_HANDLE) {
			vk->vkDestroyFramebuffer(vk->device, ldp->ck_strip_fbs[i].fb, NULL);
		}
		if (ldp->ck_strip_fbs[i].view != VK_NULL_HANDLE) {
			vk->vkDestroyImageView(vk->device, ldp->ck_strip_fbs[i].view, NULL);
		}
	}
	ldp->ck_strip_fbs_count = 0;

	if (ldp->ck_fill_fb != VK_NULL_HANDLE)   vk->vkDestroyFramebuffer(vk->device, ldp->ck_fill_fb, NULL);
	if (ldp->ck_fill_view != VK_NULL_HANDLE) vk->vkDestroyImageView(vk->device, ldp->ck_fill_view, NULL);
	if (ldp->ck_fill_image != VK_NULL_HANDLE) vk->vkDestroyImage(vk->device, ldp->ck_fill_image, NULL);
	if (ldp->ck_fill_mem != VK_NULL_HANDLE)  vk->vkFreeMemory(vk->device, ldp->ck_fill_mem, NULL);

	if (ldp->ck_strip_view != VK_NULL_HANDLE) vk->vkDestroyImageView(vk->device, ldp->ck_strip_view, NULL);
	if (ldp->ck_strip_image != VK_NULL_HANDLE) vk->vkDestroyImage(vk->device, ldp->ck_strip_image, NULL);
	if (ldp->ck_strip_mem != VK_NULL_HANDLE)  vk->vkFreeMemory(vk->device, ldp->ck_strip_mem, NULL);

	if (ldp->ck_fill_rp != VK_NULL_HANDLE) vk->vkDestroyRenderPass(vk->device, ldp->ck_fill_rp, NULL);
	if (ldp->ck_strip_rp != VK_NULL_HANDLE) vk->vkDestroyRenderPass(vk->device, ldp->ck_strip_rp, NULL);

	std::memset(&ldp->ck_strip_fbs, 0, sizeof(ldp->ck_strip_fbs));
	ldp->ck_fill_fb = VK_NULL_HANDLE;
	ldp->ck_fill_view = VK_NULL_HANDLE;
	ldp->ck_fill_image = VK_NULL_HANDLE;
	ldp->ck_fill_mem = VK_NULL_HANDLE;
	ldp->ck_strip_view = VK_NULL_HANDLE;
	ldp->ck_strip_image = VK_NULL_HANDLE;
	ldp->ck_strip_mem = VK_NULL_HANDLE;
	ldp->ck_fill_rp = VK_NULL_HANDLE;
	ldp->ck_strip_rp = VK_NULL_HANDLE;
	ldp->ck_inited = false;
}


/*
 *
 * Compose-under-bg pipeline (preferred over chroma-key on Windows).
 *
 * Reuses ck_fill_image / ck_fill_view / ck_fill_fb / ck_fill_rp as the
 * intermediate target — ck_ensure_fill_target + ck_init_pipeline still
 * create those. Distinct pipeline + descriptor set with 2 SRVs.
 *
 * Cross-API sync note: WGC capture (~60 Hz, sub-ms copy) is much slower
 * than the consumer's render rate (~120 Hz). The producer's D3D11 context
 * is Flushed after every Copy. Without a GPU-level semaphore wait, the
 * consumer may very occasionally see a torn frame mid-copy; in practice
 * the temporal gap dwarfs the copy duration. Proper VK_KHR_external_
 * semaphore_win32 import via D3D12_FENCE handle type is a follow-up.
 *
 */

#ifdef _WIN32

static bool
compose_should_run(struct leia_display_processor *ldp)
{
	return ldp->bg_compose_enabled && ldp->bg_capture != nullptr && ldp->bg_view != VK_NULL_HANDLE;
}

// Import the bg_capture's shared NT-handle texture as VkImage + VkImageView.
// One-shot on session start; the imported memory's lifetime is tied to the DP.
static bool
compose_import_bg_image(struct leia_display_processor *ldp)
{
	struct vk_bundle *vk = ldp->vk;
	HANDLE handle = leia_bg_capture_get_shared_handle(ldp->bg_capture);
	if (handle == nullptr) {
		U_LOG_W("Leia VK DP: bg_capture has no shared handle");
		return false;
	}
	leia_bg_capture_get_size(ldp->bg_capture, &ldp->bg_w, &ldp->bg_h);
	if (ldp->bg_w == 0 || ldp->bg_h == 0) {
		U_LOG_W("Leia VK DP: bg_capture has zero size");
		return false;
	}

	// NT-handle import path: VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT.
	// Format must match the D3D11 staging tex (BGRA8).
	VkExternalMemoryImageCreateInfo ext_ci = {
	    .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
	    .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT,
	};
	VkImageCreateInfo image_ci = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
	    .pNext = &ext_ci,
	    .imageType = VK_IMAGE_TYPE_2D,
	    .format = VK_FORMAT_B8G8R8A8_UNORM,
	    .extent = {ldp->bg_w, ldp->bg_h, 1},
	    .mipLevels = 1,
	    .arrayLayers = 1,
	    .samples = VK_SAMPLE_COUNT_1_BIT,
	    .tiling = VK_IMAGE_TILING_OPTIMAL,
	    .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
	    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	};
	VkResult res = vk->vkCreateImage(vk->device, &image_ci, NULL, &ldp->bg_image);
	if (res != VK_SUCCESS) {
		U_LOG_W("Leia VK DP: bg vkCreateImage failed: %d", res);
		return false;
	}

	VkMemoryRequirements reqs = {};
	vk->vkGetImageMemoryRequirements(vk->device, ldp->bg_image, &reqs);

	VkImportMemoryWin32HandleInfoKHR import = {
	    .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
	    .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT,
	    .handle = handle,
	};
	VkMemoryDedicatedAllocateInfoKHR dedicated = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO_KHR,
	    .pNext = &import,
	    .image = ldp->bg_image,
	};
	/*
	 * runtime#879: an IMPORT must pick its memoryTypeIndex from
	 * VkMemoryWin32HandlePropertiesKHR::memoryTypeBits, not from the plain
	 * image requirements. Picking from reqs alone chose index 0 where the
	 * handle's legal set was 0x2 — validation's
	 * VUID-VkMemoryAllocateInfo-memoryTypeIndex-00645, 6 per run. Both
	 * constraints apply, so intersect. If the loader did not resolve the
	 * import-direction proc (pre-#879 runtime), fall back to the old
	 * behaviour rather than break the compose path.
	 */
	uint32_t legal_bits = reqs.memoryTypeBits;
	// Resolved locally: the vk_bundle crosses the plug-in ABI boundary, so no
	// new slot can be added to it (ADR-020 append-only), and its loader skips
	// the external-memory procs on this path anyway.
	PFN_vkGetMemoryWin32HandlePropertiesKHR get_handle_props =
	    (PFN_vkGetMemoryWin32HandlePropertiesKHR)vk->vkGetDeviceProcAddr(
	        vk->device, "vkGetMemoryWin32HandlePropertiesKHR");
	if (get_handle_props != NULL) {
		VkMemoryWin32HandlePropertiesKHR hp = {
		    .sType = VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR,
		};
		if (get_handle_props(
		        vk->device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT, handle, &hp) ==
		        VK_SUCCESS &&
		    hp.memoryTypeBits != 0) {
			legal_bits = hp.memoryTypeBits & reqs.memoryTypeBits;
			if (legal_bits == 0) {
				// Disjoint sets should not happen for a dedicated import;
				// trust the handle side, which is the spec-required one.
				legal_bits = hp.memoryTypeBits;
			}
		}
	}
	VkPhysicalDeviceMemoryProperties mp = {};
	vk->vkGetPhysicalDeviceMemoryProperties(vk->physical_device, &mp);
	uint32_t mti = UINT32_MAX;
	for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
		if ((legal_bits & (1u << i)) != 0) {
			mti = i;
			break;
		}
	}
	U_LOG_W("Leia VK DP #879: bg import — props_proc=%p legal_bits=0x%x (img 0x%x) -> mti=%u",
	        (void *)get_handle_props, legal_bits, reqs.memoryTypeBits, mti);
	if (mti == UINT32_MAX) {
		U_LOG_W("Leia VK DP: no memory type for bg import");
		vk->vkDestroyImage(vk->device, ldp->bg_image, NULL);
		ldp->bg_image = VK_NULL_HANDLE;
		return false;
	}
	VkMemoryAllocateInfo alloc = {
	    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
	    .pNext = &dedicated,
	    .allocationSize = reqs.size,
	    .memoryTypeIndex = mti,
	};
	res = vk->vkAllocateMemory(vk->device, &alloc, NULL, &ldp->bg_mem);
	if (res != VK_SUCCESS) {
		U_LOG_W("Leia VK DP: bg vkAllocateMemory failed: %d", res);
		vk->vkDestroyImage(vk->device, ldp->bg_image, NULL);
		ldp->bg_image = VK_NULL_HANDLE;
		return false;
	}
	res = vk->vkBindImageMemory(vk->device, ldp->bg_image, ldp->bg_mem, 0);
	if (res != VK_SUCCESS) {
		U_LOG_W("Leia VK DP: bg vkBindImageMemory failed: %d", res);
		vk->vkFreeMemory(vk->device, ldp->bg_mem, NULL);
		vk->vkDestroyImage(vk->device, ldp->bg_image, NULL);
		ldp->bg_mem = VK_NULL_HANDLE;
		ldp->bg_image = VK_NULL_HANDLE;
		return false;
	}

	VkImageViewCreateInfo vi = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
	    .image = ldp->bg_image,
	    .viewType = VK_IMAGE_VIEW_TYPE_2D,
	    .format = VK_FORMAT_B8G8R8A8_UNORM,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	res = vk->vkCreateImageView(vk->device, &vi, NULL, &ldp->bg_view);
	if (res != VK_SUCCESS) {
		U_LOG_W("Leia VK DP: bg vkCreateImageView failed: %d", res);
		vk->vkFreeMemory(vk->device, ldp->bg_mem, NULL);
		vk->vkDestroyImage(vk->device, ldp->bg_image, NULL);
		ldp->bg_mem = VK_NULL_HANDLE;
		ldp->bg_image = VK_NULL_HANDLE;
		return false;
	}

	U_LOG_W("Leia VK DP: bg D3D11 texture imported (%ux%u)", ldp->bg_w, ldp->bg_h);
	return true;
}


/*
 *
 * #539 — CPU staging-upload fallback for the background image.
 *
 * Zero-copy import (compose_import_bg_image) stays the first choice. When it is
 * impossible — the device does not enable VK_KHR_external_memory_win32, or the
 * ICD rejects the D3D11 shared handle (Adreno X2 on Windows-on-ARM:
 * vkAllocateMemory → VK_ERROR_OUT_OF_DEVICE_MEMORY) — the capture's pixels
 * reach Vulkan through the CPU instead:
 *
 *   capture D3D11 device: staging tex → (GenerateMips, 1/2^shift) → STAGING
 *     tex, queued once per capture generation (WGC cadence, <= 15 Hz)
 *   compositor thread: Map(DO_NOT_WAIT) → host-visible VkBuffer (memcpy)
 *   compositor cmd buffer: barrier → vkCmdCopyBufferToImage → vkCmdSetEvent
 *     → barrier to SHADER_READ_ONLY — the same queue the compose pass samples
 *     on, so ordinary pipeline barriers order the copy against earlier frames'
 *     reads of bg_image.
 *
 * Everything downstream (compose-under-bg, the alpha-gate's bg binding) sees an
 * ordinary bg_view and is unchanged.
 *
 */

//! LEIA_DP_BG_FORCE_CPU_UPLOAD=1 — skip the import and use the CPU fallback
//! (A/B testing the #539 path on a GPU whose import works).
static bool
env_bg_force_cpu(void)
{
	const char *v = getenv("LEIA_DP_BG_FORCE_CPU_UPLOAD");
	return v != NULL && (v[0] == '1' || v[0] == 't' || v[0] == 'T');
}

//! LEIA_DP_BG_CPU_SHIFT=N — readback reduction 1/2^N (0..3). Default 1 (half
//! resolution: a 3840x2160 monitor reads back 1920x1080, ~8 MB per update).
static uint32_t
env_bg_cpu_shift(void)
{
	const char *v = getenv("LEIA_DP_BG_CPU_SHIFT");
	if (v == NULL || v[0] < '0' || v[0] > '3' || v[1] != '\0') {
		return 1;
	}
	return (uint32_t)(v[0] - '0');
}

//! Is VK_KHR_external_memory_win32 enabled on this device? Its import
//! direction has no entry point of its own, so the export proc stands in
//! (the runtime's vk_has_external_memory_win32 does the same).
static bool
device_has_external_memory_win32(struct vk_bundle *vk)
{
	return vk->vkGetDeviceProcAddr(vk->device, "vkGetMemoryWin32HandleKHR") != NULL;
}

static uint32_t
find_memory_type(struct vk_bundle *vk, uint32_t type_bits, VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred)
{
	VkPhysicalDeviceMemoryProperties mp = {};
	vk->vkGetPhysicalDeviceMemoryProperties(vk->physical_device, &mp);
	uint32_t fallback = UINT32_MAX;
	for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
		if ((type_bits & (1u << i)) == 0) {
			continue;
		}
		const VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
		if ((f & required) != required) {
			continue;
		}
		if ((f & preferred) == preferred) {
			return i;
		}
		if (fallback == UINT32_MAX) {
			fallback = i;
		}
	}
	return fallback;
}

static void
compose_release_bg_cpu(struct leia_display_processor *ldp)
{
	struct vk_bundle *vk = ldp->vk;
	for (int i = 0; i < 2; i++) {
		auto &b = ldp->bg_cpu_buf[i];
		if (b.ev != VK_NULL_HANDLE && ldp->pfn_destroy_event != NULL) {
			ldp->pfn_destroy_event(vk->device, b.ev, NULL);
		}
		if (b.map != NULL) {
			vk->vkUnmapMemory(vk->device, b.mem);
		}
		if (b.buf != VK_NULL_HANDLE) {
			vk->vkDestroyBuffer(vk->device, b.buf, NULL);
		}
		if (b.mem != VK_NULL_HANDLE) {
			vk->vkFreeMemory(vk->device, b.mem, NULL);
		}
	}
	std::memset(&ldp->bg_cpu_buf, 0, sizeof(ldp->bg_cpu_buf));
	ldp->bg_cpu = false;
	ldp->bg_cpu_initialized = false;
}

/*!
 * Build the CPU-fed bg_image/bg_view + the two upload buffers, and arm the
 * capture's readback. On failure everything created here is released and the
 * caller stays opaque, exactly as before #539.
 */
static bool
compose_create_bg_cpu(struct leia_display_processor *ldp, const char *why)
{
	struct vk_bundle *vk = ldp->vk;
	VkResult res;

	ldp->pfn_create_event = (PFN_vkCreateEvent)vk->vkGetDeviceProcAddr(vk->device, "vkCreateEvent");
	ldp->pfn_destroy_event = (PFN_vkDestroyEvent)vk->vkGetDeviceProcAddr(vk->device, "vkDestroyEvent");
	ldp->pfn_get_event_status = (PFN_vkGetEventStatus)vk->vkGetDeviceProcAddr(vk->device, "vkGetEventStatus");
	ldp->pfn_reset_event = (PFN_vkResetEvent)vk->vkGetDeviceProcAddr(vk->device, "vkResetEvent");
	ldp->pfn_cmd_set_event = (PFN_vkCmdSetEvent)vk->vkGetDeviceProcAddr(vk->device, "vkCmdSetEvent");
	if (ldp->pfn_create_event == NULL || ldp->pfn_destroy_event == NULL || ldp->pfn_get_event_status == NULL ||
	    ldp->pfn_reset_event == NULL || ldp->pfn_cmd_set_event == NULL) {
		U_LOG_W("Leia VK DP #539: VkEvent entry points unresolved — no CPU upload fallback");
		return false;
	}

	const uint32_t shift = env_bg_cpu_shift();
	uint32_t w = 0, h = 0;
	if (!leia_bg_capture_enable_cpu_readback(ldp->bg_capture, shift, &w, &h) || w == 0 || h == 0) {
		U_LOG_W("Leia VK DP #539: capture CPU readback could not be armed — no CPU upload fallback");
		return false;
	}
	uint32_t mon_w = 0, mon_h = 0;
	leia_bg_capture_get_size(ldp->bg_capture, &mon_w, &mon_h);
	ldp->bg_w = w;
	ldp->bg_h = h;
	ldp->bg_cpu = true; // from here on compose_release_bg_cpu undoes partial state
	ldp->bg_cpu_row_bytes = w * 4u;
	ldp->bg_cpu_buf_size = (VkDeviceSize)ldp->bg_cpu_row_bytes * h;

	// Plug-in-owned sampled image, same format as the D3D11 capture (BGRA8),
	// so the readback bytes copy straight in.
	VkImageCreateInfo image_ci = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
	    .imageType = VK_IMAGE_TYPE_2D,
	    .format = VK_FORMAT_B8G8R8A8_UNORM,
	    .extent = {w, h, 1},
	    .mipLevels = 1,
	    .arrayLayers = 1,
	    .samples = VK_SAMPLE_COUNT_1_BIT,
	    .tiling = VK_IMAGE_TILING_OPTIMAL,
	    .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
	    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	};
	res = vk->vkCreateImage(vk->device, &image_ci, NULL, &ldp->bg_image);
	if (res != VK_SUCCESS) {
		U_LOG_W("Leia VK DP #539: bg vkCreateImage failed: %d", res);
		goto fail;
	}
	{
		VkMemoryRequirements reqs = {};
		vk->vkGetImageMemoryRequirements(vk->device, ldp->bg_image, &reqs);
		VkMemoryAllocateInfo ai = {
		    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		    .allocationSize = reqs.size,
		    .memoryTypeIndex =
		        find_memory_type(vk, reqs.memoryTypeBits, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
		};
		if (ai.memoryTypeIndex == UINT32_MAX) {
			U_LOG_W("Leia VK DP #539: no memory type for the bg image");
			goto fail;
		}
		res = vk->vkAllocateMemory(vk->device, &ai, NULL, &ldp->bg_mem);
		if (res != VK_SUCCESS) {
			U_LOG_W("Leia VK DP #539: bg image vkAllocateMemory failed: %d", res);
			goto fail;
		}
		res = vk->vkBindImageMemory(vk->device, ldp->bg_image, ldp->bg_mem, 0);
		if (res != VK_SUCCESS) {
			U_LOG_W("Leia VK DP #539: bg vkBindImageMemory failed: %d", res);
			goto fail;
		}
	}
	{
		VkImageViewCreateInfo vi = {
		    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
		    .image = ldp->bg_image,
		    .viewType = VK_IMAGE_VIEW_TYPE_2D,
		    .format = VK_FORMAT_B8G8R8A8_UNORM,
		    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
		};
		res = vk->vkCreateImageView(vk->device, &vi, NULL, &ldp->bg_view);
		if (res != VK_SUCCESS) {
			U_LOG_W("Leia VK DP #539: bg vkCreateImageView failed: %d", res);
			goto fail;
		}
	}

	ldp->bg_cpu_coherent = true;
	for (int i = 0; i < 2; i++) {
		auto &b = ldp->bg_cpu_buf[i];
		VkBufferCreateInfo bi = {
		    .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
		    .size = ldp->bg_cpu_buf_size,
		    .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
		    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
		};
		res = vk->vkCreateBuffer(vk->device, &bi, NULL, &b.buf);
		if (res != VK_SUCCESS) {
			U_LOG_W("Leia VK DP #539: upload vkCreateBuffer failed: %d", res);
			goto fail;
		}
		VkMemoryRequirements reqs = {};
		vk->vkGetBufferMemoryRequirements(vk->device, b.buf, &reqs);
		const uint32_t mti = find_memory_type(vk, reqs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
		                                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
		if (mti == UINT32_MAX) {
			U_LOG_W("Leia VK DP #539: no host-visible memory type for the upload buffer");
			goto fail;
		}
		VkPhysicalDeviceMemoryProperties mp = {};
		vk->vkGetPhysicalDeviceMemoryProperties(vk->physical_device, &mp);
		if ((mp.memoryTypes[mti].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) == 0) {
			ldp->bg_cpu_coherent = false;
		}
		VkMemoryAllocateInfo ai = {
		    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		    .allocationSize = reqs.size,
		    .memoryTypeIndex = mti,
		};
		res = vk->vkAllocateMemory(vk->device, &ai, NULL, &b.mem);
		if (res != VK_SUCCESS) {
			U_LOG_W("Leia VK DP #539: upload buffer vkAllocateMemory failed: %d", res);
			goto fail;
		}
		res = vk->vkBindBufferMemory(vk->device, b.buf, b.mem, 0);
		if (res != VK_SUCCESS) {
			U_LOG_W("Leia VK DP #539: upload vkBindBufferMemory failed: %d", res);
			goto fail;
		}
		res = vk->vkMapMemory(vk->device, b.mem, 0, VK_WHOLE_SIZE, 0, &b.map);
		if (res != VK_SUCCESS) {
			b.map = NULL;
			U_LOG_W("Leia VK DP #539: upload vkMapMemory failed: %d", res);
			goto fail;
		}
		VkEventCreateInfo ei = {.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
		res = ldp->pfn_create_event(vk->device, &ei, NULL, &b.ev);
		if (res != VK_SUCCESS) {
			U_LOG_W("Leia VK DP #539: vkCreateEvent failed: %d", res);
			goto fail;
		}
	}

	U_LOG_W("Leia VK DP #539: bg D3D11 import unavailable (%s) — using the CPU staging-upload fallback: "
	        "%ux%u monitor read back at %ux%u (1/%u, LEIA_DP_BG_CPU_SHIFT=%u) once per capture generation, "
	        "uploaded via host-visible buffer + vkCmdCopyBufferToImage%s; it feeds the pre-weave compose, "
	        "and the alpha-gate keeps the holes live (runtime #2708)",
	        why, mon_w, mon_h, w, h, 1u << shift, shift, ldp->bg_cpu_coherent ? "" : " (non-coherent, flushed)");
	return true;

fail:
	compose_release_bg_cpu(ldp);
	if (ldp->bg_view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, ldp->bg_view, NULL);
		ldp->bg_view = VK_NULL_HANDLE;
	}
	if (ldp->bg_image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, ldp->bg_image, NULL);
		ldp->bg_image = VK_NULL_HANDLE;
	}
	if (ldp->bg_mem != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, ldp->bg_mem, NULL);
		ldp->bg_mem = VK_NULL_HANDLE;
	}
	return false;
}

/*!
 * Per frame (compose path, CPU fallback only): reclaim upload buffers the GPU
 * has finished with, upload the newest finished readback if there is one, and
 * make sure bg_image is in SHADER_READ_ONLY_OPTIMAL before anything samples
 * it. Recorded into @p cmd ahead of the compose pass.
 */
static void
compose_bg_cpu_record(struct leia_display_processor *ldp, VkCommandBuffer cmd)
{
	struct vk_bundle *vk = ldp->vk;
	const uint64_t now = os_monotonic_get_ns();

	// 1. Reclaim. A SET event means the copy that read this buffer executed.
	// A buffer whose command buffer was never submitted (a dropped frame)
	// would stay busy forever; after 2 s nothing can still be executing it.
	int free_i = -1;
	for (int i = 0; i < 2; i++) {
		auto &b = ldp->bg_cpu_buf[i];
		if (b.in_flight) {
			const VkResult st = ldp->pfn_get_event_status(vk->device, b.ev);
			const bool stale = (now - b.record_ns) > 2000000000ull;
			if (st == VK_EVENT_SET || stale) {
				if (st != VK_EVENT_SET && !ldp->bg_cpu_stuck_logged) {
					ldp->bg_cpu_stuck_logged = true;
					U_LOG_W("Leia VK DP #539: an upload buffer's copy never executed within 2 s "
					        "(command buffer dropped?) — reclaiming it; not logged again");
				}
				ldp->pfn_reset_event(vk->device, b.ev);
				b.in_flight = false;
			}
		}
		if (!b.in_flight && free_i < 0) {
			free_i = i;
		}
	}

	// 2. Upload the newest finished readback, if any.
	uint64_t gen = 0;
	if (free_i >= 0 &&
	    leia_bg_capture_cpu_fetch(ldp->bg_capture, ldp->bg_cpu_buf[free_i].map, ldp->bg_cpu_row_bytes, &gen)) {
		auto &b = ldp->bg_cpu_buf[free_i];
		if (!ldp->bg_cpu_coherent) {
			VkMappedMemoryRange r = {
			    .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
			    .memory = b.mem,
			    .offset = 0,
			    .size = VK_WHOLE_SIZE,
			};
			vk->vkFlushMappedMemoryRanges(vk->device, 1, &r);
		}
		// Host writes before vkQueueSubmit are visible to the device (the
		// submit is an implicit host-write domain operation), so the copy
		// needs no host barrier. The image barrier orders the copy after
		// every earlier sample of bg_image on this queue (WAR).
		VkImageMemoryBarrier to_dst = {
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = 0,
		    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
		    .oldLayout = ldp->bg_cpu_initialized ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
		                                         : VK_IMAGE_LAYOUT_UNDEFINED,
		    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		    .image = ldp->bg_image,
		    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
		};
		vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
		                         0, NULL, 0, NULL, 1, &to_dst);
		VkBufferImageCopy region = {
		    .bufferOffset = 0,
		    .bufferRowLength = ldp->bg_w,
		    .bufferImageHeight = ldp->bg_h,
		    .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
		    .imageOffset = {0, 0, 0},
		    .imageExtent = {ldp->bg_w, ldp->bg_h, 1},
		};
		vk->vkCmdCopyBufferToImage(cmd, b.buf, ldp->bg_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
		ldp->pfn_cmd_set_event(cmd, b.ev, VK_PIPELINE_STAGE_TRANSFER_BIT);
		VkImageMemoryBarrier to_read = {
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
		    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
		    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		    .image = ldp->bg_image,
		    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
		};
		vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
		                         0, NULL, 0, NULL, 1, &to_read);
		b.in_flight = true;
		b.record_ns = now;
		ldp->bg_cpu_initialized = true;
		if (!ldp->bg_cpu_first_logged) {
			ldp->bg_cpu_first_logged = true;
			U_LOG_W("Leia VK DP #539: first CPU background upload recorded (capture generation %llu, %ux%u)",
			        (unsigned long long)gen, ldp->bg_w, ldp->bg_h);
		}
		return;
	}

	// 3. Nothing uploaded yet: give bg_image defined (black) contents and the
	// layout every sampler expects, once.
	if (!ldp->bg_cpu_initialized) {
		VkImageMemoryBarrier to_dst = {
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = 0,
		    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
		    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
		    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		    .image = ldp->bg_image,
		    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
		};
		vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
		                         NULL, 0, NULL, 1, &to_dst);
		VkClearColorValue black = {};
		VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		vk->vkCmdClearColorImage(cmd, ldp->bg_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
		VkImageMemoryBarrier to_read = to_dst;
		to_read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		to_read.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		to_read.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		to_read.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
		                         0, NULL, 0, NULL, 1, &to_read);
		ldp->bg_cpu_initialized = true;
	}
}

// Build compose-specific descriptor layout / pipeline layout / sampler /
// descriptor pool / pipeline. Reuses ck_fill_rp as the render pass (same
// R8G8B8A8_UNORM attachment). Requires ck_init_pipeline to have run first
// so ck_fill_rp exists. Idempotent.
static bool
compose_init_pipeline(struct leia_display_processor *ldp)
{
	if (ldp->compose_inited) return true;
	if (ldp->ck_fill_rp == VK_NULL_HANDLE) {
		U_LOG_W("Leia VK DP: compose_init_pipeline before ck_fill_rp exists");
		return false;
	}

	struct vk_bundle *vk = ldp->vk;
	VkResult res;

	// 3-binding descriptor set: atlas (0) + bg/desktop (1) + 2D-under backdrop
	// (2, #491 part 3).
	{
		VkDescriptorSetLayoutBinding bs[3] = {
		    {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		     .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT},
		    {.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		     .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT},
		    {.binding = 2, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		     .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT},
		};
		VkDescriptorSetLayoutCreateInfo ci = {
		    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
		    .bindingCount = 3, .pBindings = bs,
		};
		res = vk->vkCreateDescriptorSetLayout(vk->device, &ci, NULL, &ldp->compose_desc_layout);
		if (res != VK_SUCCESS) {
			U_LOG_E("Leia VK DP: compose desc layout failed: %d", res);
			return false;
		}
	}

	// Push constants: 2*vec2 + uvec2 + uvec2 pad = 32 bytes (no more chroma_rgb
	// — alpha-gate handles transparency holes, not the compose shader).
	{
		VkPushConstantRange pc = {
		    .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
		    .offset = 0,
		    .size = 32,
		};
		VkPipelineLayoutCreateInfo pli = {
		    .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
		    .setLayoutCount = 1, .pSetLayouts = &ldp->compose_desc_layout,
		    .pushConstantRangeCount = 1, .pPushConstantRanges = &pc,
		};
		res = vk->vkCreatePipelineLayout(vk->device, &pli, NULL, &ldp->compose_pipeline_layout);
		if (res != VK_SUCCESS) {
			U_LOG_E("Leia VK DP: compose pipeline layout failed: %d", res);
			return false;
		}
	}

	// Linear sampler.
	{
		VkSamplerCreateInfo si = {
		    .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
		    .magFilter = VK_FILTER_LINEAR,
		    .minFilter = VK_FILTER_LINEAR,
		    .mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
		    .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
		    .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
		    .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
		    .maxLod = 1.0f,
		};
		res = vk->vkCreateSampler(vk->device, &si, NULL, &ldp->compose_sampler);
		if (res != VK_SUCCESS) {
			U_LOG_E("Leia VK DP: compose sampler failed: %d", res);
			return false;
		}
	}

	// Descriptor pool + 1 set.
	{
		VkDescriptorPoolSize size = {
		    .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		    .descriptorCount = 3, // atlas + bg + backdrop (#491 part 3)
		};
		VkDescriptorPoolCreateInfo dpi = {
		    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
		    .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &size,
		};
		res = vk->vkCreateDescriptorPool(vk->device, &dpi, NULL, &ldp->compose_desc_pool);
		if (res != VK_SUCCESS) {
			U_LOG_E("Leia VK DP: compose desc pool failed: %d", res);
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
			U_LOG_E("Leia VK DP: compose desc set alloc failed: %d", res);
			return false;
		}
	}

	// Bind the bg view to slot 1 once — it doesn't change across frames. Also
	// seed slot 2 (#491 part 3 backdrop) with the bg view as a valid dummy so
	// the set is fully written before first use; compose_run_pre_weave
	// overwrites slot 2 per-frame with the real backdrop when one is present
	// (and gates sampling via the has_backdrop push constant otherwise).
	{
		VkDescriptorImageInfo info = {
		    .sampler = ldp->compose_sampler,
		    .imageView = ldp->bg_view,
		    .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		};
		VkWriteDescriptorSet w[2] = {
		    {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
		     .dstSet = ldp->compose_set,
		     .dstBinding = 1,
		     .descriptorCount = 1,
		     .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		     .pImageInfo = &info},
		    {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
		     .dstSet = ldp->compose_set,
		     .dstBinding = 2,
		     .descriptorCount = 1,
		     .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		     .pImageInfo = &info},
		};
		vk->vkUpdateDescriptorSets(vk->device, 2, w, 0, NULL);
	}

	// Build pipeline.
	VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
	res = ck_create_shader_module(vk, shaders_fullscreen_tri_vert,
	                              sizeof(shaders_fullscreen_tri_vert), &vs);
	if (res != VK_SUCCESS) {
		U_LOG_E("Leia VK DP: compose vs create failed: %d", res);
		return false;
	}
	res = ck_create_shader_module(vk, shaders_compose_under_bg_frag,
	                              sizeof(shaders_compose_under_bg_frag), &fs);
	if (res != VK_SUCCESS) {
		U_LOG_E("Leia VK DP: compose fs create failed: %d", res);
		vk->vkDestroyShaderModule(vk->device, vs, NULL);
		return false;
	}

	VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	VkPipelineInputAssemblyStateCreateInfo ia = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
	    .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
	};
	VkPipelineViewportStateCreateInfo vps = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
	    .viewportCount = 1, .scissorCount = 1,
	};
	VkPipelineRasterizationStateCreateInfo rs = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
	    .polygonMode = VK_POLYGON_MODE_FILL,
	    .cullMode = VK_CULL_MODE_NONE,
	    .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
	    .lineWidth = 1.0f,
	};
	VkPipelineMultisampleStateCreateInfo ms = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
	    .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
	};
	VkPipelineColorBlendAttachmentState ba = {
	    .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
	                      VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
	};
	VkPipelineColorBlendStateCreateInfo cb = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
	    .attachmentCount = 1, .pAttachments = &ba,
	};
	VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
	VkPipelineDynamicStateCreateInfo dynstate = {
	    .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
	    .dynamicStateCount = 2, .pDynamicStates = dyn,
	};
	VkPipelineShaderStageCreateInfo stages[2] = {
	    {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
	     .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
	    {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
	     .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"},
	};
	VkGraphicsPipelineCreateInfo pi = {
	    .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
	    .stageCount = 2, .pStages = stages,
	    .pVertexInputState = &vi,
	    .pInputAssemblyState = &ia,
	    .pViewportState = &vps,
	    .pRasterizationState = &rs,
	    .pMultisampleState = &ms,
	    .pColorBlendState = &cb,
	    .pDynamicState = &dynstate,
	    .layout = ldp->compose_pipeline_layout,
	    .renderPass = ldp->ck_fill_rp,
	    .subpass = 0,
	};
	res = vk->vkCreateGraphicsPipelines(vk->device, VK_NULL_HANDLE, 1, &pi, NULL, &ldp->compose_pipeline);
	vk->vkDestroyShaderModule(vk->device, fs, NULL);
	vk->vkDestroyShaderModule(vk->device, vs, NULL);
	if (res != VK_SUCCESS) {
		U_LOG_E("Leia VK DP: compose pipeline create failed: %d", res);
		return false;
	}

	// Alpha-gate pipeline — pairs with compose pass. Reuses ck_strip_rp as
	// the output render pass (writes swap-chain image, finalLayout =
	// PRESENT_SRC_KHR), and the ck_strip_image / ck_strip_view backbuffer
	// copy plumbing. Distinct descriptor set (2 image samplers — backbuffer
	// copy + atlas) and push constants (tile_count).
	if (ldp->alpha_gate_pipeline == VK_NULL_HANDLE) {
		// 4-binding descriptor set: backbuffer (0) + atlas (1) + 2D-under
		// backdrop (2, #491 part 3) + captured desktop (3, #116 flatten).
		{
			VkDescriptorSetLayoutBinding bs[4] = {
			    {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
			     .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT},
			    {.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
			     .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT},
			    {.binding = 2, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
			     .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT},
			    {.binding = 3, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
			     .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT},
			};
			VkDescriptorSetLayoutCreateInfo ci = {
			    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
			    .bindingCount = 4, .pBindings = bs,
			};
			res = vk->vkCreateDescriptorSetLayout(vk->device, &ci, NULL, &ldp->alpha_gate_desc_layout);
			if (res != VK_SUCCESS) {
				U_LOG_E("Leia VK DP: alpha-gate desc layout failed: %d", res);
				return false;
			}
		}
		// Push constants: uvec2 tile_count + uint has_backdrop + uint flatten +
		// vec2 strip_uv_scale (#602) + vec2 bg_uv_origin + vec2 bg_uv_extent
		// (#116) + vec2 canvas_uv_origin + vec2 canvas_uv_extent (#121)
		// + vec2 canvas_px (exact-texel read when a tile is 1:1) = 64 bytes.
		{
			VkPushConstantRange pc = {
			    .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
			    .offset = 0,
			    .size = 64,
			};
			VkPipelineLayoutCreateInfo pli = {
			    .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
			    .setLayoutCount = 1, .pSetLayouts = &ldp->alpha_gate_desc_layout,
			    .pushConstantRangeCount = 1, .pPushConstantRanges = &pc,
			};
			res = vk->vkCreatePipelineLayout(vk->device, &pli, NULL, &ldp->alpha_gate_pipeline_layout);
			if (res != VK_SUCCESS) {
				U_LOG_E("Leia VK DP: alpha-gate pipeline layout failed: %d", res);
				return false;
			}
		}
		// Descriptor pool + 1 set.
		{
			VkDescriptorPoolSize size = {
			    .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
			    .descriptorCount = 4, // backbuffer + atlas + backdrop + bg (#116)
			};
			VkDescriptorPoolCreateInfo dpi = {
			    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
			    .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &size,
			};
			res = vk->vkCreateDescriptorPool(vk->device, &dpi, NULL, &ldp->alpha_gate_desc_pool);
			if (res != VK_SUCCESS) {
				U_LOG_E("Leia VK DP: alpha-gate desc pool failed: %d", res);
				return false;
			}
			VkDescriptorSetAllocateInfo ai = {
			    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
			    .descriptorPool = ldp->alpha_gate_desc_pool,
			    .descriptorSetCount = 1,
			    .pSetLayouts = &ldp->alpha_gate_desc_layout,
			};
			res = vk->vkAllocateDescriptorSets(vk->device, &ai, &ldp->alpha_gate_set);
			if (res != VK_SUCCESS) {
				U_LOG_E("Leia VK DP: alpha-gate desc set alloc failed: %d", res);
				return false;
			}
		}
		// Build pipeline against ck_strip_rp (writes swap-chain image).
		VkShaderModule ag_vs = VK_NULL_HANDLE, ag_fs = VK_NULL_HANDLE;
		res = ck_create_shader_module(vk, shaders_fullscreen_tri_vert,
		                              sizeof(shaders_fullscreen_tri_vert), &ag_vs);
		if (res != VK_SUCCESS) {
			U_LOG_E("Leia VK DP: alpha-gate vs create failed: %d", res);
			return false;
		}
		res = ck_create_shader_module(vk, shaders_alpha_gate_frag,
		                              sizeof(shaders_alpha_gate_frag), &ag_fs);
		if (res != VK_SUCCESS) {
			U_LOG_E("Leia VK DP: alpha-gate fs create failed: %d", res);
			vk->vkDestroyShaderModule(vk->device, ag_vs, NULL);
			return false;
		}

		VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
		VkPipelineInputAssemblyStateCreateInfo ia = {
		    .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
		    .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
		};
		VkPipelineViewportStateCreateInfo vps = {
		    .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
		    .viewportCount = 1, .scissorCount = 1,
		};
		VkPipelineRasterizationStateCreateInfo rs = {
		    .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
		    .polygonMode = VK_POLYGON_MODE_FILL,
		    .cullMode = VK_CULL_MODE_NONE,
		    .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
		    .lineWidth = 1.0f,
		};
		VkPipelineMultisampleStateCreateInfo ms = {
		    .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
		    .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
		};
		VkPipelineColorBlendAttachmentState ba = {
		    .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
		                      VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
		};
		VkPipelineColorBlendStateCreateInfo cb = {
		    .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
		    .attachmentCount = 1, .pAttachments = &ba,
		};
		VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
		VkPipelineDynamicStateCreateInfo dynstate = {
		    .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
		    .dynamicStateCount = 2, .pDynamicStates = dyn,
		};
		VkPipelineShaderStageCreateInfo stages[2] = {
		    {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
		     .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = ag_vs, .pName = "main"},
		    {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
		     .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = ag_fs, .pName = "main"},
		};
		VkGraphicsPipelineCreateInfo pi = {
		    .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
		    .stageCount = 2, .pStages = stages,
		    .pVertexInputState = &vi,
		    .pInputAssemblyState = &ia,
		    .pViewportState = &vps,
		    .pRasterizationState = &rs,
		    .pMultisampleState = &ms,
		    .pColorBlendState = &cb,
		    .pDynamicState = &dynstate,
		    .layout = ldp->alpha_gate_pipeline_layout,
		    .renderPass = ldp->ck_strip_rp,
		    .subpass = 0,
		};
		res = vk->vkCreateGraphicsPipelines(vk->device, VK_NULL_HANDLE, 1, &pi, NULL, &ldp->alpha_gate_pipeline);
		vk->vkDestroyShaderModule(vk->device, ag_fs, NULL);
		vk->vkDestroyShaderModule(vk->device, ag_vs, NULL);
		if (res != VK_SUCCESS) {
			U_LOG_E("Leia VK DP: alpha-gate pipeline create failed: %d", res);
			return false;
		}
	}

	ldp->compose_inited = true;
	U_LOG_W("Leia VK DP: compose-under-bg + alpha-gate pipelines ready");
	return true;
}

// Pre-weave compose. Polls WGC, transitions bg → SHADER_READ once, renders the
// compose pass into ck_fill_image. Returns ck_fill_view for the weaver.
static VkImageView
compose_run_pre_weave(struct leia_display_processor *ldp,
                      VkCommandBuffer cmd,
                      VkImageView atlas_view,
                      uint32_t atlas_w,
                      uint32_t atlas_h,
                      uint32_t tile_columns,
                      uint32_t tile_rows)
{
	struct vk_bundle *vk = ldp->vk;
	if (!ck_ensure_fill_target(ldp, atlas_w, atlas_h)) return VK_NULL_HANDLE;
	if (!compose_init_pipeline(ldp)) return VK_NULL_HANDLE;

	float bg_origin[2] = {0.0f, 0.0f};
	float bg_extent[2] = {0.0f, 0.0f};
	uint64_t unused = 0;
	bool have_bg = leia_bg_capture_poll(ldp->bg_capture, bg_origin, bg_extent, &unused);
	if (ldp->bg_cpu) {
		// #539: upload the newest readback (and define bg_image's layout on
		// first use) BEFORE the early-out: the post-weave gate samples bg_view
		// even on a frame whose compose is skipped.
		compose_bg_cpu_record(ldp, cmd);
	}
	if (!have_bg) {
		return VK_NULL_HANDLE;
	}

	// First-use barrier on the imported bg image: UNDEFINED → SHADER_READ_ONLY.
	// Subsequent frames keep it in SHADER_READ_ONLY (the D3D11 producer writes
	// through the shared memory without going through VK layouts). The #539
	// CPU-fed image manages its own layout (compose_bg_cpu_record).
	static thread_local bool bg_transitioned = false;
	if (!bg_transitioned && !ldp->bg_cpu) {
		VkImageMemoryBarrier b = {
		    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		    .srcAccessMask = 0,
		    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
		    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
		    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		    .image = ldp->bg_image,
		    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
		};
		vk->vkCmdPipelineBarrier(cmd,
		    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
		    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
		    0, 0, NULL, 0, NULL, 1, &b);
		bg_transitioned = true;
	}

	// Refresh atlas SRV in compose set (slot 0). bg SRV (slot 1) is stable.
	VkDescriptorImageInfo atlas_info = {
	    .sampler = ldp->compose_sampler,
	    .imageView = atlas_view,
	    .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	};
	VkWriteDescriptorSet w = {
	    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
	    .dstSet = ldp->compose_set,
	    .dstBinding = 0,
	    .descriptorCount = 1,
	    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
	    .pImageInfo = &atlas_info,
	};
	vk->vkUpdateDescriptorSets(vk->device, 1, &w, 0, NULL);

	// #491 part 3 — refresh slot 2 with the runtime's flattened 2D-under
	// backdrop when present (same VkDevice → sampled directly). Gated by
	// has_backdrop below; when absent the slot keeps its dummy and is ignored.
	const bool have_backdrop = (ldp->backdrop_view != VK_NULL_HANDLE);
	if (have_backdrop) {
		VkDescriptorImageInfo bd_info = {
		    .sampler = ldp->compose_sampler,
		    .imageView = ldp->backdrop_view,
		    .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		};
		VkWriteDescriptorSet bw = {
		    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
		    .dstSet = ldp->compose_set,
		    .dstBinding = 2,
		    .descriptorCount = 1,
		    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		    .pImageInfo = &bd_info,
		};
		vk->vkUpdateDescriptorSets(vk->device, 1, &bw, 0, NULL);

		static bool logged = false;
		if (!logged) {
			logged = true;
			U_LOG_W("Leia VK DP #491 part3: compositing 2D-under backdrop %ux%u over desktop",
			        ldp->backdrop_w, ldp->backdrop_h);
		}
	}

	// ck_fill_image UNDEFINED → COLOR_ATTACHMENT.
	VkImageMemoryBarrier pre = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
	    .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	    .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    .image = ldp->ck_fill_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd,
	    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
	    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	    0, 0, NULL, 0, NULL, 1, &pre);

	VkRenderPassBeginInfo rpbi = {
	    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
	    .renderPass = ldp->ck_fill_rp,
	    .framebuffer = ldp->ck_fill_fb,
	    .renderArea = {{0, 0}, {atlas_w, atlas_h}},
	};
	vk->vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

	vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ldp->compose_pipeline);
	vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
	                             ldp->compose_pipeline_layout, 0, 1, &ldp->compose_set, 0, NULL);

	struct {
		float bg_uv_origin[2];
		float bg_uv_extent[2];
		uint32_t tile_count[2];
		uint32_t has_backdrop; // #491 part 3 — 1 ⟹ composite backdrop over desktop
		uint32_t pad;
	} push = {};
	push.bg_uv_origin[0] = bg_origin[0]; push.bg_uv_origin[1] = bg_origin[1];
	push.bg_uv_extent[0] = bg_extent[0]; push.bg_uv_extent[1] = bg_extent[1];
	ldp->bg_uv_last[0] = bg_origin[0]; ldp->bg_uv_last[1] = bg_origin[1]; // #116
	ldp->bg_uv_last[2] = bg_extent[0]; ldp->bg_uv_last[3] = bg_extent[1];
	push.tile_count[0] = tile_columns;   push.tile_count[1] = tile_rows;
	push.has_backdrop = have_backdrop ? 1u : 0u;
	vk->vkCmdPushConstants(cmd, ldp->compose_pipeline_layout,
	                        VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);

	VkViewport vp = {0.0f, 0.0f, (float)atlas_w, (float)atlas_h, 0.0f, 1.0f};
	VkRect2D sc = {{0, 0}, {atlas_w, atlas_h}};
	vk->vkCmdSetViewport(cmd, 0, 1, &vp);
	vk->vkCmdSetScissor(cmd, 0, 1, &sc);

	vk->vkCmdDraw(cmd, 3, 1, 0, 0);
	vk->vkCmdEndRenderPass(cmd);

	// ck_fill_image COLOR_ATTACHMENT → SHADER_READ for weaver.
	VkImageMemoryBarrier post = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
	    .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    .image = ldp->ck_fill_image,
	    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
	};
	vk->vkCmdPipelineBarrier(cmd,
	    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
	    0, 0, NULL, 0, NULL, 1, &post);

	return ldp->ck_fill_view;
}

/*
 * Post-weave alpha-gate. Copies the presented back-buffer to ck_strip_image then
 * binds 2 SRVs (strip_view = back-buffer copy, atlas_view) and the alpha-gate
 * pipeline. Output is premultiplied RGBA — pixels matching the "all views α==0"
 * mask get (0,0,0,0); others get woven RGB at α=1.
 *
 * On entry: target_image is in PRESENT_SRC_KHR. On exit: same.
 */
static void
alpha_gate_run_post_weave(struct leia_display_processor *ldp,
                          VkCommandBuffer cmd,
                          VkImage target_image,
                          VkImageView atlas_view,
                          uint32_t w, uint32_t h,
                          uint32_t tile_columns, uint32_t tile_rows,
                          int32_t canvas_offset_x, int32_t canvas_offset_y,
                          uint32_t canvas_width, uint32_t canvas_height)
{
	struct vk_bundle *vk = ldp->vk;

	if (!ck_ensure_strip_source(ldp, w, h)) return;
	VkFramebuffer strip_fb = ck_get_strip_fb(ldp, target_image, w, h);
	if (strip_fb == VK_NULL_HANDLE) return;

	// Update alpha-gate descriptor set: slot 0 = strip_view (backbuffer copy),
	// slot 1 = atlas_view, slot 2 = 2D-under backdrop (#491 part 3; dummy when
	// absent — gated by has_backdrop below).
	const bool have_backdrop = (ldp->backdrop_view != VK_NULL_HANDLE);
	// #116 — bg at binding 3 for the flatten path (dummy = strip copy when the
	// capture is off; gated by the flatten push constant).
	const bool have_bg = (ldp->bg_view != VK_NULL_HANDLE);
	VkDescriptorImageInfo infos[4] = {
	    {.sampler = ldp->compose_sampler, .imageView = ldp->ck_strip_view,
	     .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
	    {.sampler = ldp->compose_sampler, .imageView = atlas_view,
	     .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
	    {.sampler = ldp->compose_sampler,
	     .imageView = have_backdrop ? ldp->backdrop_view : ldp->ck_strip_view,
	     .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
	    {.sampler = ldp->compose_sampler,
	     .imageView = have_bg ? ldp->bg_view : ldp->ck_strip_view,
	     .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
	};
	VkWriteDescriptorSet writes[4] = {
	    {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
	     .dstSet = ldp->alpha_gate_set, .dstBinding = 0, .descriptorCount = 1,
	     .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
	     .pImageInfo = &infos[0]},
	    {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
	     .dstSet = ldp->alpha_gate_set, .dstBinding = 1, .descriptorCount = 1,
	     .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
	     .pImageInfo = &infos[1]},
	    {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
	     .dstSet = ldp->alpha_gate_set, .dstBinding = 2, .descriptorCount = 1,
	     .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
	     .pImageInfo = &infos[2]},
	    {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
	     .dstSet = ldp->alpha_gate_set, .dstBinding = 3, .descriptorCount = 1,
	     .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
	     .pImageInfo = &infos[3]},
	};
	vk->vkUpdateDescriptorSets(vk->device, 4, writes, 0, NULL);

	// target PRESENT_SRC_KHR → TRANSFER_SRC; strip_image UNDEFINED/SR → TRANSFER_DST.
	VkImageMemoryBarrier pre[2] = {
	    {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	     .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	     .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
	     .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
	     .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	     .image = target_image,
	     .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
	    {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	     .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
	     .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	     .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	     .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	     .image = ldp->ck_strip_image,
	     .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
	};
	vk->vkCmdPipelineBarrier(cmd,
	    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
	    VK_PIPELINE_STAGE_TRANSFER_BIT,
	    0, 0, NULL, 0, NULL, 2, pre);

	VkImageCopy region = {
	    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
	    .extent = {w, h, 1},
	};
	vk->vkCmdCopyImage(cmd,
	    target_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	    ldp->ck_strip_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    1, &region);

	// target TRANSFER_SRC → COLOR_ATTACHMENT (will be written by the gate
	// draw via ck_strip_rp); strip_image TRANSFER_DST → SHADER_READ.
	VkImageMemoryBarrier mid[2] = {
	    {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	     .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
	     .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	     .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	     .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	     .image = target_image,
	     .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
	    {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	     .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
	     .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
	     .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	     .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	     .image = ldp->ck_strip_image,
	     .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
	};
	vk->vkCmdPipelineBarrier(cmd,
	    VK_PIPELINE_STAGE_TRANSFER_BIT,
	    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
	    0, 0, NULL, 0, NULL, 2, mid);

	VkRenderPassBeginInfo rpbi = {
	    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
	    .renderPass = ldp->ck_strip_rp,
	    .framebuffer = strip_fb,
	    .renderArea = {{0, 0}, {w, h}},
	};
	vk->vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

	vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ldp->alpha_gate_pipeline);
	vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
	                             ldp->alpha_gate_pipeline_layout, 0, 1, &ldp->alpha_gate_set, 0, NULL);

	// #121 — canvas sub-rect mapping (port of the D3D #131 fix): restrict the
	// gate draw to the canvas viewport so in_uv maps directly to the atlas
	// tile-local UV; window-local samples go through the canvas rect. No
	// sub-rect → full window, identity mapping (original behavior).
	int32_t  vp_x = 0, vp_y = 0;
	uint32_t vp_w = w, vp_h = h;
	float cu_ox = 0.0f, cu_oy = 0.0f, cu_ex = 1.0f, cu_ey = 1.0f;
	if (canvas_width > 0 && canvas_height > 0 && w > 0 && h > 0) {
		vp_x = canvas_offset_x;
		vp_y = canvas_offset_y;
		vp_w = canvas_width;
		vp_h = canvas_height;
		cu_ox = (float)canvas_offset_x / (float)w;
		cu_oy = (float)canvas_offset_y / (float)h;
		cu_ex = (float)canvas_width  / (float)w;
		cu_ey = (float)canvas_height / (float)h;
	}

	struct {
		uint32_t tile_count[2];
		uint32_t has_backdrop;
		uint32_t flatten;        // #116 — opaque-present flatten
		float strip_uv_scale[2]; // #602
		float bg_uv_origin[2];   // #116
		float bg_uv_extent[2];   // #116
		float canvas_uv_origin[2]; // #121
		float canvas_uv_extent[2]; // #121
		float canvas_px[2];        // gate viewport size in px (exact-texel read when a tile is 1:1)
	} push = {};
	push.tile_count[0] = tile_columns;
	push.tile_count[1] = tile_rows;
	push.has_backdrop = have_backdrop ? 1u : 0u; // #491 part 3
	// #116 — opaque present flattens the holes against the captured desktop.
	// runtime #2708 — the CPU-upload fallback does NOT force it. The runtime's
	// DComp bridge now presents true per-pixel alpha on a device whose D3D11
	// import fails (CPU-readback route), so the α==0 holes must stay α=0 and
	// show the LIVE desktop through DWM; flattening them would paint a capture
	// that lags the desktop by up to a capture interval over the whole window.
	// The CPU-fed bg still feeds the pre-weave compose, which is what fills the
	// de-occlusion band with desktop pixels, exactly as the import path does.
	push.flatten = (env_present_opaque() && have_bg) ? 1u : 0u;
	push.bg_uv_origin[0] = ldp->bg_uv_last[0];
	push.bg_uv_origin[1] = ldp->bg_uv_last[1];
	push.bg_uv_extent[0] = ldp->bg_uv_last[2];
	push.bg_uv_extent[1] = ldp->bg_uv_last[3];
	// #602 — ck_strip_image is allocated at a high-water-mark; only its
	// top-left (w, h) holds this frame's back-buffer copy. Scale window UV into
	// that sub-rect so the gate samples the valid region (1,1 when exact).
	push.strip_uv_scale[0] = ldp->ck_strip_w > 0 ? (float)w / (float)ldp->ck_strip_w : 1.0f;
	push.strip_uv_scale[1] = ldp->ck_strip_h > 0 ? (float)h / (float)ldp->ck_strip_h : 1.0f;
	push.canvas_uv_origin[0] = cu_ox; // #121
	push.canvas_uv_origin[1] = cu_oy;
	push.canvas_uv_extent[0] = cu_ex;
	push.canvas_uv_extent[1] = cu_ey;
	push.canvas_px[0] = (float)vp_w;
	push.canvas_px[1] = (float)vp_h;
	vk->vkCmdPushConstants(cmd, ldp->alpha_gate_pipeline_layout,
	                        VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);

	VkViewport vp = {(float)vp_x, (float)vp_y, (float)vp_w, (float)vp_h, 0.0f, 1.0f};
	VkRect2D sc = {{vp_x, vp_y}, {vp_w, vp_h}};
	vk->vkCmdSetViewport(cmd, 0, 1, &vp);
	vk->vkCmdSetScissor(cmd, 0, 1, &sc);

	vk->vkCmdDraw(cmd, 3, 1, 0, 0);
	vk->vkCmdEndRenderPass(cmd);
}

static void
compose_release_resources(struct leia_display_processor *ldp)
{
	if (ldp == NULL || ldp->vk == NULL) return;
	struct vk_bundle *vk = ldp->vk;

	if (ldp->alpha_gate_pipeline != VK_NULL_HANDLE) {
		vk->vkDestroyPipeline(vk->device, ldp->alpha_gate_pipeline, NULL);
		ldp->alpha_gate_pipeline = VK_NULL_HANDLE;
	}
	if (ldp->alpha_gate_desc_pool != VK_NULL_HANDLE) {
		vk->vkDestroyDescriptorPool(vk->device, ldp->alpha_gate_desc_pool, NULL);
		ldp->alpha_gate_desc_pool = VK_NULL_HANDLE;
	}
	if (ldp->alpha_gate_pipeline_layout != VK_NULL_HANDLE) {
		vk->vkDestroyPipelineLayout(vk->device, ldp->alpha_gate_pipeline_layout, NULL);
		ldp->alpha_gate_pipeline_layout = VK_NULL_HANDLE;
	}
	if (ldp->alpha_gate_desc_layout != VK_NULL_HANDLE) {
		vk->vkDestroyDescriptorSetLayout(vk->device, ldp->alpha_gate_desc_layout, NULL);
		ldp->alpha_gate_desc_layout = VK_NULL_HANDLE;
	}

	if (ldp->compose_pipeline != VK_NULL_HANDLE) {
		vk->vkDestroyPipeline(vk->device, ldp->compose_pipeline, NULL);
		ldp->compose_pipeline = VK_NULL_HANDLE;
	}
	if (ldp->compose_desc_pool != VK_NULL_HANDLE) {
		vk->vkDestroyDescriptorPool(vk->device, ldp->compose_desc_pool, NULL);
		ldp->compose_desc_pool = VK_NULL_HANDLE;
	}
	if (ldp->compose_pipeline_layout != VK_NULL_HANDLE) {
		vk->vkDestroyPipelineLayout(vk->device, ldp->compose_pipeline_layout, NULL);
		ldp->compose_pipeline_layout = VK_NULL_HANDLE;
	}
	if (ldp->compose_desc_layout != VK_NULL_HANDLE) {
		vk->vkDestroyDescriptorSetLayout(vk->device, ldp->compose_desc_layout, NULL);
		ldp->compose_desc_layout = VK_NULL_HANDLE;
	}
	if (ldp->compose_sampler != VK_NULL_HANDLE) {
		vk->vkDestroySampler(vk->device, ldp->compose_sampler, NULL);
		ldp->compose_sampler = VK_NULL_HANDLE;
	}
	compose_release_bg_cpu(ldp); // #539 upload buffers + events (no-op when unused)
	if (ldp->bg_view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, ldp->bg_view, NULL);
		ldp->bg_view = VK_NULL_HANDLE;
	}
	if (ldp->bg_image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, ldp->bg_image, NULL);
		ldp->bg_image = VK_NULL_HANDLE;
	}
	if (ldp->bg_mem != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, ldp->bg_mem, NULL);
		ldp->bg_mem = VK_NULL_HANDLE;
	}
	if (ldp->bg_capture != nullptr) {
		leia_bg_capture_destroy(ldp->bg_capture);
		ldp->bg_capture = nullptr;
	}
	ldp->bg_compose_enabled = false;
	ldp->compose_inited = false;
}

#else // !_WIN32

static inline bool compose_should_run(struct leia_display_processor *) { return false; }
static inline void compose_release_resources(struct leia_display_processor *) {}

#endif // _WIN32


/*
 *
 * xrt_display_processor interface methods.
 *
 */

static void
leia_dp_process_atlas(struct xrt_display_processor *xdp,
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
	struct leia_display_processor *ldp = leia_display_processor(xdp);
	struct vk_bundle *vk = ldp->vk;

	// #529: first, so every path below (off-target canvas, 2D blit,
	// NO_DISPLAY, weave) polls.
	leia_dp_vk_poll_backend(ldp);

	/*
	 * Multi-screen M6: a SEGMENT DP (created for one screen,
	 * create_dp_vk_for_screen) writes only its canvas — a sibling DP may
	 * already have woven the rest of the target this frame — and the SR
	 * weaver's phase is the present origin + this viewport. The canvas is
	 * clamped to the target (a rect outside it is nothing any weaver can
	 * honour). A plain-factory DP keeps the whole target, exactly as before.
	 */
	VkRect2D out_rect = {{0, 0}, {target_width, target_height}};
	if (leiasr_is_screen_bound(ldp->leiasr) && canvas_width != 0 && canvas_height != 0) {
		int64_t x0 = canvas_offset_x, y0 = canvas_offset_y;
		int64_t x1 = x0 + canvas_width, y1 = y0 + canvas_height;
		x0 = x0 < 0 ? 0 : x0;
		y0 = y0 < 0 ? 0 : y0;
		x1 = x1 > (int64_t)target_width ? (int64_t)target_width : x1;
		y1 = y1 > (int64_t)target_height ? (int64_t)target_height : y1;
		if (x1 <= x0 || y1 <= y0) {
			// Nothing of the canvas is on the target: write nothing, but
			// leave the target in the layout every DP hands back (the
			// render pass's PRESENT_SRC_KHR, runtime#879).
			if (target_image != (VkImage_XDP)VK_NULL_HANDLE) {
				VkImageMemoryBarrier to_present = {};
				to_present.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
				to_present.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
				to_present.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
				to_present.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
				to_present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
				to_present.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				to_present.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				to_present.image = (VkImage)target_image;
				to_present.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
				vk->vkCmdPipelineBarrier(cmd_buffer, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
				                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0,
				                         NULL, 1, &to_present);
			}
			return;
		}
		out_rect.offset.x = (int32_t)x0;
		out_rect.offset.y = (int32_t)y0;
		out_rect.extent.width = (uint32_t)(x1 - x0);
		out_rect.extent.height = (uint32_t)(y1 - y0);
	}

	// runtime#542: atlas processing follows the CONTENT, not the lens. The
	// runtime hands us the grid it packed; a multi-view atlas weaves, a
	// single-view atlas flat-blits — regardless of the hardware state set
	// via request_display_mode. view_count also feeds the eye-position
	// centering below.
	ldp->view_count = (tile_columns * tile_rows > 1) ? tile_columns * tile_rows : 1;

	// P-c display hot-plug (same contract as the D3D11/D3D12 DPs): a ~1 Hz
	// heartbeat asks the refresher thread to re-read the platform state (#475;
	// the EDID enumeration re-runs only on a monitor topology change), so none
	// of it runs here. While the panel is gone (NO_DISPLAY; the runtime keeps
	// the vendor DP, no live swap), pass view 0 through unwoven with the
	// single-view blit below instead of weaving for a lens that is not there.
	{
		const uint64_t now_ns = os_monotonic_get_ns();
		if (ldp->display_poll_ns == 0 || (now_ns - ldp->display_poll_ns) > 1000000000ull) {
			ldp->display_poll_ns = now_ns;
			leiasr_platform_heartbeat();
		}
	}
	const bool display_absent = leia_platform_display_absent();
	if (display_absent != ldp->display_absent_logged) {
		ldp->display_absent_logged = display_absent;
		U_LOG_W("Leia VK DP: %s", display_absent
		                              ? "Leia panel not attached (NO_DISPLAY) — passing view 0 through unwoven"
		                              : "Leia panel attached again — weaving resumes");
	}

	// Single-view content (or NO_DISPLAY): bypass the weaver, blit the atlas
	// origin tile (view 0) directly to the target.
	if ((ldp->view_count == 1 || display_absent) && target_image != (VkImage_XDP)VK_NULL_HANDLE) {
		// Barrier: atlas SHADER_READ → TRANSFER_SRC, target COLOR_ATTACHMENT → TRANSFER_DST
		VkImageMemoryBarrier pre[2] = {
		    {
		        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		        .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
		        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
		        .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		        .image = (VkImage)atlas_image,
		        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
		    },
		    {
		        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
		        .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		        .image = (VkImage)target_image,
		        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
		    },
		};
		vk->vkCmdPipelineBarrier(cmd_buffer,
		    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		    VK_PIPELINE_STAGE_TRANSFER_BIT,
		    0, 0, NULL, 0, NULL, 2, pre);

		// Blit atlas content region (single view) to the full target — or,
		// for a segment DP (multi-screen M6), to just its canvas.
		VkImageBlit blit = {
		    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
		    .srcOffsets = {{0, 0, 0}, {(int32_t)view_width, (int32_t)view_height, 1}},
		    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
		    .dstOffsets = {{out_rect.offset.x, out_rect.offset.y, 0},
		                   {out_rect.offset.x + (int32_t)out_rect.extent.width,
		                    out_rect.offset.y + (int32_t)out_rect.extent.height, 1}},
		};
		vk->vkCmdBlitImage(cmd_buffer,
		    (VkImage)atlas_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		    (VkImage)target_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		    1, &blit, VK_FILTER_LINEAR);

		// Barrier: restore atlas → SHADER_READ, target → COLOR_ATTACHMENT_OPTIMAL
		VkImageMemoryBarrier post[2] = {
		    {
		        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		        .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
		        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
		        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		        .image = (VkImage)atlas_image,
		        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
		    },
		    {
		        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
		        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT,
		        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		        .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		        .image = (VkImage)target_image,
		        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
		    },
		};
		vk->vkCmdPipelineBarrier(cmd_buffer,
		    VK_PIPELINE_STAGE_TRANSFER_BIT,
		    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		    0, 0, NULL, 0, NULL, 2, post);
		return;
	}

	// Atlas is guaranteed content-sized SBS (2*view_width x view_height)
	// by compositor crop-blit. Pass directly to weaver.

	// The weave viewport (and scissor, leiasr_weave sets both): the whole
	// target, or a segment DP's canvas (multi-screen M6, above).
	VkRect2D viewport = out_rect;

	// Transparency (#573 — chroma-key-free). Windows + WGC only: compose the
	// captured desktop region UNDER each per-view atlas tile pre-weave so the
	// weaver consumes opaque RGB with the desktop already integrated, then run a
	// post-weave alpha-gate to reconstruct the α==0 holes. Correct on AA edges
	// and semi-transparent pixels. On non-Windows / no WGC the DP stays opaque.
	VkImageView weaver_input = atlas_view;
#ifdef _WIN32
	bool compose_active = compose_should_run(ldp) && (target_image != (VkImage_XDP)VK_NULL_HANDLE);
	// #904: in client-present mode the post-weave gate runs WITHOUT the
	// pre-weave compose (DWM supplies the desktop; the gate only has to
	// reconstruct the α==0 holes the weaver destroyed). The gate's pipeline
	// normally comes up as a side effect of the compose branch, so init it
	// here explicitly — ck_init_pipeline is idempotent, and the gate's bg
	// binding has a dummy fallback (strip copy) when no capture is imported.
	bool gate_active = (compose_active || ldp->client_present_mode) &&
	                   (target_image != (VkImage_XDP)VK_NULL_HANDLE);
	// Order matters: compose_init_pipeline owns the gate pipeline AND the
	// shared sampler but needs ck_fill_rp from ck_init_pipeline first. On the
	// compose path it used to be reached via compose_run_pre_weave; in
	// client-present mode nothing else creates it — skipping it left the
	// gate's descriptors with a null sampler (first-submission crash).
	if (gate_active && (!ck_init_pipeline(ldp, (VkFormat)target_format) ||
	                    !compose_init_pipeline(ldp))) {
		gate_active = false;
		compose_active = false;
	}
	if (compose_active) {
		uint32_t atlas_w = view_width * tile_columns;
		uint32_t atlas_h = view_height * tile_rows;
		VkImageView composed = compose_run_pre_weave(ldp, cmd_buffer, atlas_view,
		                                             atlas_w, atlas_h,
		                                             tile_columns, tile_rows);
		if (composed != VK_NULL_HANDLE) {
			weaver_input = composed;
		}
		// On compose failure (e.g. no WGC frame yet) just pass through
		// — atlas alpha=0 regions render as black RGB through the weaver,
		// recovers next frame once WGC produces a frame.
	}
#endif

	// SR weaver expects SBS atlas as left_view, VK_NULL_HANDLE as right
	leiasr_weave(ldp->leiasr,
	             cmd_buffer,
	             weaver_input,
	             (VkImageView)VK_NULL_HANDLE,
	             viewport,
	             (int)view_width,
	             (int)view_height,
	             (VkFormat)view_format,
	             target_fb,
	             (int)target_width,
	             (int)target_height,
	             (VkFormat)target_format);

	/*
	 * runtime#879: restore this DP's OWN layout contract after the weave.
	 *
	 * Our exposed render pass (the one the runtime builds target_fb from)
	 * declares finalLayout = PRESENT_SRC_KHR, and everything downstream — the
	 * alpha-gate's first barrier below, the runtime's zones composite, the
	 * present — relies on that. But render-pass COMPATIBILITY ignores layouts,
	 * and the SR weaver begins/ends its OWN internal render pass on our
	 * framebuffer, whose color attachment is declared
	 * COLOR_ATTACHMENT_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL
	 * (srVulkan vkweaver.cpp). So the target actually leaves weave() in
	 * COLOR_ATTACHMENT_OPTIMAL, and the alpha-gate's PRESENT_SRC->TRANSFER_SRC
	 * barrier declared a wrong oldLayout — validation's
	 * VUID-VkImageMemoryBarrier-oldLayout-01197, 10 per swapchain image per
	 * run (the duplicate-message cap), attributed by handle correlation to
	 * exactly the swapchain targets.
	 *
	 * One explicit transition here makes the exposed contract true on every
	 * path. If a future SDK weaver ever ends in PRESENT_SRC itself, this
	 * barrier becomes the wrong one — every weaver source known (1.34 bundled
	 * legacy through the 1.37 machine weaver, all from the same srVulkan
	 * lineage) ends in COLOR_ATTACHMENT_OPTIMAL.
	 */
	if (target_image != (VkImage_XDP)VK_NULL_HANDLE) {
		VkImageMemoryBarrier to_present = {};
		to_present.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		to_present.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		to_present.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
		to_present.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		to_present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
		to_present.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		to_present.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		to_present.image = (VkImage)target_image;
		to_present.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		vk->vkCmdPipelineBarrier(cmd_buffer, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
		                             VK_PIPELINE_STAGE_TRANSFER_BIT,
		                         0, 0, NULL, 0, NULL, 1, &to_present);
	}

	// Post-weave alpha-gate (compose path): samples the ORIGINAL atlas to derive
	// the screen-space "all views α==0" mask and zeroes alpha on those pixels —
	// DWM blends the LIVE desktop into the holes (no captured-bg lag, no fringe
	// at silhouettes).
#ifdef _WIN32
	if (gate_active) {
		alpha_gate_run_post_weave(ldp, cmd_buffer,
		                          (VkImage)target_image, atlas_view,
		                          target_width, target_height,
		                          tile_columns, tile_rows,
		                          canvas_offset_x, canvas_offset_y,
		                          canvas_width, canvas_height); // #121, #904 client-present
	}
#endif
}

static bool
leia_dp_get_predicted_eye_positions(struct xrt_display_processor *xdp, struct xrt_eye_positions *out_eye_pos)
{
	struct leia_display_processor *ldp = leia_display_processor(xdp);
	// leiasr_eye_pair is #defined to xrt_eye_positions in leia_types.h
	if (!leiasr_get_predicted_eye_positions(ldp->leiasr, (struct leiasr_eye_pair *)out_eye_pos)) {
		return false;
	}
	// #529: a STALE weaver keeps answering with the last positions it had
	// before the SR platform restarted — frozen, and a SUCCESS return. Keep
	// handing them out (better than no pose) but never as tracked.
	if (ldp->backend_state.load(std::memory_order_relaxed) == LEIA_SR_BACKEND_STALE) {
		out_eye_pos->is_tracking = false;
	}
	// ADR-066: the 2D mode (a 1x1 atlas) is UNTRACKED, like mode 0 in every
	// DisplayXR mode table. Report "no tracker answer" (valid = false): the
	// runtime then frames 2D for each screen's NOMINAL viewer, so the flat
	// image no longer follows the head, and isTracking stays false for the
	// whole of 2D (no loss/recovery edges). The SR query above still ran, so
	// the weaver's own state is unchanged; 3D (more than one view) is as before.
	if (ldp->view_count == 1) {
		out_eye_pos->valid = false;
		out_eye_pos->is_tracking = false;
		out_eye_pos->count = 0;
		static bool logged_2d = false;
		if (!logged_2d) {
			logged_2d = true;
			U_LOG_W("Leia VK DP: 2D mode is untracked (ADR-066) - no eyes reported; the runtime frames "
			        "2D for the nominal viewer. Logged once.");
		}
	}
	return true;
}

#ifdef XRT_DP_VK_HAS_EYE_POSITIONS_AT
/*
 * Appended slot get_eye_positions_at (lives on the _vk variant): eyes for the
 * time the runtime names, from SR's srWeaverPredictEyePositionsAt. Everything
 * else about the answer is the ordinary path's; only the positions of a valid
 * tracked pair are replaced, and only when SR has the call. Same contract as
 * the D3D11 arm.
 */
static bool
leia_dp_get_eye_positions_at(struct xrt_display_processor_vk *xdp_vk,
                             int64_t target_ns,
                             struct xrt_eye_positions *out_eye_pos)
{
	struct xrt_display_processor *xdp = &xdp_vk->base;
	if (!leia_dp_get_predicted_eye_positions(xdp, out_eye_pos)) {
		return false;
	}
	struct leia_display_processor *ldp = leia_display_processor(xdp);
	float left[3], right[3];
	// Asked on every call, tracked viewer or not, so SR's "in use" / "not
	// available" line appears at the first ask.
	const bool got = target_ns > 0 && leiasr_predict_eye_positions_at(ldp->leiasr, (uint64_t)target_ns, left, right);
	const bool tracked = out_eye_pos->valid && out_eye_pos->count == 2 && out_eye_pos->is_tracking;
	if (!tracked || !got) {
		return true;
	}
	static std::atomic<bool> first_logged{false};
	if (!first_logged.exchange(true)) {
		const double mx = 0.5 * ((left[0] + right[0]) - (out_eye_pos->eyes[0].x + out_eye_pos->eyes[1].x));
		const double my = 0.5 * ((left[1] + right[1]) - (out_eye_pos->eyes[0].y + out_eye_pos->eyes[1].y));
		const double mz = 0.5 * ((left[2] + right[2]) - (out_eye_pos->eyes[0].z + out_eye_pos->eyes[1].z));
		U_LOG_W("Leia VK eyes-at: first REPLACED pair, %.2f ms ahead, mid-eye delta %.2f mm",
		        (double)(target_ns - (int64_t)os_monotonic_get_ns()) / 1e6,
		        1000.0 * sqrt(mx * mx + my * my + mz * mz));
	}
	out_eye_pos->eyes[0].x = left[0];
	out_eye_pos->eyes[0].y = left[1];
	out_eye_pos->eyes[0].z = left[2];
	out_eye_pos->eyes[1].x = right[0];
	out_eye_pos->eyes[1].y = right[1];
	out_eye_pos->eyes[1].z = right[2];
	return true;
}
#endif

static bool
leia_dp_get_window_metrics(struct xrt_display_processor *xdp, struct xrt_window_metrics *out_metrics)
{
	struct leia_display_processor *ldp = leia_display_processor(xdp);
	// leiasr_window_metrics is #defined to xrt_window_metrics in leia_types.h
	return leiasr_get_window_metrics(ldp->leiasr, (struct leiasr_window_metrics *)out_metrics);
}

/*!
 * MANAGED (0) / MANUAL (1) eye tracking (runtime set_eye_tracking_mode). The
 * runtime pushes the advertised default at session start and the app's
 * xrRequestEyeTrackingModeDXR after; it only ever passes a mode
 * get_display_info advertised, so MANUAL arrives only when the SR runtime has
 * the tracking-loss mode. Stored on the SR wrapper, which applies it to every
 * weaver this DP owns, now and later. Never a lens call: MANUAL never
 * switches 2D/3D on a loss.
 */
static void
leia_dp_set_eye_tracking_mode(struct xrt_display_processor *xdp, uint32_t mode)
{
	struct leia_display_processor *ldp = leia_display_processor(xdp);
	leiasr_set_tracking_loss_mode(ldp->leiasr, mode);
}

static bool
leia_dp_request_display_mode(struct xrt_display_processor *xdp, bool enable_3d)
{
	// runtime#542: HARDWARE only — drive the SR lens hint and nothing else.
	// Atlas processing (weave vs flat blit) follows the CONTENT: view_count
	// tracks the per-frame atlas grid in process_atlas, so a hardware
	// override (xrRequestDisplayModeDXR) leaves the weave running and the
	// panel shows the woven atlas flat — the app-authored transition state.
	struct leia_display_processor *ldp = leia_display_processor(xdp);
	return leiasr_request_display_mode(ldp->leiasr, enable_3d);
}

static bool
leia_dp_get_hardware_3d_state(struct xrt_display_processor *xdp, bool *out_is_3d)
{
	struct leia_display_processor *ldp = leia_display_processor(xdp);
	return leiasr_get_hardware_3d_state(ldp->leiasr, out_is_3d);
}

static bool
leia_dp_get_display_dimensions(struct xrt_display_processor *xdp, float *out_width_m, float *out_height_m)
{
	struct leia_display_processor *ldp = leia_display_processor(xdp);
	struct leiasr_display_dimensions dims = {};
	if (!leiasr_get_display_dimensions(ldp->leiasr, &dims) || !dims.valid) {
		return false;
	}
	*out_width_m = dims.width_m;
	*out_height_m = dims.height_m;
	return true;
}

static bool
leia_dp_get_display_pixel_info(struct xrt_display_processor *xdp,
                               uint32_t *out_pixel_width,
                               uint32_t *out_pixel_height,
                               int32_t *out_screen_left,
                               int32_t *out_screen_top)
{
	struct leia_display_processor *ldp = leia_display_processor(xdp);
	float w_m, h_m; // unused but required by API
	return leiasr_get_display_pixel_info(ldp->leiasr, out_pixel_width, out_pixel_height, out_screen_left,
	                                     out_screen_top, &w_m, &h_m);
}

static VkRenderPass
leia_dp_get_render_pass(struct xrt_display_processor *xdp)
{
	struct leia_display_processor *ldp = leia_display_processor(xdp);
	return ldp->render_pass;
}

static bool
leia_dp_is_alpha_native(struct xrt_display_processor *xdp)
{
	(void)xdp;
	// SR Vulkan weaver outputs opaque RGB; transparency is reconstructed by the
	// compose-under-bg + post-weave alpha-gate passes this DP runs (enabled via
	// set_transparent_background), not by a natively-alpha weave.
	return false;
}

// #573 — the sole transparency enable (chroma-key removed). The transparency is
// pure compose-under-bg + post-weave alpha-gate (no chroma-key fill/strip pass).
// The leia VK DP only ever runs IN-PROCESS on Windows (the runtime's vk_native
// compositor presents opaque and the DP owns see-through via WGC compose-under-bg,
// client_presents=false); IPC VK clients route through the D3D11 service DP, so
// the client-present branch never fires here but is kept for symmetry with the
// D3D11/D3D12 slots.
#ifdef XRT_DP_VK_HAS_WEAVE_SUBMITTED
/*!
 * The compositor telling us this frame's weave went to the GPU. We recorded the
 * weave into ITS command buffer, so this is the only way we learn the submit
 * happened — and vendor late latching needs exactly that edge to patch the
 * vertex buffer of a queued frame with a freshly predicted eye position.
 */
static void
leia_dp_vk_weave_submitted(struct xrt_display_processor_vk *xdp, VkQueue queue)
{
	auto *ldp = (struct leia_display_processor *)xdp;
	if (ldp == nullptr || ldp->leiasr == nullptr) {
		return;
	}
	leiasr_weave_submitted(ldp->leiasr, (void *)queue);
}
#endif

#ifdef XRT_DP_VK_HAS_FRAME_TIMING
static void
leia_dp_vk_set_frame_timing(struct xrt_display_processor_vk *xdp,
                            uint64_t weave_to_scanout_ns,
                            uint64_t frame_period_ns)
{
	struct leia_display_processor *ldp = leia_display_processor(&xdp->base);
	leiasr_set_frame_timing(ldp->leiasr, weave_to_scanout_ns, frame_period_ns);
}
#endif

#ifdef XRT_DP_VK_HAS_PREDICTED_SCANOUT
static void
leia_dp_vk_set_predicted_scanout(struct xrt_display_processor_vk *xdp,
                                 uint64_t predicted_weave_to_scanout_ns)
{
	struct leia_display_processor *ldp = leia_display_processor(&xdp->base);
	leiasr_set_predicted_scanout(ldp->leiasr, predicted_weave_to_scanout_ns);
}
#endif

#ifdef XRT_DP_VK_HAS_BACKEND_STATE
/*!
 * #158: report the SR backend's health to the runtime.
 *
 * Detection only on this arm (no in-place reconnect — see the poll's doc): a
 * restarted SR platform is reported STALE, and the runtime's remedy is to
 * recreate the display processor. Computed on demand; non-blocking. Also
 * refreshes the state process_atlas polls by itself (#529).
 */
static bool
leia_dp_vk_get_backend_state(struct xrt_display_processor_vk *xdp, uint32_t *out_state)
{
	struct leia_display_processor *ldp = leia_display_processor(&xdp->base);
	if (ldp == nullptr || out_state == nullptr) {
		return false;
	}
	*out_state = leia_dp_vk_store_backend_state(ldp, leiasr_poll_backend_state(ldp->leiasr));
	return true;
}
#endif

/*
 * #224 / runtime#1363 — rear depth budget background source. Pure forward to
 * the shared WGC module (the preview is produced once there, per capture
 * generation); no policy in vendor code. NULL bg_capture — non-Windows, or a
 * DP that fell back to opaque — reports "no source", which is the spec.
 */
#if defined(XRT_DP_VK_HAS_BACKGROUND_PREVIEW) && defined(LEIA_BG_CAPTURE_HAS_PREVIEW)
static bool
leia_dp_vk_get_background_preview(struct xrt_display_processor_vk *xdp,
                                  struct xrt_dp_background_preview *out_preview)
{
	struct leia_display_processor *ldp = leia_display_processor(&xdp->base);
	if (ldp == nullptr) {
		return false;
	}
	return leia_bg_capture_get_preview(ldp->bg_capture, out_preview);
}
#endif

static void
leia_dp_vk_set_transparent_background(struct xrt_display_processor_vk *xdp, bool enabled, bool client_presents)
{
	struct leia_display_processor *ldp = leia_display_processor(&xdp->base);

	// Client-present mode: the runtime owns a transparent present and blends the
	// live screen into the holes, so the DP must NOT compose-under-bg — but the
	// post-weave alpha-gate must still run (see client_present_mode field doc;
	// without it the woven output keeps α=1 and the window is solid black).
	ldp->client_present_mode = (enabled && client_presents);
	if (enabled && client_presents) {
#ifdef _WIN32
		if (ldp->bg_compose_enabled) {
			compose_release_resources(ldp);
			ldp->bg_compose_enabled = false;
		}
#endif
		U_LOG_W("Leia VK DP: transparency = client-present (alpha-gate only, no WGC)");
		return;
	}

#ifdef _WIN32
	// In-process path: WGC desktop capture + per-tile compose-under-bg.
	if (enabled && !ldp->bg_compose_enabled && ldp->hwnd_opaque != nullptr) {
		// The capture's producer D3D11 device must be on the SAME adapter as
		// this VkDevice: the shared texture cannot cross adapters, and the
		// Intel UHD 30.0.100.x ICD crashes (rather than erroring) on a
		// cross-adapter import (#819). Left to itself the D3D11 device
		// follows the process GpuPreference, which is set independently.
		struct vk_bundle *vk = ldp->vk;
		uint64_t vk_luid = 0;
		if (vk->vkGetPhysicalDeviceProperties2 != NULL) {
			VkPhysicalDeviceIDProperties id_props = {
			    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES,
			};
			VkPhysicalDeviceProperties2 props2 = {
			    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
			    .pNext = &id_props,
			};
			vk->vkGetPhysicalDeviceProperties2(vk->physical_device, &props2);
			if (id_props.deviceLUIDValid) {
				memcpy(&vk_luid, id_props.deviceLUID, sizeof(vk_luid));
			}
		}
		ldp->bg_capture = leia_bg_capture_create((HWND)ldp->hwnd_opaque, vk_luid);
		if (ldp->bg_capture != nullptr) {
			uint64_t cap_luid = leia_bg_capture_get_adapter_luid(ldp->bg_capture);
			if (vk_luid != 0 && cap_luid != 0 && cap_luid != vk_luid) {
				// Never hand a foreign-adapter handle to the ICD.
				U_LOG_W("Leia VK DP: bg capture landed on adapter 0x%016llx but VkDevice is "
				        "0x%016llx — skipping import, staying opaque",
				        (unsigned long long)cap_luid, (unsigned long long)vk_luid);
				leia_bg_capture_destroy(ldp->bg_capture);
				ldp->bg_capture = nullptr;
			} else {
				// Zero-copy import first; the #539 CPU staging upload only when
				// the import is impossible (extension not enabled) or fails
				// (Adreno: vkAllocateMemory -3), or when forced for A/B.
				const bool force_cpu = env_bg_force_cpu();
				const bool can_import = device_has_external_memory_win32(vk);
				if (!force_cpu && can_import && compose_import_bg_image(ldp)) {
					ldp->bg_compose_enabled = true;
					U_LOG_W("Leia VK DP: transparency = compose-under-bg (WGC)");
					return;
				}
				const char *why = force_cpu ? "forced by LEIA_DP_BG_FORCE_CPU_UPLOAD"
				                  : !can_import ? "VK_KHR_external_memory_win32 not enabled on the device"
				                                : "D3D11 shared-texture import failed";
				if (compose_create_bg_cpu(ldp, why)) {
					ldp->bg_compose_enabled = true;
					U_LOG_W("Leia VK DP: transparency = compose-under-bg (WGC, CPU staging upload #539)");
					return;
				}
			}
			if (ldp->bg_capture != nullptr) {
				U_LOG_W("Leia VK DP: bg image import and CPU upload fallback both failed — staying opaque");
				leia_bg_capture_destroy(ldp->bg_capture);
				ldp->bg_capture = nullptr;
			}
		}
	}
#else
	(void)enabled;
#endif
}

// #491 part 3 — store the runtime's flattened 2D-under backdrop for the next
// process_atlas. The compose-under-bg path (when WGC transparency is active)
// composites it OVER the captured desktop before the atlas-over. Same VkDevice
// as the compositor, so the view is used directly. NULL ⟹ clear (desktop-only).
static void
leia_dp_set_background_2d(struct xrt_display_processor *xdp,
                          VkImageView background_view,
                          uint32_t width,
                          uint32_t height)
{
	struct leia_display_processor *ldp = leia_display_processor(xdp);
	ldp->backdrop_view = background_view;
	ldp->backdrop_w = width;
	ldp->backdrop_h = height;
}

// #602: the compositor recreated its target image set (window resize rebuilt
// the swapchain / DComp-bridge ring). Our ck_strip_fbs cache keys entries by
// the target VkImage handle (see ck_strip_get_fb) — but Vulkan recycles freed
// image handles, so an entry can survive the size-high-water check and alias a
// destroyed image, faulting the device on the next strip render. Drop the whole
// strip framebuffer cache; process_atlas rebuilds it over the fresh targets.
// The compositor drains the device before calling us, so destroying these
// objects synchronously here is safe. ck_fill_* / ck_strip_image are DP-owned
// offscreen resources (not keyed by the target image) and stay put.
static void
leia_dp_notify_target_recreated(struct xrt_display_processor_vk *xdp, uint32_t generation)
{
	struct leia_display_processor *ldp = leia_display_processor(&xdp->base);
	if (ldp->vk == NULL) {
		return;
	}
	if (generation == ldp->ck_target_generation) {
		return; // already flushed for this generation — idempotent.
	}
	ldp->ck_target_generation = generation;

	struct vk_bundle *vk = ldp->vk;
	for (uint32_t i = 0; i < ldp->ck_strip_fbs_count; i++) {
		if (ldp->ck_strip_fbs[i].fb != VK_NULL_HANDLE) {
			vk->vkDestroyFramebuffer(vk->device, ldp->ck_strip_fbs[i].fb, NULL);
		}
		if (ldp->ck_strip_fbs[i].view != VK_NULL_HANDLE) {
			vk->vkDestroyImageView(vk->device, ldp->ck_strip_fbs[i].view, NULL);
		}
	}
	std::memset(&ldp->ck_strip_fbs, 0, sizeof(ldp->ck_strip_fbs));
	ldp->ck_strip_fbs_count = 0;
	U_LOG_W("Leia VK DP: #602 target images recreated (gen %u) — strip fb cache flushed", generation);
}

static void
leia_dp_destroy(struct xrt_display_processor *xdp)
{
	struct leia_display_processor *ldp = leia_display_processor(xdp);
	struct vk_bundle *vk = ldp->vk;

	if (vk != NULL) {
		compose_release_resources(ldp);
		ck_release_resources(ldp);
		if (ldp->render_pass != VK_NULL_HANDLE) {
			vk->vkDestroyRenderPass(vk->device, ldp->render_pass, NULL);
		}
	}

	leiasr_destroy(ldp->leiasr);
	free(ldp);
}


#ifdef XRT_DP_VK_HAS_PRESENT_ORIGIN
/*!
 * Multi-screen M6: the window's origin relative to this DP's panel (device px).
 * Read by a windowless EXTERNAL (segment) weaver only — see leiasr_weave.
 */
static void
leia_dp_vk_set_present_origin(struct xrt_display_processor_vk *xdp, int32_t panel_x, int32_t panel_y)
{
	struct leia_display_processor *ldp = (struct leia_display_processor *)xdp;
	leiasr_set_present_origin(ldp->leiasr, panel_x, panel_y);
}
#endif

#ifdef XRT_DP_VK_HAS_OUTPUT_ENTRY
/*!
 * Appended slot set_output_entry (runtime ADR-047 Amendment 10, ADR-066 C1):
 * which entry of the plug-in's declared list (leia_multi_viewer.h: 0 = 2D,
 * 1 = "Default (primary viewer)", 2 = "Multi-viewer") this DP's screen shows. The two 3D
 * entries are the same atlas; they differ in the weaver's multi-viewer
 * override, applied before the next weave. The 2D entry changes nothing here:
 * weave vs flat blit follows the atlas grid, as before.
 */
static void
leia_dp_vk_set_output_entry(struct xrt_display_processor_vk *xdp, uint32_t mode_index)
{
	leiasr_set_output_entry(((struct leia_display_processor *)xdp)->leiasr, mode_index);
}
#endif

#ifdef XRT_DP_VK_HAS_SNAP_WINDOW_RECT
/*!
 * runtime#2405 / runtime#2726: phase-snap the window (or windowless texture
 * target) being dragged — the Vulkan twin of the D3D11 slot 18, same body
 * (srWeaverSnapToPhase).
 */
static bool
leia_dp_vk_snap_window_rect(struct xrt_display_processor_vk *xdp,
                            int32_t origin_x,
                            int32_t origin_y,
                            int32_t target_x,
                            int32_t target_y,
                            int32_t *out_x,
                            int32_t *out_y)
{
	struct leia_display_processor *ldp = (struct leia_display_processor *)xdp;
	return leiasr_snap_window_rect(ldp->leiasr, origin_x, origin_y, target_x, target_y, out_x, out_y);
}
#endif

#ifdef XRT_DP_VK_HAS_SCANOUT_CAPS
/*!
 * runtime ADR-060 R2 (L4), the Vulkan twin of leia_dp_d3d12_get_scanout_caps:
 * canvas weave scope (a GPU weaver), plus
 * XRT_DP_SCANOUT_FLAG_PHASE_FROM_PRESENT_ORIGIN for a WINDOWLESS per-screen
 * weaver routed EXTERNALLY, the one whose phase follows set_present_origin, so
 * the runtime may use it for a window it does not hold (the texture target,
 * runtime#2721). Same rule as D3D11 / D3D12; this arm's create is synchronous,
 * so the answer is what SR accepted for THIS weaver. A window-bound weaver, the
 * plain factory's DP, a v1 weaver and one SR refused EXTERNAL for leave it clear.
 */
static bool
leia_dp_vk_get_scanout_caps(struct xrt_display_processor_vk *xdp, struct xrt_dp_scanout_caps *out_caps)
{
	if (out_caps == nullptr || out_caps->struct_size < XRT_DP_SCANOUT_CAPS_SIZE_V1) {
		return false;
	}
	struct leia_display_processor *ldp = (struct leia_display_processor *)xdp;
	out_caps->weave_scope = (uint32_t)XRT_DP_WEAVE_SCOPE_CANVAS;
	out_caps->flags = 0;
	for (size_t i = 0; i < sizeof(out_caps->reserved) / sizeof(out_caps->reserved[0]); i++) {
		out_caps->reserved[i] = 0;
	}
	if (leiasr_is_screen_bound(ldp->leiasr) && ldp->hwnd_opaque == nullptr &&
	    leiasr_phases_from_present_origin(ldp->leiasr)) {
		out_caps->flags |= XRT_DP_SCANOUT_FLAG_PHASE_FROM_PRESENT_ORIGIN;
	}
	return true;
}
#endif

#ifdef XRT_DP_VK_HAS_ATLAS_ENCODING_QUERY
/*
 * Appended VK-variant slot (accepts_atlas_encoding, displayxr-runtime#2340):
 * the runtime declares PQ (HDR10) through the base set_atlas_encoding only
 * after this returns true for it.
 *
 * An explicit "no" for PQ, not a missing answer. The D3D11 DP weaves PQ by
 * declaring the pair through srWeaverSetColorEncoding, and that entry point
 * takes the API-agnostic SrWeaver handle the v2 Vulkan weaver also is -- but
 * the pinned SR SDK documents it as honoured by the Direct3D 11 backend only:
 * on a Vulkan weaver a PQ declaration returns SR_ERROR_FEATURE_NOT_SUPPORTED
 * (SRGB / LINEAR / AUTO work on every backend). Saying yes here would get an
 * HDR10 atlas woven as if it were sRGB-encoded, so the runtime keeps the
 * Vulkan path SDR. When the SR runtime gains a Vulkan PQ path, this becomes the
 * D3D11 DP's check (weaver exposes the control, no earlier refusal) plus a
 * set_atlas_encoding that declares (PQ, output-from-target) before the weave.
 *
 * ENCODED is what this DP weaves today. It declares no handoff colour
 * capability and no set_atlas_encoding, so it never hears a LINEAR atlas
 * and does not claim one.
 */
static bool
leia_dp_vk_accepts_atlas_encoding(struct xrt_display_processor_vk *xdp, enum xrt_atlas_encoding encoding)
{
	(void)xdp;
	switch (encoding) {
	case XRT_ATLAS_ENCODING_ENCODED: return true;
	case XRT_ATLAS_ENCODING_PQ: {
		static bool s_pq_declined_logged = false;
		if (!s_pq_declined_logged) {
			s_pq_declined_logged = true;
			U_LOG_W("Leia VK DP: PQ (HDR10) atlas declined - the SR Vulkan weaver has no PQ colour-encoding "
			        "path (srWeaverSetColorEncoding is D3D11-only); the atlas stays SDR (logged once)");
		}
		return false;
	}
	default: return false;
	}
}
#endif


/*
 *
 * Factory function — matches xrt_dp_factory_vk_fn_t signature.
 *
 */

/*!
 * The one creation path. @p for_screen selects the per-screen weaver
 * (multi-screen M6, leiasr_create_for_screen, bound to @p display_id and
 * reporting @p origin); false is the plain factory, byte-identical to before.
 */
static xrt_result_t
leia_dp_create_vk(void *vk_bundle_ptr,
                  void *vk_cmd_pool,
                  void *window_handle,
                  int32_t target_format,
                  bool for_screen,
                  uint64_t display_id,
                  const struct leia_win_screen_origin *origin,
                  struct xrt_display_processor **out_xdp)
{
	// Install-order P-a: the SR client DLLs are delay-loaded. Bind them all
	// before the first SR call, or a missing/mismatched SR platform faults at
	// the call site. The bind logs its own outcome once.
	if (leia_sr_client_bind() != LEIA_SR_BIND_OK) {
		U_LOG_W("Leia VK DP: SR platform client DLLs not usable — not creating the display processor");
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}
	// NOTE: no weaver preload here any more. The weaver DLL is no longer a
	// delay-loaded import bound by base name — leia_vk_weaver_select_backend()
	// picks the right one for the installed LeiaSR and LoadLibrary's it by
	// absolute path, so there is nothing to front-run. Preloading the legacy DLL
	// here would additionally leave a pre-stamp weaver resident on machines that
	// must use the stamp-aware one.

	// Extract Vulkan handles from vk_bundle.
	struct vk_bundle *vk = (struct vk_bundle *)vk_bundle_ptr;

	// Allocate and fully initialize the display-processor struct BEFORE
	// creating the SR Vulkan weaver. CreateVulkanWeaver triggers heavy
	// NVIDIA Vulkan shader-compiler heap churn (host-side LLVM pipeline
	// compilation). If this small struct is allocated *after* that churn it
	// can land on a heap block the driver's compiler later reuses, stomping
	// the vtable — observed standalone on the Leia box as a garbage
	// get_display_pixel_info pointer (vtable offset 0x38) crashing
	// xrCreateSession. Allocating + initializing first keeps the block out
	// of the weaver/driver's freed-and-reused region.
	struct leia_display_processor *ldp = (struct leia_display_processor *)calloc(1, sizeof(*ldp));
	if (ldp == NULL) {
		return XRT_ERROR_ALLOCATION;
	}

	// ADR-020 rule 1: advertise the vtable size (calloc zeroed reserved_0).
	// Tells the runtime which slots this plug-in actually built. #573: advertise
	// the _vk variant size so the runtime recognizes the appended
	// set_transparent_background slot (the per-API struct_size gate).
	ldp->base.base.struct_size = static_cast<uint32_t>(sizeof(struct xrt_display_processor_vk));
	ldp->base.base.process_atlas = leia_dp_process_atlas;
	ldp->base.base.get_render_pass = leia_dp_get_render_pass;
	ldp->base.base.get_predicted_eye_positions = leia_dp_get_predicted_eye_positions;
#ifdef XRT_DP_VK_HAS_EYE_POSITIONS_AT
	ldp->base.get_eye_positions_at = leia_dp_get_eye_positions_at;
#endif
	ldp->base.base.get_window_metrics = leia_dp_get_window_metrics;
	ldp->base.base.request_display_mode = leia_dp_request_display_mode;
	ldp->base.base.set_eye_tracking_mode = leia_dp_set_eye_tracking_mode;
	ldp->base.base.get_hardware_3d_state = leia_dp_get_hardware_3d_state;
	ldp->base.base.get_display_dimensions = leia_dp_get_display_dimensions;
	ldp->base.base.get_display_pixel_info = leia_dp_get_display_pixel_info;
	ldp->base.base.is_alpha_native = leia_dp_is_alpha_native;
	ldp->base.base.set_background_2d = leia_dp_set_background_2d; // #491 part 3
	ldp->base.base.destroy = leia_dp_destroy;
	ldp->base.notify_target_recreated = leia_dp_notify_target_recreated; // #602 (appended VK-variant slot)
#ifdef XRT_DP_VK_HAS_WEAVE_SUBMITTED
	ldp->base.weave_submitted = leia_dp_vk_weave_submitted; // late latching (appended VK-variant slot)
#endif
#ifdef XRT_DP_VK_HAS_FRAME_TIMING
	ldp->base.set_frame_timing = leia_dp_vk_set_frame_timing; // weave-latency timing loop (appended VK-variant slot)
#endif
#ifdef XRT_DP_VK_HAS_PREDICTED_SCANOUT
	ldp->base.set_predicted_scanout = leia_dp_vk_set_predicted_scanout; // #206 per-weave forward horizon (appended VK-variant slot)
#endif
#ifdef XRT_DP_VK_HAS_BACKEND_STATE
	ldp->base.get_backend_state = leia_dp_vk_get_backend_state; // #158 SR restart (appended VK-variant slot)
#endif
#if defined(XRT_DP_VK_HAS_BACKGROUND_PREVIEW) && defined(LEIA_BG_CAPTURE_HAS_PREVIEW)
	ldp->base.get_background_preview = leia_dp_vk_get_background_preview; // #224 rear depth budget (appended VK-variant slot)
#endif
	ldp->base.set_transparent_background = leia_dp_vk_set_transparent_background; // #573 (appended slot)
#ifdef XRT_DP_VK_HAS_PRESENT_ORIGIN
	ldp->base.set_present_origin = leia_dp_vk_set_present_origin; // multi-screen M6 (windowless segment phase)
#endif
#ifdef XRT_DP_VK_HAS_SCANOUT_CAPS
	ldp->base.get_scanout_caps = leia_dp_vk_get_scanout_caps; // runtime ADR-060 R2 (L4), runtime#2721
#endif
#ifdef XRT_DP_VK_HAS_SNAP_WINDOW_RECT
	ldp->base.snap_window_rect = leia_dp_vk_snap_window_rect; // runtime#2726 drag phase-snap (appended VK-variant slot)
#endif
#ifdef XRT_DP_VK_HAS_OUTPUT_ENTRY
	ldp->base.set_output_entry = leia_dp_vk_set_output_entry; // the screen's 3D mode (appended VK-variant slot)
#endif
#ifdef XRT_DP_VK_HAS_ATLAS_ENCODING_QUERY
	ldp->base.accepts_atlas_encoding = leia_dp_vk_accepts_atlas_encoding; // #2340: explicit "no" for PQ
#endif
	ldp->vk = vk;
	ldp->view_count = 2;
	ldp->hwnd_opaque = window_handle;

	// Now create the SR Vulkan weaver (spins up SR senses + NV VK pipelines).
	struct leiasr *leiasr = NULL;
	xrt_result_t ret =
	    for_screen
	        ? leiasr_create_for_screen(5.0, vk->device, vk->physical_device, vk->main_queue->queue,
	                                   (VkCommandPool)(uintptr_t)vk_cmd_pool, window_handle, display_id, origin,
	                                   &leiasr)
	        : leiasr_create(5.0, vk->device, vk->physical_device, vk->main_queue->queue,
	                        (VkCommandPool)(uintptr_t)vk_cmd_pool, window_handle, &leiasr);
	if (ret != XRT_SUCCESS || leiasr == NULL) {
		U_LOG_W("Failed to create SR Vulkan weaver, continuing without interlacing");
		free(ldp);
		return ret != XRT_SUCCESS ? ret : XRT_ERROR_DEVICE_CREATION_FAILED;
	}
	ldp->leiasr = leiasr;

	// Create a render pass compatible with the SR weaver's output.
	// The weaver renders to a single color attachment (no depth).
	// Use the target_format passed by the compositor, or B8G8R8A8_UNORM as default.
	VkFormat rp_format = (target_format != 0) ? (VkFormat)target_format : VK_FORMAT_B8G8R8A8_UNORM;
	VkAttachmentDescription color_attachment = {
	    .format = rp_format,
	    .samples = VK_SAMPLE_COUNT_1_BIT,
	    .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
	    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
	    .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
	    .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
	    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	    .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
	};
	VkAttachmentReference color_ref = {
	    .attachment = 0,
	    .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	};
	VkSubpassDescription subpass = {
	    .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
	    .colorAttachmentCount = 1,
	    .pColorAttachments = &color_ref,
	};
	VkRenderPassCreateInfo rp_info = {
	    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
	    .attachmentCount = 1,
	    .pAttachments = &color_attachment,
	    .subpassCount = 1,
	    .pSubpasses = &subpass,
	};
	VkRenderPass render_pass = VK_NULL_HANDLE;
	VkResult vk_ret = vk->vkCreateRenderPass(vk->device, &rp_info, NULL, &render_pass);
	if (vk_ret != VK_SUCCESS) {
		U_LOG_E("Leia VK DP: failed to create render pass: %d", vk_ret);
		leiasr_destroy(leiasr);
		free(ldp);
		return XRT_ERROR_VULKAN;
	}

	// vtable + leiasr/vk/view_count/hwnd_opaque were set above (before the
	// weaver) for heap-isolation; only the render pass remains.
	ldp->render_pass = render_pass;

	*out_xdp = &ldp->base.base;

	U_LOG_W("Created Leia SR %sdisplay processor (factory, owns weaver, render_pass=%p)",
	        for_screen ? "Vulkan per-screen " : "", (void *)render_pass);

	return XRT_SUCCESS;
}

extern "C" xrt_result_t
leia_dp_factory_vk(void *vk_bundle_ptr,
                   void *vk_cmd_pool,
                   void *window_handle,
                   int32_t target_format,
                   struct xrt_display_processor **out_xdp)
{
	return leia_dp_create_vk(vk_bundle_ptr, vk_cmd_pool, window_handle, target_format, /*for_screen=*/false, 0,
	                         nullptr, out_xdp);
}

/*
 * Multi-screen M6 (Windows, Vulkan): one DP per screen a spanning window
 * covers — the Vulkan twin of leia_dp_factory_d3d11_for_screen. The screen's
 * SR display id comes from the binding when the runtime carries one, else from
 * this plug-in's own per-monitor claim (probe_displays joined
 * srEnumerateDisplays and kept the monitor -> displayId map). Ids are not
 * stable across display-config events, so they are resolved here, at create,
 * never cached beyond the DP's life.
 */
extern "C" xrt_result_t
leia_dp_factory_vk_for_screen(struct xrt_plugin_instance *inst,
                              void *vk_bundle,
                              void *vk_cmd_pool,
                              void *window_handle,
                              int32_t target_format,
                              const struct xrt_screen_binding *binding,
                              struct xrt_display_processor **out_xdp)
{
	(void)inst;
	if (binding == NULL || out_xdp == NULL) {
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}
	uint64_t display_id = 0;
	if (binding->struct_size > offsetof(struct xrt_screen_binding, display_id)) {
		display_id = binding->display_id;
	}
	if (display_id == 0) {
		struct leia_win_claim_binding claim = {};
		if (leia_win_claims_lookup(binding->monitor_id, &claim)) {
			display_id = claim.sr_display_id;
		}
	}
	U_LOG_W(
	    "Leia VK per-screen DP: monitor 0x%016llx ('%s', %dx%d @ %d,%d, serial '%s') -> SR display "
	    "0x%016llx, window %p",
	    (unsigned long long)binding->monitor_id, binding->device_name, (int)binding->desktop_width,
	    (int)binding->desktop_height, (int)binding->desktop_left, (int)binding->desktop_top, binding->serial,
	    (unsigned long long)display_id, window_handle);
	// runtime #2311: the DP reports the binding's desktop origin, never the
	// SR location (a snapshot that can be a Windows display transient's).
	const struct leia_win_screen_origin origin = leia_win_screen_origin_from_binding(
	    binding->desktop_left, binding->desktop_top, binding->desktop_width, binding->desktop_height);
	return leia_dp_create_vk(vk_bundle, vk_cmd_pool, window_handle, target_format, /*for_screen=*/true, display_id,
	                         &origin, out_xdp);
}


/*
 *
 * Legacy creation function — wraps an existing leiasr handle.
 * Kept for backward compatibility during the refactoring transition.
 *
 */

extern "C" xrt_result_t
leia_display_processor_create(struct leiasr *leiasr, struct xrt_display_processor **out_xdp)
{
	if (leiasr == NULL || out_xdp == NULL) {
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	struct leia_display_processor *ldp = (struct leia_display_processor *)calloc(1, sizeof(*ldp));
	if (ldp == NULL) {
		return XRT_ERROR_ALLOCATION;
	}

	// ADR-020 rule 1: advertise the vtable size (calloc zeroed reserved_0).
	// #573: advertise the _vk variant size (see factory note).
	ldp->base.base.struct_size = static_cast<uint32_t>(sizeof(struct xrt_display_processor_vk));
	ldp->base.base.process_atlas = leia_dp_process_atlas;
	ldp->base.base.get_predicted_eye_positions = leia_dp_get_predicted_eye_positions;
#ifdef XRT_DP_VK_HAS_EYE_POSITIONS_AT
	ldp->base.get_eye_positions_at = leia_dp_get_eye_positions_at;
#endif
	ldp->base.base.get_window_metrics = leia_dp_get_window_metrics;
	ldp->base.base.request_display_mode = leia_dp_request_display_mode;
	ldp->base.base.set_eye_tracking_mode = leia_dp_set_eye_tracking_mode;
	ldp->base.base.get_hardware_3d_state = leia_dp_get_hardware_3d_state;
	ldp->base.base.get_display_dimensions = leia_dp_get_display_dimensions;
	ldp->base.base.get_display_pixel_info = leia_dp_get_display_pixel_info;
	ldp->base.base.is_alpha_native = leia_dp_is_alpha_native;
	ldp->base.base.set_background_2d = leia_dp_set_background_2d; // #491 part 3
	// #573 — appended transparency slot. The legacy path never sets hwnd_opaque,
	// so the enable degrades to a graceful no-op (compose can't start without an
	// HWND); kept wired for vtable parity with the factory.
	ldp->base.set_transparent_background = leia_dp_vk_set_transparent_background;
#ifdef XRT_DP_VK_HAS_ATLAS_ENCODING_QUERY
	ldp->base.accepts_atlas_encoding = leia_dp_vk_accepts_atlas_encoding; // #2340 (vtable parity with the factory)
#endif
#ifdef XRT_DP_VK_HAS_SNAP_WINDOW_RECT
	ldp->base.snap_window_rect = leia_dp_vk_snap_window_rect; // runtime#2726 (vtable parity with the factory)
#endif
#ifdef XRT_DP_VK_HAS_OUTPUT_ENTRY
	ldp->base.set_output_entry = leia_dp_vk_set_output_entry; // the screen's 3D mode (vtable parity with the factory)
#endif
	// Legacy: does NOT own leiasr — use a destroy that skips leiasr_destroy.
	// For now just assign the full destroy; callers will be migrated to factory.
	ldp->base.base.destroy = leia_dp_destroy;
	ldp->base.notify_target_recreated = leia_dp_notify_target_recreated; // #602 (appended VK-variant slot)
#ifdef XRT_DP_VK_HAS_WEAVE_SUBMITTED
	ldp->base.weave_submitted = leia_dp_vk_weave_submitted; // late latching (appended VK-variant slot)
#endif
#ifdef XRT_DP_VK_HAS_FRAME_TIMING
	ldp->base.set_frame_timing = leia_dp_vk_set_frame_timing; // weave-latency timing loop (appended VK-variant slot)
#endif
#ifdef XRT_DP_VK_HAS_PREDICTED_SCANOUT
	ldp->base.set_predicted_scanout = leia_dp_vk_set_predicted_scanout; // #206 per-weave forward horizon (appended VK-variant slot)
#endif
#ifdef XRT_DP_VK_HAS_BACKEND_STATE
	ldp->base.get_backend_state = leia_dp_vk_get_backend_state; // #158 SR restart (appended VK-variant slot)
#endif
#if defined(XRT_DP_VK_HAS_BACKGROUND_PREVIEW) && defined(LEIA_BG_CAPTURE_HAS_PREVIEW)
	ldp->base.get_background_preview = leia_dp_vk_get_background_preview; // #224 rear depth budget (appended VK-variant slot)
#endif

	ldp->leiasr = leiasr;
	ldp->view_count = 2;

	*out_xdp = &ldp->base.base;

	U_LOG_W("Created Leia SR display processor (legacy, owns weaver)");

	return XRT_SUCCESS;
}
