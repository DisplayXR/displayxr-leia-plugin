// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Host test for leia_stereo_camera_android_gpu.c (Linux CI): GPU frames
 *         (runtime XR_DXR_stereo_camera v9 §5.10, §9c).
 *
 * - the budget (max_frames_out) the plug-in advertises for its readers;
 * - eye_rect + eye_rotation against the REAL CPU packer
 *   (leia_stereo_camera_android_pack.h): a consumer that crops eye_rect out of
 *   the lens image and turns it clockwise by eye_rotation must get exactly the
 *   eye CPU delivery packs, luma and chroma, for every turn, including
 *   captures whose centring offset is odd (the packer rounds it down to even);
 * - the ledger: ids and tokens, the budget across sets, and when a retired
 *   set's readers may be freed, in every order of release and retire.
 */

#include "leia_stereo_camera_android_gpu.h"
#include "leia_stereo_camera_android_pack.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail = 0;
#define CHECK(c)                                                                                                       \
	do {                                                                                                           \
		if (!(c)) {                                                                                            \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                            \
			g_fail++;                                                                                      \
		}                                                                                                      \
	} while (0)

/*
 *
 * Budget.
 *
 */

static void
test_budget(void)
{
	// The plug-in's own need per lens with kPendingPerEye = 2: 2 waiting for a
	// partner + 1 just acquired + 1 published + 1 handed out.
	CHECK(leia_scam_gpu_plugin_need(2) == 5);
	CHECK(leia_scam_gpu_max_frames_out(12, 2) == 7); // 12 images: the runtime holds 7 ...
	// The default fits one runtime grant with CPU-mappable buffers (the default kind).
	CHECK(leia_scam_gpu_max_frames_out(LEIA_SCAM_GPU_IMAGES_DEFAULT, 2) >= LEIA_SCAM_GPU_RUNTIME_GRANT);
	CHECK(leia_scam_gpu_max_frames_out(10, 2) == 5); // ... one grant of the runtime's spec v9 (2+2+1+1+1)
	CHECK(leia_scam_gpu_max_frames_out(6, 2) == 1);
	CHECK(leia_scam_gpu_max_frames_out(5, 2) == 0); // nothing left: no GPU delivery
	CHECK(leia_scam_gpu_max_frames_out(3, 2) == 0); // no wrap-around
	CHECK(leia_scam_gpu_max_frames_out(32, 2) == 27);
	CHECK(leia_scam_gpu_max_frames_out(10, 0) == 7);
}

static void
test_kind(void)
{
	enum leia_scam_gpu_kind k = LEIA_SCAM_GPU_KIND_GPU;
	CHECK(leia_scam_gpu_parse_kind(NULL, &k) && k == LEIA_SCAM_GPU_KIND_CPU_GPU);
	k = LEIA_SCAM_GPU_KIND_GPU;
	CHECK(leia_scam_gpu_parse_kind("", &k) && k == LEIA_SCAM_GPU_KIND_CPU_GPU);
	CHECK(leia_scam_gpu_parse_kind("cpu_gpu", &k) && k == LEIA_SCAM_GPU_KIND_CPU_GPU);
	CHECK(leia_scam_gpu_parse_kind("gpu", &k) && k == LEIA_SCAM_GPU_KIND_GPU);
	k = LEIA_SCAM_GPU_KIND_GPU;
	CHECK(!leia_scam_gpu_parse_kind("GPU-only", &k) && k == LEIA_SCAM_GPU_KIND_CPU_GPU);
}

/*
 *
 * Geometry: eye_rect + eye_rotation reproduce the CPU pack.
 *
 */

//! A recognisable sample of lens pixel (x, y) (nonlinear, so a one-pixel shift always shows).
static uint8_t
luma_at(uint32_t x, uint32_t y)
{
	return (uint8_t)(x * 31u + y * 17u + (x * y) % 7u + 3u);
}

static uint8_t
cb_at(uint32_t x, uint32_t y)
{
	return (uint8_t)(x * 11u + y * 29u + (x ^ y) + 1u);
}

