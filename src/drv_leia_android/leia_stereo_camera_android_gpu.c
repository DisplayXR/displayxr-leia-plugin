// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Android stereo camera, GPU frames: the platform-neutral half. See
 *         the header.
 * @ingroup drv_leia_android
 */

#include "leia_stereo_camera_android_gpu.h"

#include <string.h>

bool
leia_scam_gpu_parse_kind(const char *s, enum leia_scam_gpu_kind *out)
{
	*out = LEIA_SCAM_GPU_KIND_CPU_GPU;
	if (s == NULL || s[0] == '\0' || strcmp(s, "cpu_gpu") == 0) {
		return true;
	}
	if (strcmp(s, "gpu") == 0) {
		*out = LEIA_SCAM_GPU_KIND_GPU;
		return true;
	}
	return false;
}

uint32_t
leia_scam_gpu_plugin_need(uint32_t pending_per_eye)
{
	// Waiting for a partner, + the one just acquired, + the unfetched published
	// pair, + the pair handed out and not yet taken or released.
	return pending_per_eye + 3u;
}

uint32_t
leia_scam_gpu_max_frames_out(uint32_t images_per_reader, uint32_t pending_per_eye)
{
	const uint32_t need = leia_scam_gpu_plugin_need(pending_per_eye);
	return images_per_reader > need ? images_per_reader - need : 0u;
}

void
leia_scam_gpu_eye_rect(const struct leia_scam_eye_geom *g,
                       uint32_t buf_w,
                       uint32_t buf_h,
                       uint32_t rect[4],
                       uint32_t *rotation)
{
	// What the packer reads (pack_eye / pack_eye_turned in
	// leia_stereo_camera_android_pack.h): the centred crop of the capture,
	// before the turn, offsets rounded down to even; never wider or taller than
	// the image it is cut from.
	const uint32_t w = g->crop_w < buf_w ? g->crop_w : buf_w;
	const uint32_t h = g->crop_h < buf_h ? g->crop_h : buf_h;
	rect[0] = ((buf_w - w) / 2u) & ~1u;
	rect[1] = ((buf_h - h) / 2u) & ~1u;
	rect[2] = w;
	rect[3] = h;
	*rotation = g->rot;
}

uint64_t
leia_scam_gpu_new_id(void)
{
	static uint64_t next = 0;
	uint64_t id;
	do {
		id = __atomic_add_fetch(&next, 1, __ATOMIC_RELAXED);
	} while (id == 0); // never 0, not even after 2^64 ids
	return id;
}

void
leia_scam_gpu_ledger_init(struct leia_scam_gpu_ledger *l, uint32_t max_out)
{
	memset(l, 0, sizeof(*l));
	l->max_out = max_out;
}

static struct leia_scam_gpu_set *
find_set(struct leia_scam_gpu_ledger *l, uint64_t id)
{
	if (id == 0) {
		return NULL;
	}
	for (int i = 0; i < LEIA_SCAM_GPU_MAX_SETS; i++) {
		if (l->sets[i].used && l->sets[i].id == id) {
			return &l->sets[i];
		}
	}
	return NULL;
}

bool
leia_scam_gpu_ledger_open_set(struct leia_scam_gpu_ledger *l, void *reader0, void *reader1, uint64_t *out_id)
{
	for (int i = 0; i < LEIA_SCAM_GPU_MAX_SETS; i++) {
		struct leia_scam_gpu_set *s = &l->sets[i];
		if (s->used) {
			continue;
		}
		memset(s, 0, sizeof(*s));
		s->used = true;
		s->id = leia_scam_gpu_new_id();
		s->reader[0] = reader0;
		s->reader[1] = reader1;
		*out_id = s->id;
		return true;
	}
	*out_id = 0;
	return false;
}

bool
leia_scam_gpu_ledger_retire_set(struct leia_scam_gpu_ledger *l, uint64_t id)
{
	struct leia_scam_gpu_set *s = find_set(l, id);
	if (s == NULL) {
		return false;
	}
	s->retired = true;
	return s->taken == 0;
}

