// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Android stereo camera, GPU frames (runtime XR_DXR_stereo_camera v9
 *         §5.10, §9c): the platform-neutral half. Host-tested by
 *         tests/test_stereo_camera_android_gpu.c (Linux CI).
 *
 * In GPU delivery a matched pair is not packed: both eyes' images stay alive
 * and their AHardwareBuffers go to the runtime by reference. This file holds
 * what decides about them without touching Android:
 *
 * - the budget: how many taken frames the runtime may hold
 *   (xrt_plugin_stereo_camera_gpu_caps::max_frames_out) so that the image
 *   readers never run dry (leia_scam_gpu_max_frames_out);
 * - the geometry: the eye rectangle and turn that reproduce exactly the eye
 *   CPU delivery packs (leia_scam_gpu_eye_rect);
 * - the ledger: buffer sets (one per pair of image readers), the frames the
 *   runtime took from them (one token each), stable buffer ids, and WHEN a
 *   set's readers may be freed (leia_scam_gpu_ledger_pop_dead).
 *
 * Every pointer here (reader, image, buffer) is an opaque handle: the ledger
 * never dereferences one. The caller (leia_stereo_camera_android.cpp) guards a
 * ledger with one mutex and does the Android calls the ledger's answers ask for.
 *
 * @ingroup drv_leia_android
 */

#pragma once

#include "leia_stereo_camera_android_modes.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 *
 * Buffer kind (debug.dxr.leia.scam_gpu_kind).
 *
 */

//! What the per-lens image readers are allocated as in GPU delivery.
enum leia_scam_gpu_kind
{
	//! YUV_420_888 with GPU_SAMPLED_IMAGE | CPU_READ_OFTEN: sampled on a GPU and
	//! lockable for CPU reads (the runtime may serve CPU consumers from them).
	//! The default (spec §5.10.11 decision 6).
	LEIA_SCAM_GPU_KIND_CPU_GPU = 0,
	//! PRIVATE with GPU_SAMPLED_IMAGE only: GPU-only buffers.
	LEIA_SCAM_GPU_KIND_GPU = 1,
};

/*!
 * Parse a debug.dxr.leia.scam_gpu_kind value: "cpu_gpu" or "gpu"; NULL or ""
 * = the default (cpu_gpu). False (and @p out = the default) for anything else.
 */
bool
leia_scam_gpu_parse_kind(const char *s, enum leia_scam_gpu_kind *out);

/*
 *
 * Budget.
 *
 */

/*!
 * Images per lens the plug-in itself holds at most in GPU delivery, never
 * counting a frame the runtime took:
 *  - @p pending_per_eye images waiting for their partner (on_eye trims to it),
 *  - 1 just acquired on the reader's thread, before it is queued or paired,
 *  - 1 in the published pair nobody fetched yet (latest-wins: one slot),
 *  - 1 in the pair wait_frame handed out and the runtime has not taken or
 *    released yet.
 */
uint32_t
leia_scam_gpu_plugin_need(uint32_t pending_per_eye);

/*!
 * xrt_plugin_stereo_camera_gpu_caps::max_frames_out for readers of
 * @p images_per_reader images (AImageReader maxImages: the images a consumer
 * may hold at once): what is left after the plug-in's own need. 0 = too few
 * images for GPU delivery at all (the caps then advertise none).
 */
uint32_t
leia_scam_gpu_max_frames_out(uint32_t images_per_reader, uint32_t pending_per_eye);

/*!
 * Images per lens reader by default (debug.dxr.leia.scam_gpu_images overrides
 * it). With 2 pending per eye it leaves the runtime 7: one grant of the
 * runtime's spec v9 §5.10.3 as revised 2026-12-04 (maxHeldFrames 2 + 2
 * released behind release fences + 1 pending + 1 on its camera thread + 1 for
 * its refinement's read of a CPU-mappable frame).
 */
#define LEIA_SCAM_GPU_IMAGES_DEFAULT 12u
//! What one runtime grant needs with CPU-mappable buffers (the arithmetic above).
#define LEIA_SCAM_GPU_RUNTIME_GRANT 7u

/*
 *
 * Geometry.
 *
 */

/*!
 * The eye CPU delivery packs from a @p buf_w x @p buf_h lens image of a stream
 * of geometry @p g, as xrt_plugin_stereo_camera_gpu_frame::eye_rect +
 * ::eye_rotation: @p rect = x, y, w, h of the crop in buffer pixels BEFORE the
 * turn (the centred g->crop_w x g->crop_h, offsets rounded down to even, as the
 * packer keeps chroma aligned; clamped to the buffer like the packer), and
 * @p rotation = the clockwise turn the packer applies (g->rot). The published
 * eye is that rectangle turned clockwise by @p rotation; its size is
 * leia_scam_eye_size(g).
 */
void
leia_scam_gpu_eye_rect(const struct leia_scam_eye_geom *g,
                       uint32_t buf_w,
                       uint32_t buf_h,
                       uint32_t rect[4],
                       uint32_t *rotation);

/*
 *
 * Ids.
 *
 */

//! A new id, unique in the process and never 0 (buffer sets, buffer ids, tokens).
uint64_t
leia_scam_gpu_new_id(void);