static uint8_t
cr_at(uint32_t x, uint32_t y)
{
	return (uint8_t)(x * 5u + y * 43u + 7u);
}

/*!
 * A consumer of a GPU frame, written from the extension's words and not from
 * the packer: crop rect (x, y, w, h) out of a plane, then turn it clockwise by
 * @p rot in 90 degree steps, each step sending pixel (x, y) of a W x H image to
 * (H - 1 - y, x) of an H x W one. @p sample reads the plane at (x, y).
 */
static uint8_t *
consume(uint8_t (*sample)(uint32_t, uint32_t), const uint32_t r[4], uint32_t rot, uint32_t *out_w, uint32_t *out_h)
{
	uint32_t W = r[2], H = r[3];
	uint8_t *img = malloc((size_t)W * H);
	for (uint32_t y = 0; y < H; y++) {
		for (uint32_t x = 0; x < W; x++) {
			img[(size_t)y * W + x] = sample(r[0] + x, r[1] + y);
		}
	}
	for (uint32_t step = 0; step < rot / 90; step++) {
		uint8_t *t = malloc((size_t)W * H);
		const uint32_t nW = H, nH = W;
		for (uint32_t y = 0; y < H; y++) {
			for (uint32_t x = 0; x < W; x++) {
				t[(size_t)x * nW + (H - 1 - y)] = img[(size_t)y * W + x];
			}
		}
		free(img);
		img = t;
		W = nW;
		H = nH;
	}
	*out_w = W;
	*out_h = H;
	return img;
}

static uint32_t g_half_xoff, g_half_yoff;
static uint8_t
cb_half(uint32_t x, uint32_t y)
{
	return cb_at(x + g_half_xoff, y + g_half_yoff);
}
static uint8_t
cr_half(uint32_t x, uint32_t y)
{
	return cr_at(x + g_half_xoff, y + g_half_yoff);
}

