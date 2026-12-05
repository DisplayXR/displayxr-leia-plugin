// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The image shift between the two eyes of a pair (or two frames of one eye), on a small band.
 *
 * Input: one centre band of each image's Y plane, downscaled 2x by a 2x2 box
 * (leia_scam_band_extract, a few hundred microseconds per eye on the reader
 * thread; the search itself runs on the gap worker). The shift is found by a
 * sum-of-absolute-differences search, coarse to fine over three levels (the
 * band, 2x and 4x smaller), each band's mean removed first (the two lenses
 * expose and gain separately), then refined to sub-pixel by a parabola
 * through the cost at the best integer shift and its two neighbours, on each
 * axis.
 *
 * The convention is that of a phase correlation "b(x) ~= a(x - shift)": a
 * positive dx means the content of @p b sits dx band pixels to the right of
 * where it sits in @p a.
 *
 * Confidence: the search reports how distinct its minimum is (the best cost
 * against the best cost outside a small neighbourhood of it at the coarse
 * level) and how much texture the bands carry (mean absolute horizontal and
 * vertical gradient). A flat band, a repeated pattern or a minimum at the
 * edge of the search range is not a measurement (ok = false).
 *
 * No Android, vendor SDK or runtime dependency: host-tested
 * (tests/test_scam_eye_shift.c, Linux CI).
 *
 * @ingroup drv_leia_android
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Band size limits (band pixels, i.e. after the 2x downscale).
#define LEIA_SCAM_BAND_MAX_W 960u
#define LEIA_SCAM_BAND_MAX_H 192u

/*!
 * The band of a capture of @p img_w x @p img_h: @p out_w x @p out_h band
 * pixels covering capture columns [x0, x0 + 2 out_w) and rows [y0, y0 + 2 out_h),
 * centred. Picks out_w = min(img_w / 2, LEIA_SCAM_BAND_MAX_W) and
 * out_h = min(@p want_h, img_h / 2, LEIA_SCAM_BAND_MAX_H). False when the
 * capture is too small for a useful band.
 */
bool
leia_scam_band_geometry(
    int img_w, int img_h, int want_h, int *out_x0, int *out_y0, int *out_w, int *out_h);

/*!
 * Copy the band: each band pixel the mean of a 2x2 block of the Y plane
 * (@p y, row stride @p stride) at capture (x0 + 2 i, y0 + 2 j).
 */
void
leia_scam_band_extract(const uint8_t *y, int stride, int x0, int y0, int out_w, int out_h, uint8_t *out);

struct leia_scam_shift_cfg
{
	int range_x, range_y; //!< search half-ranges, band pixels (rounded up to a multiple of 4; at most 128 x 64)
	double min_texture;   //!< mean |gradient| below this (grey levels): no measurement
	double min_distinct;  //!< 1 - best / second-best coarse cost below this: no measurement
};

//! Defaults: +-64 x +-32 band px, texture 1.0, distinctness 0.08.
void
leia_scam_shift_cfg_default(struct leia_scam_shift_cfg *cfg);

struct leia_scam_shift_result
{
	bool ok;
	double dx, dy;      //!< b relative to a, band pixels (sub-pixel)
	double cost;        //!< mean absolute difference at the minimum (grey levels)
	double distinct;    //!< 1 - best / second-best coarse cost, 0..1
	double texture;     //!< mean |gradient| of the two bands
	double confidence;  //!< 0..1: distinct and textured; 0 when !ok
	bool at_edge;       //!< the minimum lay on the edge of the search range
};

/*!
 * Shift of band @p b against band @p a (both @p w x @p h, tightly packed).
 * @p scratch must hold leia_scam_shift_scratch_size(w, h) bytes.
 */
void
leia_scam_shift(const uint8_t *a,
                const uint8_t *b,
                int w,
                int h,
                const struct leia_scam_shift_cfg *cfg,
                uint8_t *scratch,
                struct leia_scam_shift_result *out);

//! Scratch bytes leia_scam_shift needs for a @p w x @p h band.
uint32_t
leia_scam_shift_scratch_size(int w, int h);

#ifdef __cplusplus
}
#endif