/*
 *
 * Ledger.
 *
 * INVARIANT (what makes teardown safe in every order of release, set retire
 * and close): a set's readers are handed back for freeing (pop_dead) only when
 * the set is RETIRED (no capture session targets it and it is no longer the
 * installed set, so no new image of it is ever queued, paired or published)
 * AND no frame taken from it is still out. A frame stops being "out" only in
 * leia_scam_gpu_ledger_release, which hands its images back to the caller in
 * the same critical section; the caller deletes them before it lets go of the
 * ledger's lock. So no image is ever deleted after its reader, and no reader is
 * ever deleted while one of its images is with the runtime.
 *
 */

//! Sets alive at once: the installed one plus retired ones still lending frames.
#define LEIA_SCAM_GPU_MAX_SETS 32
//! Frames out at once, over every set.
#define LEIA_SCAM_GPU_MAX_FRAMES 32
//! Distinct buffers one set may lend (two readers' queues).
#define LEIA_SCAM_GPU_MAX_BUFS 64

struct leia_scam_gpu_set
{
	bool used;
	//! No session targets it any more and it is not the installed set.
	bool retired;
	uint64_t id; //!< xrt_plugin_stereo_camera_gpu_frame::buffer_set, never 0
	void *reader[2];
	uint32_t taken; //!< frames of this set the runtime holds
	uint32_t n_bufs;
	void *buf[LEIA_SCAM_GPU_MAX_BUFS];
	uint64_t buf_id[LEIA_SCAM_GPU_MAX_BUFS];
};

struct leia_scam_gpu_frame
{
	bool used;
	uint64_t token;
	uint64_t set_id;
	void *img[2];
};

struct leia_scam_gpu_ledger
{
	uint32_t max_out;     //!< max_frames_out: frames out at once, over every set
	uint32_t taken_total; //!< frames out now
	struct leia_scam_gpu_set sets[LEIA_SCAM_GPU_MAX_SETS];
	struct leia_scam_gpu_frame frames[LEIA_SCAM_GPU_MAX_FRAMES];
};

//! Empty ledger that lets the runtime hold @p max_out frames.
void
leia_scam_gpu_ledger_init(struct leia_scam_gpu_ledger *l, uint32_t max_out);

/*!
 * A new INSTALLED set of the two readers. False = no room (more sets alive
 * than LEIA_SCAM_GPU_MAX_SETS: the caller does not use the readers for GPU
 * delivery).
 */
bool
leia_scam_gpu_ledger_open_set(struct leia_scam_gpu_ledger *l, void *reader0, void *reader1, uint64_t *out_id);

/*!
 * Set @p id is retired. True = it is dead now (no frame out): pop_dead hands
 * it back. False = frames still out (or no such set): the last release makes
 * it dead.
 */
bool
leia_scam_gpu_ledger_retire_set(struct leia_scam_gpu_ledger *l, uint64_t id);

/*!
 * The stable id of buffer @p buf of set @p set_id: the id it got the first
 * time this set lent it, or a new one (@p out_new true: the caller keeps its
 * own reference to the buffer until the set is popped, so the pointer cannot
 * name another buffer while the set lives). 0 = unknown set, or no room.
 */
uint64_t
leia_scam_gpu_ledger_buffer_id(struct leia_scam_gpu_ledger *l, uint64_t set_id, void *buf, bool *out_new);

enum leia_scam_gpu_take
{
	LEIA_SCAM_GPU_TAKE_OK = 0,
	//! The runtime already holds max_out frames: the frame is dropped (latest-wins).
	LEIA_SCAM_GPU_TAKE_BUDGET = 1,
	//! The set is retired or unknown: its frames are not handed out any more.
	LEIA_SCAM_GPU_TAKE_RETIRED = 2,
	//! No room in the frame table.
	LEIA_SCAM_GPU_TAKE_FULL = 3,
};

/*!
 * The runtime takes the pair (@p img per eye) of set @p set_id: a new token
 * (never 0). Anything but OK leaves the ledger unchanged; the images stay the
 * caller's.
 */
enum leia_scam_gpu_take
leia_scam_gpu_ledger_take(struct leia_scam_gpu_ledger *l, uint64_t set_id, void *const img[2], uint64_t *out_token);

/*!
 * The runtime gives frame @p token back. True = it was out: @p out_img are its
 * images (the caller deletes them before releasing the ledger's lock), and
 * @p out_set_dead says the set is now dead (pop_dead). False = unknown token
 * (never taken, or already released): nothing changes.
 */
bool
leia_scam_gpu_ledger_release(struct leia_scam_gpu_ledger *l, uint64_t token, void *out_img[2], bool *out_set_dead);

/*!
 * Any frame still out, removed as if released (close, when the runtime broke
 * its "every release before close" promise). False = none.
 */
bool
leia_scam_gpu_ledger_pop_frame(struct leia_scam_gpu_ledger *l, void *out_img[2]);

/*!
 * One dead set (retired, no frame out), removed from the ledger and copied to
 * @p out: the caller frees its readers, then drops its buffer references.
 * False = none.
 */
bool
leia_scam_gpu_ledger_pop_dead(struct leia_scam_gpu_ledger *l, struct leia_scam_gpu_set *out);

//! Sets alive (installed + retired with frames out + dead not popped yet).
uint32_t
leia_scam_gpu_ledger_live_sets(const struct leia_scam_gpu_ledger *l);

#ifdef __cplusplus
}
#endif