//! One geometry: pack an eye of a synthetic NV12 lens image with the CPU packer and compare it with the consumer.
static void
check_geom(uint32_t cap_w, uint32_t cap_h, uint32_t crop_w, uint32_t crop_h, uint32_t rot)
{
	const struct leia_scam_eye_geom g = {cap_w, cap_h, crop_w, crop_h, rot};
	// The lens image: NV12 (uv_pixel 2, v = u + 1), stride = width.
	uint8_t *y = malloc((size_t)cap_w * cap_h);
	uint8_t *uv = malloc((size_t)cap_w * (cap_h / 2));
	for (uint32_t j = 0; j < cap_h; j++) {
		for (uint32_t i = 0; i < cap_w; i++) {
			y[(size_t)j * cap_w + i] = luma_at(i, j);
		}
	}
	for (uint32_t j = 0; j < cap_h / 2; j++) {
		for (uint32_t i = 0; i < cap_w / 2; i++) {
			uv[(size_t)j * cap_w + 2 * i] = cb_at(i, j);
			uv[(size_t)j * cap_w + 2 * i + 1] = cr_at(i, j);
		}
	}
	struct leia_scam_yuv_view v = {y, uv, uv + 1, (int32_t)cap_w, (int32_t)cap_w, 2, (int32_t)cap_w, (int32_t)cap_h};

	// CPU delivery: the right eye at column ew of an SBS NV12 frame.
	uint32_t ew = 0, eh = 0;
	leia_scam_eye_size(&g, &ew, &eh);
	const size_t stride = 2 * (size_t)ew;
	uint8_t *sbs = calloc(stride * eh * 3 / 2, 1);
	leia_scam_pack_eye_geom(&v, sbs, &g, ew, eh, ew);

	// GPU delivery: the rectangle + turn a consumer applies to the lens image.
	uint32_t rect[4] = {0, 0, 0, 0}, turn = 1234;
	leia_scam_gpu_eye_rect(&g, cap_w, cap_h, rect, &turn);
	CHECK(turn == rot);
	CHECK(rect[0] % 2 == 0 && rect[1] % 2 == 0); // chroma-aligned
	CHECK(rect[0] + rect[2] <= cap_w && rect[1] + rect[3] <= cap_h);

	uint32_t cw = 0, chh = 0;
	uint8_t *ly = consume(luma_at, rect, turn, &cw, &chh);
	CHECK(cw == ew && chh == eh);
	int bad = 0;
	for (uint32_t j = 0; j < eh && cw == ew && chh == eh; j++) {
		bad += memcmp(sbs + (size_t)j * stride + ew, ly + (size_t)j * ew, ew) != 0;
	}
	CHECK(bad == 0);
	if (bad != 0) {
		printf("  luma mismatch: cap %ux%u crop %ux%u rot %u, rect %u,%u %ux%u (%d rows)\n", cap_w, cap_h, crop_w,
		       crop_h, rot, rect[0], rect[1], rect[2], rect[3], bad);
	}

	// Chroma: the half-resolution rectangle of the same crop, the same turn.
	g_half_xoff = rect[0] / 2;
	g_half_yoff = rect[1] / 2;
	const uint32_t hr[4] = {0, 0, rect[2] / 2, rect[3] / 2};
	uint32_t uw = 0, uh = 0, vw = 0, vh = 0;
	uint8_t *lu = consume(cb_half, hr, turn, &uw, &uh);
	uint8_t *lv = consume(cr_half, hr, turn, &vw, &vh);
	CHECK(uw == ew / 2 && uh == eh / 2);
	int cbad = 0;
	const uint8_t *suv = sbs + stride * eh;
	for (uint32_t j = 0; j < eh / 2 && uw == ew / 2 && uh == eh / 2; j++) {
		for (uint32_t i = 0; i < ew / 2; i++) {
			const uint8_t *d = suv + (size_t)j * stride + ew + 2 * i;
			cbad += d[0] != lu[(size_t)j * uw + i] || d[1] != lv[(size_t)j * uw + i];
		}
	}
	CHECK(cbad == 0);
	if (cbad != 0) {
		printf("  chroma mismatch: cap %ux%u crop %ux%u rot %u (%d samples)\n", cap_w, cap_h, crop_w, crop_h, rot,
		       cbad);
	}
	free(ly);
	free(lu);
	free(lv);
	free(sbs);
	free(y);
	free(uv);
}

static void
test_geometry(void)
{
	// The rear default: the centre 1280x720 of a 1280x960 capture, upright.
	check_geom(1280, 960, 1280, 720, 0);
	// A centring offset that is odd before rounding: (962 - 720) / 2 = 121 -> 120.
	check_geom(1280, 962, 1280, 720, 0);
	check_geom(1286, 962, 1280, 720, 0); // (1286 - 1280) / 2 = 3 -> 2
	check_geom(1920, 1440, 1440, 1080, 0);
	// Turned lenses: every quarter, even and odd-half offsets.
	for (uint32_t rot = 90; rot <= 270; rot += 90) {
		check_geom(1280, 960, 960, 720, rot);
		check_geom(1286, 962, 960, 720, rot);
		check_geom(640, 480, 480, 360, rot);
		check_geom(646, 486, 640, 480, rot);
	}
	// 180 with a full-width crop and an odd vertical offset.
	check_geom(1280, 962, 1280, 720, 180);
}

/*
 *
 * Ids and the ledger.
 *
 */

static void
test_ids(void)
{
	uint64_t prev = 0;
	for (int i = 0; i < 1000; i++) {
		const uint64_t id = leia_scam_gpu_new_id();
		CHECK(id != 0);
		CHECK(id != prev);
		prev = id;
	}
}

// Opaque handles: the ledger never dereferences them.
#define H(n) ((void *)(uintptr_t)(n))

