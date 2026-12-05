// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Band shift by a coarse-to-fine SAD search.
 * @ingroup drv_leia_android
 */

#include "leia_scam_eye_shift.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

//! The coarse search's half-ranges at most (level 2 pixels; 128 x 64 band pixels).
#define LEIA_SCAM_SHIFT_MAX_R2X 32
#define LEIA_SCAM_SHIFT_MAX_R2Y 16

bool
leia_scam_band_geometry(int img_w, int img_h, int want_h, int *out_x0, int *out_y0, int *out_w, int *out_h)
{
	if (img_w < 64 || img_h < 32 || want_h < 16) {
		return false;
	}
	int w = img_w / 2;
	if (w > (int)LEIA_SCAM_BAND_MAX_W) {
		w = (int)LEIA_SCAM_BAND_MAX_W;
	}
	int h = want_h;
	if (h > img_h / 2) {
		h = img_h / 2;
	}
	if (h > (int)LEIA_SCAM_BAND_MAX_H) {
		h = (int)LEIA_SCAM_BAND_MAX_H;
	}
	w &= ~3; // a multiple of 4: the coarse levels halve it twice
	h &= ~3;
	*out_w = w;
	*out_h = h;
	*out_x0 = (img_w - 2 * w) / 2;
	*out_y0 = (img_h - 2 * h) / 2;
	return true;
}

void
leia_scam_band_extract(const uint8_t *y, int stride, int x0, int y0, int out_w, int out_h, uint8_t *out)
{
	for (int j = 0; j < out_h; j++) {
		const uint8_t *r0 = y + (size_t)(y0 + 2 * j) * (size_t)stride + x0;
		const uint8_t *r1 = r0 + stride;
		uint8_t *o = out + (size_t)j * (size_t)out_w;
		for (int i = 0; i < out_w; i++) {
			o[i] = (uint8_t)((r0[2 * i] + r0[2 * i + 1] + r1[2 * i] + r1[2 * i + 1] + 2) >> 2);
		}
	}
}

void
leia_scam_shift_cfg_default(struct leia_scam_shift_cfg *cfg)
{
	cfg->range_x = 64;
	cfg->range_y = 32;
	cfg->min_texture = 1.0;
	cfg->min_distinct = 0.08;
}

uint32_t
leia_scam_shift_scratch_size(int w, int h)
{
	// Two images at levels 1 and 2.
	return (uint32_t)(2 * ((w / 2) * (h / 2) + (w / 4) * (h / 4)));
}

static void
halve(const uint8_t *in, int w, int h, uint8_t *out)
{
	const int ow = w / 2, oh = h / 2;
	for (int j = 0; j < oh; j++) {
		const uint8_t *r0 = in + (size_t)(2 * j) * (size_t)w;
		const uint8_t *r1 = r0 + w;
		uint8_t *o = out + (size_t)j * (size_t)ow;
		for (int i = 0; i < ow; i++) {
			o[i] = (uint8_t)((r0[2 * i] + r0[2 * i + 1] + r1[2 * i] + r1[2 * i + 1] + 2) >> 2);
		}
	}
}

static int
mean_of(const uint8_t *p, int w, int h)
{
	uint64_t s = 0;
	for (int i = 0; i < w * h; i++) {
		s += p[i];
	}
	return (int)((s + (uint64_t)(w * h) / 2) / (uint64_t)(w * h));
}

/*!
 * Mean |a(x, y) - (b(x + dx, y + dy) - dm)| over a's columns [mx, w - mx) and
 * rows [my, h - my). The caller keeps |dx| <= mx and |dy| <= my.
 */
