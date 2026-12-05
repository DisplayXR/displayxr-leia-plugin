// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Host unit test: the band shift (leia_scam_eye_shift.h) on synthetic
 *         textured bands: integer and sub-pixel shifts on both axes, a
 *         brightness offset between the two lenses, noise, a flat band and a
 *         repeated pattern (no measurement), the band extraction's geometry.
 *         Mutation checks: swapped inputs must read the opposite sign.
 */

#include "leia_scam_eye_shift.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int g_fail = 0;

#define CHECK(cond)                                                                                                    \
	do {                                                                                                           \
		if (!(cond)) {                                                                                         \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                 \
			g_fail++;                                                                                      \
		}                                                                                                      \
	} while (0)

static uint32_t g_rng = 99u;
static double
rnd(void)
{
	g_rng = g_rng * 1664525u + 1013904223u;
	return (double)(g_rng >> 8) / (double)(1u << 24);
}

#define SW 1024
#define SH 384
//! A smooth random scene (sum of blobs and edges), sampled continuously.
static float g_scene[SH][SW];

static void
make_scene(void)
{
	for (int y = 0; y < SH; y++) {
		for (int x = 0; x < SW; x++) {
			g_scene[y][x] = 110.0f;
		}
	}
	for (int k = 0; k < 400; k++) {
		const double cx = rnd() * SW, cy = rnd() * SH, r = 3.0 + rnd() * 14.0, a = (rnd() - 0.5) * 120.0;
		for (int y = (int)(cy - 3 * r); y <= (int)(cy + 3 * r); y++) {
			for (int x = (int)(cx - 3 * r); x <= (int)(cx + 3 * r); x++) {
				if (x < 0 || y < 0 || x >= SW || y >= SH) {
					continue;
				}
				const double d2 = ((x - cx) * (x - cx) + (y - cy) * (y - cy)) / (r * r);
				g_scene[y][x] += (float)(a * exp(-d2));
			}
		}
	}
}

//! Bilinear sample of the scene at (x, y).
static double
scene_at(double x, double y)
{
	const int x0 = (int)floor(x), y0 = (int)floor(y);
	const double fx = x - x0, fy = y - y0;
	if (x0 < 0 || y0 < 0 || x0 + 1 >= SW || y0 + 1 >= SH) {
		return 110.0;
	}
	return (1 - fy) * ((1 - fx) * g_scene[y0][x0] + fx * g_scene[y0][x0 + 1]) +
	       fy * ((1 - fx) * g_scene[y0 + 1][x0] + fx * g_scene[y0 + 1][x0 + 1]);
}

#define BW 320
#define BH 96

/*!
 * A band whose content is the scene moved by (sx, sy): band(x, y) =
 * scene(x - sx + ox, y - sy + oy), so b against a reads (sx, sy).
 */
static void
make_band(uint8_t *out, double sx, double sy, double gain_off, double noise)
{
	const double ox = (SW - BW) / 2.0, oy = (SH - BH) / 2.0;
	for (int y = 0; y < BH; y++) {
		for (int x = 0; x < BW; x++) {
			double v = scene_at(x - sx + ox, y - sy + oy) + gain_off + noise * (rnd() - 0.5) * 2.0;
			out[y * BW + x] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : lround(v));
		}
	}
}

static uint8_t g_a[BW * BH], g_b[BW * BH];
static uint8_t g_scratch[1 << 16];

static void
test_shifts(void)
{
	struct leia_scam_shift_cfg cfg;
	leia_scam_shift_cfg_default(&cfg);
	CHECK(leia_scam_shift_scratch_size(BW, BH) <= sizeof(g_scratch));
	const double cases[][2] = {{0, 0},     {3, 0},     {-7, 2},    {12.5, -1.25}, {-20.3, 6.7},
	                           {31.0, -9}, {0.25, 0},  {-0.6, 0.4}, {44.75, 12.2}, {-55.1, -15.4}};
	double worst = 0;
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		make_band(g_a, 0, 0, 0, 0);
		make_band(g_b, cases[i][0], cases[i][1], 0, 0);
		struct leia_scam_shift_result r;
		leia_scam_shift(g_a, g_b, BW, BH, &cfg, g_scratch, &r);
		const double ex = fabs(r.dx - cases[i][0]), ey = fabs(r.dy - cases[i][1]);
		worst = fmax(worst, fmax(ex, ey));
		CHECK(r.ok);
		// One three-point fit per axis on a sharp L1 minimum is biased by the
		// local asymmetry of the scene (up to ~0.25 px here, random in sign);
		// the estimator averages many shifts (test_mean_bias).
		CHECK(ex < 0.3);
		CHECK(ey < 0.3);
		// Mutation: the eyes swapped read the opposite shift; a check of the
		// sign must notice it (the forward answer would fail it).
		struct leia_scam_shift_result s;
		leia_scam_shift(g_b, g_a, BW, BH, &cfg, g_scratch, &s);
		CHECK(fabs(s.dx + cases[i][0]) < 0.5); // (a 96-row band at +-32 rows compares only 20 rows at full size)
		if (fabs(cases[i][0]) > 1.0) {
			CHECK(fabs(s.dx - cases[i][0]) > 1.0);
		}
	}
	printf("  noiseless shifts: worst error %.3f px\n", worst);
}

/*!
 * Many random sub-pixel shifts along x (the estimator's axis on a turned
 * pair): the per-shift fit error averages out (no systematic bias), and the
 * shift scales 1:1 (a regression slope of 1 against the truth).
 */