static void
test_ledger_basic(void)
{
	static struct leia_scam_gpu_ledger l;
	leia_scam_gpu_ledger_init(&l, 2);
	uint64_t s1 = 0;
	CHECK(leia_scam_gpu_ledger_open_set(&l, H(0x10), H(0x11), &s1) && s1 != 0);
	CHECK(leia_scam_gpu_ledger_live_sets(&l) == 1);

	// Buffer ids: stable per buffer within a set, distinct between buffers.
	bool nw = false;
	const uint64_t a = leia_scam_gpu_ledger_buffer_id(&l, s1, H(0xa0), &nw);
	CHECK(a != 0 && nw);
	CHECK(leia_scam_gpu_ledger_buffer_id(&l, s1, H(0xa0), &nw) == a && !nw);
	const uint64_t b = leia_scam_gpu_ledger_buffer_id(&l, s1, H(0xb0), &nw);
	CHECK(b != 0 && b != a && nw);
	CHECK(leia_scam_gpu_ledger_buffer_id(&l, 999999, H(0xa0), &nw) == 0 && !nw); // unknown set

	// Tokens: nonzero, unique; the budget caps frames out.
	void *f1[2] = {H(0x100), H(0x101)}, *f2[2] = {H(0x200), H(0x201)}, *f3[2] = {H(0x300), H(0x301)};
	uint64_t t1 = 0, t2 = 0, t3 = 7;
	CHECK(leia_scam_gpu_ledger_take(&l, s1, f1, &t1) == LEIA_SCAM_GPU_TAKE_OK && t1 != 0);
	CHECK(leia_scam_gpu_ledger_take(&l, s1, f2, &t2) == LEIA_SCAM_GPU_TAKE_OK && t2 != 0 && t2 != t1);
	CHECK(leia_scam_gpu_ledger_take(&l, s1, f3, &t3) == LEIA_SCAM_GPU_TAKE_BUDGET && t3 == 0);
	CHECK(l.taken_total == 2);

	// Release: the frame's own images, once.
	void *img[2] = {NULL, NULL};
	bool dead = true;
	CHECK(leia_scam_gpu_ledger_release(&l, t1, img, &dead) && img[0] == f1[0] && img[1] == f1[1] && !dead);
	CHECK(!leia_scam_gpu_ledger_release(&l, t1, img, &dead)); // twice: refused
	CHECK(!leia_scam_gpu_ledger_release(&l, 0, img, &dead));
	CHECK(!leia_scam_gpu_ledger_release(&l, 0xdeadbeef, img, &dead)); // never taken
	CHECK(l.taken_total == 1);
	// Room again after a release.
	CHECK(leia_scam_gpu_ledger_take(&l, s1, f3, &t3) == LEIA_SCAM_GPU_TAKE_OK && t3 != 0 && t3 != t2);

	// The installed set is never handed back for freeing, frames out or not.
	struct leia_scam_gpu_set out;
	CHECK(leia_scam_gpu_ledger_release(&l, t2, img, &dead) && !dead);
	CHECK(leia_scam_gpu_ledger_release(&l, t3, img, &dead) && !dead);
	CHECK(!leia_scam_gpu_ledger_pop_dead(&l, &out));
	CHECK(leia_scam_gpu_ledger_live_sets(&l) == 1);
}

