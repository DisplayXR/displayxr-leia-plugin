// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  ABI-neutral wrapper over the SR Vulkan weaver.
 * @ingroup drv_leia
 *
 * ## Why this layer exists
 *
 * `SR::IVulkanWeaver1` is **not binary-stable across LeiaSR versions**. In
 * 1.37.1 (ST-5318, the "Vulkan goes official" change) the interface gained a
 * *mono* `setInputViewTexture(VkImageView, int, int, VkFormat)` overload,
 * declared **before** the existing stereo one. MSVC lays contiguous same-name
 * virtual overloads out in **reverse declaration order**, so the stereo slot is
 * preserved but every method declared after that group shifts down by one:
 * a binary compiled against the old header calls `setOutputFrameBuffer` and
 * lands on mono `setInputViewTexture`. Silent corruption, not a clean failure.
 *
 * `CreateVulkanWeaver`'s exported mangling is **identical** across every
 * version, so the export name cannot be used to detect which ABI a DLL
 * implements. The ABI must be selected from the environment instead — see
 * `leia_vk_weaver_select_backend()`.
 *
 * Only `IVulkanWeaver1`-declared methods are affected. `weave()`, `setLatency()`,
 * `getPredictedEyePositions()` and `destroy()` come from `IWeaverBase1` /
 * `IDestroyable`, which are **virtual** bases — they dispatch through a separate
 * subobject vtable that did not change. They are routed through this layer
 * anyway so callers never hold a version-typed pointer.
 *
 * ## How it is used
 *
 * `leia_vk_weaver_impl.cpp` is compiled **twice** (see CMakeLists), once against
 * each vendored `vkweaver.h` under `sr_vk_abi/`, producing two `ops` tables. No
 * SR Vulkan type ever crosses this header, so the two translation units never
 * share a definition of `SR::IVulkanWeaver1`.
 */

#pragma once

#include <vulkan/vulkan.h>
#include <windows.h>

#include <cstdint>

namespace SR {
class SRContext;
} // namespace SR

//! Which weaver ABI a backend DLL implements.
enum leia_vk_abi
{
	//! Pre-ST-5318 vtable. Correct only against a pre-stamp core (SR <= 1.34.x).
	LEIA_VK_ABI_LEGACY = 0,
	//! ST-5318 vtable, consumes the subpixel pixel-stamp. Required for SR >= 1.36.
	LEIA_VK_ABI_STAMP = 1,
};

/*!
 * Per-ABI dispatch table. One instance per vendored header variant, emitted by
 * the two builds of `leia_vk_weaver_impl.cpp`.
 *
 * `raw` is an `SR::IVulkanWeaver1 *` typed by whichever header that translation
 * unit was compiled against. It is opaque here on purpose.
 */
struct leia_vk_weaver_ops
{
	//! Calls the resolved `CreateVulkanWeaver`. Returns nullptr on failure and
	//! writes the SR `WeaverErrorCode` to `out_err` when non-null.
	void *(*create)(void *create_fn,
	                SR::SRContext *context,
	                VkDevice device,
	                VkPhysicalDevice physical_device,
	                VkQueue graphics_queue,
	                VkCommandPool command_pool,
	                HWND window,
	                int *out_err);

	void (*destroy)(void *raw);

	void (*set_viewport)(void *raw, RECT viewport);
	void (*set_scissor_rect)(void *raw, RECT scissor);
	void (*set_command_buffer)(void *raw, VkCommandBuffer cmd);
	void (*set_input_view_texture)(
	    void *raw, VkImageView left, VkImageView right, int width, int height, VkFormat format);
	void (*set_output_framebuffer)(void *raw, VkFramebuffer fb, int width, int height, VkFormat format);

	void (*set_latency)(void *raw, uint64_t latency_us);
	void (*weave)(void *raw);

	//! Returns false if the SDK threw — it throws ~per frame as routine control
	//! flow, and that must never cross the plug-in's C ABI.
	bool (*get_predicted_eye_positions)(void *raw, float left[3], float right[3]);

	/*!
	 * Tell the weaver the weave command buffer has been submitted, and on
	 * which queue. Vulkan-only: the weaver records into a command buffer the
	 * COMPOSITOR submits, so it cannot place its own completion marker the way
	 * the D3D11 and GL weavers do (D3D11_QUERY_EVENT / glFenceSync inside
	 * weave()). Without this, late latching silently declines to latch while
	 * enableLateLatching still reports success.
	 *
	 * NULL on the v1 backends — `weaveSubmitted` has no C++ surface for them to
	 * reach, so v1 simply never late-latches. Callers must null-check.
	 */
	void (*weave_submitted)(void *raw, VkQueue queue);

