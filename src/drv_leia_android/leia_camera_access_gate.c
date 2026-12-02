// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Hold a camera open back while the platform would refuse it.
 * @ingroup drv_leia_android
 */

#include "leia_camera_access_gate.h"

#include <string.h>

void
leia_cag_reset(struct leia_cag *g)
{
	memset(g, 0, sizeof(*g));
}

enum leia_cag_action
leia_cag_before_open(struct leia_cag *g,
                     int answer,
                     int64_t now_ns,
                     enum leia_cag_event *out_event,
                     int64_t *out_held_ns)
{
	*out_event = LEIA_CAG_EVENT_NONE;
	*out_held_ns = 0;
	if (g->distrust) {
		return LEIA_CAG_OPEN;
	}
	if (answer != LEIA_CAG_WAITING) {
		// Allowed, denied for good, or no answer: nothing to wait for.
		if (g->hold_start_ns != 0) {
			*out_event = LEIA_CAG_EVENT_LIFTED;
			*out_held_ns = now_ns - g->hold_start_ns;
			g->held_checks = g->checks + 1; // this answer ended the hold
		}
		g->hold_start_ns = 0;
		g->checks = 0;
		g->spent = false;
		return LEIA_CAG_OPEN;
	}
	if (g->spent) {
		return LEIA_CAG_OPEN; // the retry loop has it
	}
	if (g->hold_start_ns == 0) {
		// A monotonic stamp of 0 would read as "not holding".
		g->hold_start_ns = now_ns != 0 ? now_ns : 1;
		g->checks = 1;
		*out_event = LEIA_CAG_EVENT_HOLD_BEGAN;
		return LEIA_CAG_HOLD;
	}
	g->checks++;
	if (now_ns - g->hold_start_ns >= LEIA_CAG_BUDGET_NS) {
		*out_event = LEIA_CAG_EVENT_BUDGET_SPENT;
		*out_held_ns = now_ns - g->hold_start_ns;
		g->held_checks = g->checks;
		g->hold_start_ns = 0;
		g->spent = true;
		return LEIA_CAG_OPEN;
	}
	return LEIA_CAG_HOLD;
}

bool
leia_cag_after_open(struct leia_cag *g, bool opened, int answer_before)
{
	if (!opened) {
		return false;
	}
	g->hold_start_ns = 0;
	g->checks = 0;
	g->spent = false;
	if (answer_before == LEIA_CAG_WAITING && !g->distrust) {
		// The camera service let it through while the answer said it would
		// not (a restriction the answer counts and the camera service does
		// not, e.g. the privacy toggle, which mutes instead of refusing).
		g->distrust = true;
		return true;
	}
	return false;
}