static double
cost_at(const uint8_t *a, const uint8_t *b, int w, int h, int mx, int my, int dx, int dy, int dm)
{
	uint32_t s = 0;
	const int x1 = w - mx;
	for (int y = my; y < h - my; y++) {
		const uint8_t *ra = a + (size_t)y * (size_t)w;
		const uint8_t *rb = b + (size_t)(y + dy) * (size_t)w + dx;
		for (int x = mx; x < x1; x++) {
			const int d = (int)ra[x] - (int)rb[x] + dm; // b's mean brought to a's
			s += (uint32_t)(d < 0 ? -d : d);
		}
	}
	const int n = (x1 - mx) * (h - 2 * my);
	return n > 0 ? (double)s / (double)n : 1e9;
}

//! Sub-pixel offset of the minimum of a parabola through (-1, cm), (0, c0), (1, cp), within +-0.5.
static double
parabola(double cm, double c0, double cp)
{
	const double den = cm - 2.0 * c0 + cp;
	if (den <= 0.0) {
		return 0.0;
	}
	double o = 0.5 * (cm - cp) / den;
	return o > 0.5 ? 0.5 : (o < -0.5 ? -0.5 : o);
}

static double
texture_of(const uint8_t *p, int w, int h)
{
	uint64_t s = 0;
	for (int y = 0; y + 1 < h; y++) {
		const uint8_t *r = p + (size_t)y * (size_t)w;
		for (int x = 0; x + 1 < w; x++) {
			s += (uint64_t)abs((int)r[x + 1] - (int)r[x]) + (uint64_t)abs((int)r[x + w] - (int)r[x]);
		}
	}
	return (double)s / (double)(2 * (w - 1) * (h - 1));
}

/*!
 * Best integer shift around (cx, cy) +-(rx, ry) at one level; the margins are
 * the level's whole search range so every candidate compares the same pixels.
 */
static void
search(const uint8_t *a,
       const uint8_t *b,
       int w,
       int h,
       int mx,
       int my,
       int cx,
       int cy,
       int rx,
       int ry,
       int dm,
       int *out_dx,
       int *out_dy,
       double *out_cost)
{
	double best = 1e18;
	int bx = cx, by = cy;
	for (int dy = cy - ry; dy <= cy + ry; dy++) {
		if (dy < -my || dy > my) {
			continue;
		}
		for (int dx = cx - rx; dx <= cx + rx; dx++) {
			if (dx < -mx || dx > mx) {
				continue;
			}
			const double c = cost_at(a, b, w, h, mx, my, dx, dy, dm);
			if (c < best) {
				best = c;
				bx = dx;
				by = dy;
			}
		}
	}
	*out_dx = bx;
	*out_dy = by;
	*out_cost = best;
}

void
leia_scam_shift(const uint8_t *a,
                const uint8_t *b,
                int w,
                int h,
                const struct leia_scam_shift_cfg *cfg,
                uint8_t *scratch,
                struct leia_scam_shift_result *out)
{
	memset(out, 0, sizeof(*out));
	if (w < 32 || h < 16 || (w & 3) != 0 || (h & 3) != 0) {
		return;
	}
	// Search ranges per level (level 2 = 4x smaller); keep a compare region.
	int rx2 = (cfg->range_x + 3) / 4, ry2 = (cfg->range_y + 3) / 4;
	const int w1 = w / 2, h1 = h / 2, w2 = w / 4, h2 = h / 4;
	if (rx2 > (w2 - 8) / 2) {
		rx2 = (w2 - 8) / 2;
	}
	if (ry2 > (h2 - 4) / 2) {
		ry2 = (h2 - 4) / 2;
	}
	if (rx2 > LEIA_SCAM_SHIFT_MAX_R2X) {
		rx2 = LEIA_SCAM_SHIFT_MAX_R2X;
	}
	if (ry2 > LEIA_SCAM_SHIFT_MAX_R2Y) {
		ry2 = LEIA_SCAM_SHIFT_MAX_R2Y;
	}
	if (rx2 < 1 || ry2 < 0) {
		return;
	}
	uint8_t *a1 = scratch;
	uint8_t *b1 = a1 + w1 * h1;
	uint8_t *a2 = b1 + w1 * h1;
	uint8_t *b2 = a2 + w2 * h2;
	halve(a, w, h, a1);
	halve(b, w, h, b1);
	halve(a1, w1, h1, a2);
	halve(b1, w1, h1, b2);
	const int dm = mean_of(b, w, h) - mean_of(a, w, h);