//! Retire with frames out, then the releases: the set dies on the LAST one.
static void
test_ledger_retire_then_release(void)
{
	static struct leia_scam_gpu_ledger l;
	leia_scam_gpu_ledger_init(&l, 5);
	uint64_t s1 = 0, s2 = 0;
	CHECK(leia_scam_gpu_ledger_open_set(&l, H(0x10), H(0x11), &s1));
	bool nw;
	const uint64_t a1 = leia_scam_gpu_ledger_buffer_id(&l, s1, H(0xa0), &nw);
	void *f1[2] = {H(0x100), H(0x101)}, *f2[2] = {H(0x200), H(0x201)};
	uint64_t t1, t2;
	CHECK(leia_scam_gpu_ledger_take(&l, s1, f1, &t1) == LEIA_SCAM_GPU_TAKE_OK);
	CHECK(leia_scam_gpu_ledger_take(&l, s1, f2, &t2) == LEIA_SCAM_GPU_TAKE_OK);

	// NEW_BUFFER_SET: a new installed set, the old one retired with 2 frames out.
	CHECK(leia_scam_gpu_ledger_open_set(&l, H(0x20), H(0x21), &s2) && s2 != s1 && s2 != 0);
	CHECK(!leia_scam_gpu_ledger_retire_set(&l, s1)); // not dead: frames out
	struct leia_scam_gpu_set out;
	CHECK(!leia_scam_gpu_ledger_pop_dead(&l, &out));
	CHECK(leia_scam_gpu_ledger_live_sets(&l) == 2);

	// A retired set lends nothing more.
	void *f3[2] = {H(0x300), H(0x301)};
	uint64_t t3 = 5;
	CHECK(leia_scam_gpu_ledger_take(&l, s1, f3, &t3) == LEIA_SCAM_GPU_TAKE_RETIRED && t3 == 0);
	// The new set's buffers get new ids, even for a buffer pointer seen before.
	const uint64_t a2 = leia_scam_gpu_ledger_buffer_id(&l, s2, H(0xa0), &nw);
	CHECK(a2 != 0 && a2 != a1 && nw);

	// The budget counts frames of every set: 2 old out + 3 new = 5.
	void *g[3][2] = {{H(0x400), H(0x401)}, {H(0x500), H(0x501)}, {H(0x600), H(0x601)}};
	uint64_t u[3];
	for (int i = 0; i < 3; i++) {
		CHECK(leia_scam_gpu_ledger_take(&l, s2, g[i], &u[i]) == LEIA_SCAM_GPU_TAKE_OK);
	}
	void *f4[2] = {H(0x700), H(0x701)};
	uint64_t t4;
	CHECK(leia_scam_gpu_ledger_take(&l, s2, f4, &t4) == LEIA_SCAM_GPU_TAKE_BUDGET);

	void *img[2];
	bool dead = true;
	CHECK(leia_scam_gpu_ledger_release(&l, t2, img, &dead) && !dead && img[0] == f2[0]);
	CHECK(!leia_scam_gpu_ledger_pop_dead(&l, &out)); // one frame still out
	CHECK(leia_scam_gpu_ledger_release(&l, t1, img, &dead) && dead && img[0] == f1[0] && img[1] == f1[1]);
	CHECK(leia_scam_gpu_ledger_pop_dead(&l, &out));
	CHECK(out.id == s1 && out.reader[0] == H(0x10) && out.reader[1] == H(0x11));
	CHECK(out.n_bufs == 1 && out.buf[0] == H(0xa0)); // the buffer references to drop
	CHECK(!leia_scam_gpu_ledger_pop_dead(&l, &out)); // popped once
	CHECK(leia_scam_gpu_ledger_live_sets(&l) == 1);
	// The new set is untouched.
	CHECK(leia_scam_gpu_ledger_release(&l, u[0], img, &dead) && !dead);
	CHECK(!leia_scam_gpu_ledger_pop_dead(&l, &out));
}

//! Releases first, then the retire: dead at once.
static void
test_ledger_release_then_retire(void)
{
	static struct leia_scam_gpu_ledger l;
	leia_scam_gpu_ledger_init(&l, 3);
	uint64_t s1;
	CHECK(leia_scam_gpu_ledger_open_set(&l, H(0x10), H(0x11), &s1));
	void *f1[2] = {H(0x100), H(0x101)};
	uint64_t t1;
	CHECK(leia_scam_gpu_ledger_take(&l, s1, f1, &t1) == LEIA_SCAM_GPU_TAKE_OK);
	void *img[2];
	bool dead = true;
	CHECK(leia_scam_gpu_ledger_release(&l, t1, img, &dead) && !dead);
	struct leia_scam_gpu_set out;
	CHECK(!leia_scam_gpu_ledger_pop_dead(&l, &out)); // still installed
	CHECK(leia_scam_gpu_ledger_retire_set(&l, s1));   // dead now
	CHECK(leia_scam_gpu_ledger_pop_dead(&l, &out) && out.id == s1);
	CHECK(!leia_scam_gpu_ledger_retire_set(&l, s1)); // gone
	CHECK(leia_scam_gpu_ledger_live_sets(&l) == 0);
}

