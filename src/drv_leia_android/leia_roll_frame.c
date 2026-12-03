// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Which quarter turn the head-roll fallback of the eye pair needs.
 * @ingroup drv_leia_android
 */

#include "leia_roll_frame.h"

#include <math.h>

#define LRF_PI 3.14159265358979f
#define LRF_HALF_PI (0.5f * LRF_PI)

void
leia_roll_frame_init(struct leia_roll_frame *f)
{
	f->steps = -1;
	f->quarter = 0;
	f->latched = false;
	f->candidate = 0;
	f->run = 0;
}

static void
reset_for(struct leia_roll_frame *f, int steps)
{
	leia_roll_frame_init(f);
	f->steps = steps;
}

bool
leia_roll_frame_observe(struct leia_roll_frame *f, float measured_rad, float detector_rad, int steps)
{
	if (!isfinite(measured_rad) || !isfinite(detector_rad)) {
		return false;
	}
	if (steps != f->steps) {
		reset_for(f, steps);
	}
	if (fabsf(measured_rad) * (180.0f / LRF_PI) > LEIA_ROLL_FRAME_LEVEL_DEG) {
		return false; // head (or phone) tilted: the two rolls need not agree
	}
	const float q = (measured_rad - detector_rad) / LRF_HALF_PI;
	const float nearest = roundf(q);
	if (fabsf(q - nearest) * 90.0f > LEIA_ROLL_FRAME_TOLERANCE_DEG) {
		return false; // between two quarter turns: says nothing
	}
	const int quarter = (((int)nearest % 4) + 4) % 4;
	if (f->latched && quarter == f->quarter) {
		f->run = 0; // confirms the latch: any contrary run starts over
		return false;
	}
	if (quarter == f->candidate && f->run > 0) {
		f->run++;
	} else {
		f->candidate = quarter;
		f->run = 1;
	}
	const int needed = f->latched ? LEIA_ROLL_FRAME_RELATCH_SAMPLES : LEIA_ROLL_FRAME_SAMPLES;
	if (f->run < needed) {
		return false;
	}
	f->quarter = quarter;
	f->latched = true;
	f->run = 0;
	return true;
}

float
leia_roll_frame_apply(const struct leia_roll_frame *f, float detector_rad, int steps)
{
	if (!f->latched || steps != f->steps) {
		return detector_rad;
	}
	return detector_rad + (float)f->quarter * LRF_HALF_PI;
}