static void
test_mean_bias(void)
{
	struct leia_scam_shift_cfg cfg;
	leia_scam_shift_cfg_default(&cfg);
	double se = 0, sxx = 0, sxy = 0, sum_e = 0;
	const int n = 60;
	make_band(g_a, 0, 0, 0, 2.0);
	for (int k = 0; k < n; k++) {
		const double sx = (rnd() - 0.5) * 60.0;
		make_band(g_b, sx, 1.0, 6.0, 2.0);
		struct leia_scam_shift_result r;
		leia_scam_shift(g_a, g_b, BW, BH, &cfg, g_scratch, &r);
		CHECK(r.ok);
		sum_e += r.dx - sx;
		se += (r.dx - sx) * (r.dx - sx);
		sxx += sx * sx;
		sxy += sx * r.dx;
	}
	const double bias = sum_e / n, slope = sxy / sxx;
	printf("  %d random x shifts: mean error %+.3f px, rms %.3f px, slope %.4f\n", n, bias, sqrt(se / n), slope);
	CHECK(fabs(bias) < 0.05);
	CHECK(fabs(slope - 1.0) < 0.005);
}

static void
test_offset_and_noise(void)
{
	struct leia_scam_shift_cfg cfg;
	leia_scam_shift_cfg_default(&cfg);
	// The two lenses expose differently: +18 grey levels and noise of +-4.
	double se = 0;
	int n = 0;
	for (int k = 0; k < 20; k++) {
		const double sx = (rnd() - 0.5) * 80.0, sy = (rnd() - 0.5) * 40.0;
		make_band(g_a, 0, 0, 0, 4.0);
		make_band(g_b, sx, sy, 18.0, 4.0);
		struct leia_scam_shift_result r;
		leia_scam_shift(g_a, g_b, BW, BH, &cfg, g_scratch, &r);
		CHECK(r.ok);
		se += (r.dx - sx) * (r.dx - sx);
		n++;
		CHECK(fabs(r.dx - sx) < 0.3);
		CHECK(fabs(r.dy - sy) < 0.3);
	}
	printf("  offset + noise: rms dx error %.3f px over %d\n", sqrt(se / n), n);
}

static void
test_no_measurement(void)
{
	struct leia_scam_shift_cfg cfg;
	leia_scam_shift_cfg_default(&cfg);
	struct leia_scam_shift_result r;
	// A flat band with sensor noise only: no texture, no measurement.
	for (int i = 0; i < BW * BH; i++) {
		g_a[i] = (uint8_t)(100 + (int)(rnd() * 2.0));
		g_b[i] = (uint8_t)(100 + (int)(rnd() * 2.0));
	}
	leia_scam_shift(g_a, g_b, BW, BH, &cfg, g_scratch, &r);
	CHECK(!r.ok);
	CHECK(r.confidence == 0.0);
	// Vertical stripes with an 8 px period: every 8 px is as good, not distinct.
	for (int y = 0; y < BH; y++) {
		for (int x = 0; x < BW; x++) {
			g_a[y * BW + x] = (uint8_t)(128 + 60 * sin(2 * M_PI * x / 8.0));
			g_b[y * BW + x] = (uint8_t)(128 + 60 * sin(2 * M_PI * (x - 3) / 8.0));
		}
	}
	leia_scam_shift(g_a, g_b, BW, BH, &cfg, g_scratch, &r);
	CHECK(!r.ok);
	// Beyond the search range: the minimum sits on the edge, no measurement.
	make_band(g_a, 0, 0, 0, 0);
	make_band(g_b, 0, 0, 0, 0);
	cfg.range_x = 16;
	make_band(g_b, 40, 0, 0, 0);
	leia_scam_shift(g_a, g_b, BW, BH, &cfg, g_scratch, &r);
	CHECK(!r.ok);
	// Textured, in range: a high confidence (the reference for the cases above).
	leia_scam_shift_cfg_default(&cfg);
	make_band(g_b, 5, 1, 0, 0);
	leia_scam_shift(g_a, g_b, BW, BH, &cfg, g_scratch, &r);
	CHECK(r.ok && r.confidence > 0.5);
}

static void
test_extract(void)
{
	int x0, y0, w, h;
	CHECK(leia_scam_band_geometry(1280, 960, 128, &x0, &y0, &w, &h));
	CHECK(w == 640 && h == 128 && x0 == 0 && y0 == 352);
	CHECK(leia_scam_band_geometry(2560, 1920, 400, &x0, &y0, &w, &h));
	CHECK(w == (int)LEIA_SCAM_BAND_MAX_W && h == (int)LEIA_SCAM_BAND_MAX_H);
	CHECK(x0 == (2560 - 2 * w) / 2 && y0 == (1920 - 2 * h) / 2);
	CHECK(!leia_scam_band_geometry(40, 20, 128, &x0, &y0, &w, &h));
	// 2x2 box with a row stride: a known gradient.
	static uint8_t img[64 * 40];
	for (int y = 0; y < 40; y++) {
		for (int x = 0; x < 64; x++) {
			img[y * 64 + x] = (uint8_t)(x + 2 * y);
		}
	}
	uint8_t band[8 * 4];
	leia_scam_band_extract(img, 64, 10, 6, 8, 4, band);
	for (int j = 0; j < 4; j++) {
		for (int i = 0; i < 8; i++) {
			const int x = 10 + 2 * i, y = 6 + 2 * j;
			const int ex = ((x + 2 * y) + (x + 1 + 2 * y) + (x + 2 * (y + 1)) + (x + 1 + 2 * (y + 1)) + 2) / 4;
			CHECK(band[j * 8 + i] == ex);
		}
	}
}

int
main(void)
{
	make_scene();
	test_shifts();
	test_mean_bias();
	test_offset_and_noise();
	test_no_measurement();
	test_extract();
	if (g_fail != 0) {
		fprintf(stderr, "%d check(s) failed\n", g_fail);
		return 1;
	}
	printf("test_scam_eye_shift: all passed\n");
	return 0;
}
