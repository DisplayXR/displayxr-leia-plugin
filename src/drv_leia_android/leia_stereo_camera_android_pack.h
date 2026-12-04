// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Android stereo camera: one lens image's eye into the side-by-side
 *         NV12 frame CPU delivery publishes (crop, then turn). Header-only C,
 *         so the source (leia_stereo_camera_android.cpp) and the host test of
 *         the GPU frames' geometry (tests/test_stereo_camera_android_gpu.c)
 *         run the same code: a GPU frame's eye_rect + eye_rotation must
 *         reproduce exactly what this packs.
 * @ingroup drv_leia_android
 */

#pragma once

#include "leia_stereo_camera_android_modes.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Plane access for one YUV_420_888 image.
struct leia_scam_yuv_view
{
	const uint8_t *y, *u, *v;
	int32_t y_stride, uv_stride, uv_pixel;
	int32_t w, h;
};

/*!
 * One eye into the SBS NV12 buffer at column @p x0 (stride = 2*W): the centre
 * W x H crop of the captured image (crop offsets even, so chroma stays aligned).
 */
static inline void
leia_scam_pack_eye(const struct leia_scam_yuv_view *v, uint8_t *dst, uint32_t W, uint32_t H, uint32_t x0)
{
	const uint32_t stride = 2 * W;
	const uint32_t w = (uint32_t)v->w < W ? (uint32_t)v->w : W, h = (uint32_t)v->h < H ? (uint32_t)v->h : H;
	const uint32_t cx = (((uint32_t)v->w - w) / 2) & ~1u, cy = (((uint32_t)v->h - h) / 2) & ~1u;
	for (uint32_t y = 0; y < h; y++) {
		memcpy(dst + (size_t)y * stride + x0, v->y + (size_t)(y + cy) * v->y_stride + cx, w);
	}
	uint8_t *uv = dst + (size_t)stride * H;
	const int nv12 = v->uv_pixel == 2 && v->v == v->u + 1;
	const int nv21 = v->uv_pixel == 2 && v->u == v->v + 1;
	const int32_t ps = v->uv_pixel > 0 ? v->uv_pixel : 1;
	for (uint32_t y = 0; y < h / 2; y++) {
		uint8_t *d = uv + (size_t)y * stride + x0;
		const uint8_t *u = v->u + (size_t)(y + cy / 2) * v->uv_stride + (size_t)(cx / 2) * ps;
		const uint8_t *vv = v->v + (size_t)(y + cy / 2) * v->uv_stride + (size_t)(cx / 2) * ps;
		if (nv12) {
			memcpy(d, u, w);
		} else if (nv21) {
			for (uint32_t x = 0; x < w / 2; x++) {
				d[2 * x] = vv[2 * x + 1];
				d[2 * x + 1] = vv[2 * x];
			}
		} else {
			for (uint32_t x = 0; x < w / 2; x++) {
				d[2 * x] = u[(size_t)x * ps];
				d[2 * x + 1] = vv[(size_t)x * ps];
			}
		}
	}
}

//! Source crop pixel (*x, *y) of published pixel (X, Y) of a W x H crop turned clockwise by @p rot (90, 180, 270).
static inline void
leia_scam_turned_src(uint32_t rot, uint32_t X, uint32_t Y, uint32_t W, uint32_t H, uint32_t *x, uint32_t *y)
{
	if (rot == 90) {
		*x = Y;
		*y = H - 1 - X;
	} else if (rot == 270) {
		*x = W - 1 - Y;
		*y = X;
	} else {
		*x = W - 1 - X;
		*y = H - 1 - Y;
	}
}

/*!
 * One eye into the SBS NV12 buffer at column @p x0 (stride = 2 * @p ew), turned
 * clockwise by @p rot (90, 180 or 270): the centre @p cw x @p ch crop of the
 * capture (even offsets), published as @p ew x @p eh (= ch x cw for 90 / 270).
 * Tiled 32 x 32 so the transposed reads stay in cache. Matches
 * leia_scam_stream_calib_from_factory's step 3: one 90 deg clockwise step
 * takes crop pixel (x, y) to (ch - 1 - y, x).
 */
static inline void
leia_scam_pack_eye_turned(const struct leia_scam_yuv_view *v,
                          uint8_t *dst,
                          uint32_t cw,
                          uint32_t ch,
                          uint32_t rot,
                          uint32_t ew,
                          uint32_t eh,
                          uint32_t x0)
{
	if ((uint32_t)v->w < cw || (uint32_t)v->h < ch) {
		return; // the capture is smaller than the crop: never configured that way
	}
	const uint32_t stride = 2 * ew;
	const uint32_t ox = (((uint32_t)v->w - cw) / 2) & ~1u, oy = (((uint32_t)v->h - ch) / 2) & ~1u;
	const uint32_t T = 32;
	for (uint32_t ty = 0; ty < eh; ty += T) {
		for (uint32_t tx = 0; tx < ew; tx += T) {
			const uint32_t ye = ty + T < eh ? ty + T : eh, xe = tx + T < ew ? tx + T : ew;
			for (uint32_t Y = ty; Y < ye; Y++) {
				uint8_t *d = dst + (size_t)Y * stride + x0;
				for (uint32_t X = tx; X < xe; X++) {
					uint32_t x, y;
					leia_scam_turned_src(rot, X, Y, cw, ch, &x, &y);
					d[X] = v->y[(size_t)(y + oy) * v->y_stride + x + ox];
				}
			}
		}
	}
	uint8_t *uv = dst + (size_t)stride * eh;
	const int32_t ps = v->uv_pixel > 0 ? v->uv_pixel : 1;
	const uint32_t cw2 = cw / 2, ch2 = ch / 2, ew2 = ew / 2, eh2 = eh / 2;
	for (uint32_t ty = 0; ty < eh2; ty += T) {
		for (uint32_t tx = 0; tx < ew2; tx += T) {
			const uint32_t ye = ty + T < eh2 ? ty + T : eh2, xe = tx + T < ew2 ? tx + T : ew2;
			for (uint32_t Y = ty; Y < ye; Y++) {
				uint8_t *d = uv + (size_t)Y * stride + x0;
				for (uint32_t X = tx; X < xe; X++) {
					uint32_t x, y;
					leia_scam_turned_src(rot, X, Y, cw2, ch2, &x, &y);
					const size_t o = (size_t)(y + oy / 2) * v->uv_stride + (size_t)(x + ox / 2) * ps;
					d[2 * X] = v->u[o];
					d[2 * X + 1] = v->v[o];
				}
			}
		}
	}
}

//! One eye of @p g's geometry (crop, then turn) into an SBS NV12 buffer of eye width @p ew at column @p x0.
static inline void
leia_scam_pack_eye_geom(const struct leia_scam_yuv_view *v,
                        uint8_t *dst,
                        const struct leia_scam_eye_geom *g,
                        uint32_t ew,
                        uint32_t eh,
                        uint32_t x0)
{
	if (g->rot == 0) {
		leia_scam_pack_eye(v, dst, ew, eh, x0);
	} else {
		leia_scam_pack_eye_turned(v, dst, g->crop_w, g->crop_h, g->rot, ew, eh, x0);
	}
}

#ifdef __cplusplus
}
#endif