uint64_t
leia_scam_gpu_ledger_buffer_id(struct leia_scam_gpu_ledger *l, uint64_t set_id, void *buf, bool *out_new)
{
	*out_new = false;
	struct leia_scam_gpu_set *s = find_set(l, set_id);
	if (s == NULL || buf == NULL) {
		return 0;
	}
	for (uint32_t i = 0; i < s->n_bufs; i++) {
		if (s->buf[i] == buf) {
			return s->buf_id[i];
		}
	}
	if (s->n_bufs >= LEIA_SCAM_GPU_MAX_BUFS) {
		return 0;
	}
	s->buf[s->n_bufs] = buf;
	s->buf_id[s->n_bufs] = leia_scam_gpu_new_id();
	*out_new = true;
	return s->buf_id[s->n_bufs++];
}

enum leia_scam_gpu_take
leia_scam_gpu_ledger_take(struct leia_scam_gpu_ledger *l, uint64_t set_id, void *const img[2], uint64_t *out_token)
{
	*out_token = 0;
	struct leia_scam_gpu_set *s = find_set(l, set_id);
	if (s == NULL || s->retired) {
		return LEIA_SCAM_GPU_TAKE_RETIRED;
	}
	if (l->taken_total >= l->max_out) {
		return LEIA_SCAM_GPU_TAKE_BUDGET;
	}
	for (int i = 0; i < LEIA_SCAM_GPU_MAX_FRAMES; i++) {
		struct leia_scam_gpu_frame *f = &l->frames[i];
		if (f->used) {
			continue;
		}
		f->used = true;
		f->token = leia_scam_gpu_new_id();
		f->set_id = set_id;
		f->img[0] = img[0];
		f->img[1] = img[1];
		s->taken++;
		l->taken_total++;
		*out_token = f->token;
		return LEIA_SCAM_GPU_TAKE_OK;
	}
	return LEIA_SCAM_GPU_TAKE_FULL;
}

//! Remove frame @p f (out), its images to @p out_img; true when its set is now dead.
static bool
drop_frame(struct leia_scam_gpu_ledger *l, struct leia_scam_gpu_frame *f, void *out_img[2])
{
	out_img[0] = f->img[0];
	out_img[1] = f->img[1];
	struct leia_scam_gpu_set *s = find_set(l, f->set_id);
	memset(f, 0, sizeof(*f));
	l->taken_total--;
	if (s == NULL) {
		return false; // cannot happen: a set is never popped with frames out
	}
	s->taken--;
	return s->retired && s->taken == 0;
}

bool
leia_scam_gpu_ledger_release(struct leia_scam_gpu_ledger *l, uint64_t token, void *out_img[2], bool *out_set_dead)
{
	*out_set_dead = false;
	out_img[0] = out_img[1] = NULL;
	if (token == 0) {
		return false;
	}
	for (int i = 0; i < LEIA_SCAM_GPU_MAX_FRAMES; i++) {
		struct leia_scam_gpu_frame *f = &l->frames[i];
		if (f->used && f->token == token) {
			*out_set_dead = drop_frame(l, f, out_img);
			return true;
		}
	}
	return false;
}

bool
leia_scam_gpu_ledger_pop_frame(struct leia_scam_gpu_ledger *l, void *out_img[2])
{
	for (int i = 0; i < LEIA_SCAM_GPU_MAX_FRAMES; i++) {
		if (l->frames[i].used) {
			(void)drop_frame(l, &l->frames[i], out_img);
			return true;
		}
	}
	return false;
}

bool
leia_scam_gpu_ledger_pop_dead(struct leia_scam_gpu_ledger *l, struct leia_scam_gpu_set *out)
{
	for (int i = 0; i < LEIA_SCAM_GPU_MAX_SETS; i++) {
		struct leia_scam_gpu_set *s = &l->sets[i];
		if (s->used && s->retired && s->taken == 0) {
			*out = *s;
			memset(s, 0, sizeof(*s));
			return true;
		}
	}
	return false;
}

uint32_t
leia_scam_gpu_ledger_live_sets(const struct leia_scam_gpu_ledger *l)
{
	uint32_t n = 0;
	for (int i = 0; i < LEIA_SCAM_GPU_MAX_SETS; i++) {
		n += l->sets[i].used ? 1u : 0u;
	}
	return n;
}