	/*!
	 * Enable late latching and report the EFFECTIVE state afterwards, not the
	 * enable's return. The vendor clears the flag itself on failure (e.g.
	 * "Exceeded maximum frames in flight"), and the unimplemented backends
	 * return a hardcoded false — so reading it back is the only way to know
	 * whether the enable took. Returns false if unsupported or if it did not
	 * take. NULL on the v1 backends.
	 *
	 * "Took" is the configured state only: even when true, the latch engages
	 * only with >=2 frames in flight (sr_weaver.h, srWeaverIsLateLatchingEnabled).
	 */
	bool (*enable_late_latching)(void *raw, bool enable);

	/*!
	 * `srWeaverSetTargetTime` -- the absolute weave target (SR SDK 1584).
	 * Returns the raw `SrResult` as an int so the caller can tell the two
	 * "no" codes apart (`SR_ERROR_FUNCTION_UNSUPPORTED` = older runtime,
	 * `SR_ERROR_FEATURE_NOT_SUPPORTED` = backend without the interface)
	 * without this header having to know the SR result enum.
	 *
	 * NULL on the v1 backends -- there is no C++ surface for it -- so the
	 * caller's null-check is what decides, in one place. Passing 0 clears,
	 * and the plug-in does that EXACTLY once per weaver, as the capability
	 * probe, before any real target is ever set: 1584's clear is broken.
	 * See leia_sr_v2_common.h.
	 */
	int (*set_target_time)(void *raw, uint64_t target_time_us);

	/*!
	 * `srWeaverGetLatency` -- the horizon the last weave's target resolved to.
	 * ACCEPTANCE READBACK ONLY; never a horizon for our own maths.
	 * NULL on the v1 backends.
	 */
	bool (*get_latency)(void *raw, uint64_t *out_latency_us);

	/*!
	 * `srWeaverPredictEyePositionsAt` -- eyes (mm) predicted for an absolute
	 * time on `srGetTimeUs`' clock. Returns the raw `SrResult` as an int, as
	 * @ref set_target_time does. NULL on the v1 backends and on a build
	 * against an SR SDK without the call. Any thread.
	 */
	int (*predict_eye_positions_at)(void *raw, uint64_t target_time_us, float left[3], float right[3]);
};

//! Dispatch table compiled against `sr_vk_abi/legacy/sr/weaver/vkweaver.h`.
const struct leia_vk_weaver_ops *
leia_vk_weaver_ops_legacy(void);

//! Dispatch table compiled against `sr_vk_abi/stamp/sr/weaver/vkweaver.h`.
const struct leia_vk_weaver_ops *
leia_vk_weaver_ops_stamp(void);

#ifdef DXR_LEIA_HAS_SR_V2
/*!
 * Dispatch table backed by the SR v2 C99 Vulkan surface (`sr_vk.h`).
 *
 * Unlike the two above, this one is not selected by probing weaver DLLs — it is
 * chosen by `leia_sr_api_selected()`, and its `create` member is never called
 * (creation needs an `SrInstance`, which the shared signature has no room for;
 * `leia_sr.cpp` calls `srCreateWeaverVulkan` directly).
 */
const struct leia_vk_weaver_ops *
leia_vk_weaver_ops_v2(void);
#endif

/*!
 * The weaver DLL chosen for this machine, resolved once per process.
 */
struct leia_vk_weaver_backend
{
	enum leia_vk_abi abi;
	//! Loaded weaver module. Deliberately never freed — the SR weaver is not
	//! safe to unload once a context has touched it.
	HMODULE module;
	//! Resolved `CreateVulkanWeaver` (mangled name is version-independent).
	void *create_fn;
	//! Dispatch table matching `abi`.
	const struct leia_vk_weaver_ops *ops;
	//! Absolute path of the DLL actually loaded, for diagnostics.
	wchar_t dll_path[MAX_PATH];
};

/*!
 * Pick and load the correct weaver for the installed LeiaSR, idempotent and
 * cached. Selection is **capability-keyed, not version-parsed** — see the
 * implementation for the ordered rules.
 *
 * @return nullptr if no usable weaver could be resolved.
 */
const struct leia_vk_weaver_backend *
leia_vk_weaver_select_backend(void);