//! Close with frames the runtime never gave back: pop them, then the set dies.
static void
test_ledger_forced_close(void)
{
	static struct leia_scam_gpu_ledger l;
	leia_scam_gpu_ledger_init(&l, 4);
	uint64_t s1;
	CHECK(leia_scam_gpu_ledger_open_set(&l, H(0x10), H(0x11), &s1));
	void *f[2][2] = {{H(0x100), H(0x101)}, {H(0x200), H(0x201)}};
	uint64_t t[2];
	for (int i = 0; i < 2; i++) {
		CHECK(leia_scam_gpu_ledger_take(&l, s1, f[i], &t[i]) == LEIA_SCAM_GPU_TAKE_OK);
	}
	CHECK(!leia_scam_gpu_ledger_retire_set(&l, s1));
	struct leia_scam_gpu_set out;
	void *img[2];
	int n = 0;
	while (n < 8 && leia_scam_gpu_ledger_pop_frame(&l, img)) { // bounded: a ledger that never empties fails, not hangs
		CHECK(img[0] != NULL && img[1] != NULL);
		n++;
	}
	CHECK(n == 2);
	CHECK(l.taken_total == 0);
	CHECK(leia_scam_gpu_ledger_pop_dead(&l, &out) && out.id == s1);
	// A late release of a popped frame is refused, not a use-after-free.
	bool dead;
	CHECK(!leia_scam_gpu_ledger_release(&l, t[0], img, &dead));
}

//! The tables have fixed room: full = refused, never overrun.
static void
test_ledger_capacity(void)
{
	static struct leia_scam_gpu_ledger l;
	leia_scam_gpu_ledger_init(&l, 1000);
	uint64_t ids[LEIA_SCAM_GPU_MAX_SETS + 1];
	for (int i = 0; i < LEIA_SCAM_GPU_MAX_SETS; i++) {
		CHECK(leia_scam_gpu_ledger_open_set(&l, H(0x10 + i), H(0x80 + i), &ids[i]));
	}
	CHECK(!leia_scam_gpu_ledger_open_set(&l, H(1), H(2), &ids[LEIA_SCAM_GPU_MAX_SETS]));
	CHECK(ids[LEIA_SCAM_GPU_MAX_SETS] == 0);
	bool nw;
	for (int i = 0; i < LEIA_SCAM_GPU_MAX_BUFS; i++) {
		CHECK(leia_scam_gpu_ledger_buffer_id(&l, ids[0], H(0x1000 + i), &nw) != 0);
	}
	CHECK(leia_scam_gpu_ledger_buffer_id(&l, ids[0], H(0x9999), &nw) == 0 && !nw);
	uint64_t tok;
	void *f[2] = {H(0x100), H(0x101)};
	for (int i = 0; i < LEIA_SCAM_GPU_MAX_FRAMES; i++) {
		CHECK(leia_scam_gpu_ledger_take(&l, ids[1], f, &tok) == LEIA_SCAM_GPU_TAKE_OK);
	}
	CHECK(leia_scam_gpu_ledger_take(&l, ids[1], f, &tok) == LEIA_SCAM_GPU_TAKE_FULL && tok == 0);
	CHECK(l.taken_total == LEIA_SCAM_GPU_MAX_FRAMES);
}

int
main(void)
{
	test_budget();
	test_kind();
	test_geometry();
	test_ids();
	test_ledger_basic();
	test_ledger_retire_then_release();
	test_ledger_release_then_retire();
	test_ledger_forced_close();
	test_ledger_capacity();
	if (g_fail != 0) {
		printf("test_stereo_camera_android_gpu: %d failure(s)\n", g_fail);
		return 1;
	}
	printf("test_stereo_camera_android_gpu: all passed\n");
	return 0;
}