	out->texture = 0.5 * (texture_of(a1, w1, h1) + texture_of(b1, w1, h1)); // at level 1
	// Level 2: the whole range; remember every cost for the distinctness.
	const int nx = 2 * rx2 + 1;
	double costs[(2 * LEIA_SCAM_SHIFT_MAX_R2X + 1) * (2 * LEIA_SCAM_SHIFT_MAX_R2Y + 1)];
	double best = 1e18;
	int bx = 0, by = 0;
	for (int dy = -ry2; dy <= ry2; dy++) {
		for (int dx = -rx2; dx <= rx2; dx++) {
			const double c = cost_at(a2, b2, w2, h2, rx2, ry2, dx, dy, dm);
			costs[(dy + ry2) * nx + (dx + rx2)] = c;
			if (c < best) {
				best = c;
				bx = dx;
				by = dy;
			}
		}
	}
	double second = 1e18;
	for (int dy = -ry2; dy <= ry2; dy++) {
		for (int dx = -rx2; dx <= rx2; dx++) {
			if (abs(dx - bx) <= 2 && abs(dy - by) <= 2) {
				continue;
			}
			const double c = costs[(dy + ry2) * nx + (dx + rx2)];
			if (c < second) {
				second = c;
			}
		}
	}
	out->distinct = second < 1e17 && second > 0.0 ? 1.0 - best / second : 0.0;
	out->at_edge = abs(bx) == rx2 || (ry2 > 0 && abs(by) == ry2);

	// Level 1, then level 0: +-2 around the doubled coarse answer.
	int b1x, b1y, b0x, b0y;
	double c1, c0;
	search(a1, b1, w1, h1, 2 * rx2 + 2, 2 * ry2 + 2, 2 * bx, 2 * by, 2, 2, dm, &b1x, &b1y, &c1);
	const int mx0 = 4 * rx2 + 6, my0 = 4 * ry2 + 6;
	if (w - 2 * mx0 < 16 || h - 2 * my0 < 4) {
		// The band is too small for the full-resolution margins: stop at level 1.
		out->dx = 2.0 * b1x;
		out->dy = 2.0 * b1y;
		out->cost = c1;
	} else {
		search(a, b, w, h, mx0, my0, 2 * b1x, 2 * b1y, 2, 2, dm, &b0x, &b0y, &c0);
		const double cxm = cost_at(a, b, w, h, mx0, my0, b0x - 1, b0y, dm);
		const double cxp = cost_at(a, b, w, h, mx0, my0, b0x + 1, b0y, dm);
		const double cym = cost_at(a, b, w, h, mx0, my0, b0x, b0y - 1, dm);
		const double cyp = cost_at(a, b, w, h, mx0, my0, b0x, b0y + 1, dm);
		out->dx = b0x + parabola(cxm, c0, cxp);
		out->dy = b0y + parabola(cym, c0, cyp);
		out->cost = c0;
	}
	const double tex = out->texture / (cfg->min_texture > 0 ? cfg->min_texture : 1.0);
	const double dis = out->distinct / (cfg->min_distinct > 0 ? cfg->min_distinct : 1.0);
	out->ok = !out->at_edge && out->texture >= cfg->min_texture && out->distinct >= cfg->min_distinct;
	if (out->ok) {
		// Saturates at 4x either threshold.
		const double ct = tex >= 4.0 ? 1.0 : tex / 4.0;
		const double cd = dis >= 4.0 ? 1.0 : dis / 4.0;
		out->confidence = ct < cd ? ct : cd;
	}
}
