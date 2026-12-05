// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Wait-or-estimate policy of the fed tracking frame's stamp.
 * @ingroup drv_leia_android
 */

#include "leia_track_stamp_policy.h"

#include <string.h>

void
leia_tsp_reset(struct leia_tsp_drift *d)
{
	memset(d, 0, sizeof(*d));
}

void
leia_tsp_push(struct leia_tsp_drift *d, int64_t t_ns, int64_t off_ns)
{
	d->s[d->next].t_ns = t_ns;
	d->s[d->next].off_ns = off_ns;
	d->next = (d->next + 1) % LEIA_TSP_RING;
	if (d->n < LEIA_TSP_RING) {
		d->n++;
	}
}

enum leia_tsp_offset_state
leia_tsp_state(const struct leia_tsp_drift *d, int64_t now_ns, int64_t *out_spread_ns)
{
	int64_t lo = 0, hi = 0;
	uint32_t n = 0;
	for (uint32_t i = 0; i < d->n; i++) {
		const int64_t age = now_ns - d->s[i].t_ns;
		if (age < 0 || age > LEIA_TSP_WINDOW_NS) {
			continue;
		}
		const int64_t o = d->s[i].off_ns;
		if (n == 0 || o < lo) {
			lo = o;
		}
		if (n == 0 || o > hi) {
			hi = o;
		}
		n++;
	}
	if (out_spread_ns != NULL) {
		*out_spread_ns = hi - lo;
	}
	// A spread over the threshold is proof of movement on any number of results.
	if (n >= 2 && hi - lo > LEIA_TSP_MOVE_NS) {
		return LEIA_TSP_OFFSET_MOVING;
	}
	return n >= LEIA_TSP_MIN_SAMPLES ? LEIA_TSP_OFFSET_STABLE : LEIA_TSP_OFFSET_UNPROVEN;
}

bool
leia_tsp_should_wait(bool late_regime, bool have_offset, enum leia_tsp_offset_state offset, bool *out_for_drift)
{
	const bool can_estimate = late_regime && have_offset;
	const bool for_drift = can_estimate && offset != LEIA_TSP_OFFSET_STABLE;
	if (out_for_drift != NULL) {
		*out_for_drift = for_drift;
	}
	return !can_estimate || for_drift;
}

enum leia_tsp_path
leia_tsp_path_of(bool got_result, bool waited, bool for_drift, bool have_offset, bool dropped)
{
	if (got_result) {
		return !waited ? LEIA_TSP_PATH_PHYSICAL : for_drift ? LEIA_TSP_PATH_WAITED_DRIFT : LEIA_TSP_PATH_HELD;
	}
	if (dropped) {
		return LEIA_TSP_PATH_DROPPED;
	}
	if (!have_offset) {
		return LEIA_TSP_PATH_IMAGE;
	}
	return waited ? LEIA_TSP_PATH_TIMEOUT : LEIA_TSP_PATH_ESTIMATED;
}

const char *
leia_tsp_path_str(enum leia_tsp_path p)
{
	switch (p) {
	case LEIA_TSP_PATH_PHYSICAL: return "physical";
	case LEIA_TSP_PATH_HELD: return "held";
	case LEIA_TSP_PATH_ESTIMATED: return "estimated";
	case LEIA_TSP_PATH_WAITED_DRIFT: return "waited-drifting";
	case LEIA_TSP_PATH_TIMEOUT: return "wait-ran-out";
	case LEIA_TSP_PATH_IMAGE: return "image";
	case LEIA_TSP_PATH_DROPPED: return "dropped";
	case LEIA_TSP_PATH_GAP_CORRECTED: return "gap-corrected";
	default: return "?";
	}
}

enum leia_tsp_gap_verdict
leia_tsp_gap_offset(bool copies, int tracking_eye, int owner, bool est_usable, int64_t gap_rl_ns, int64_t *out_offset_ns)
{
	*out_offset_ns = 0;
	if (!copies) {
		return LEIA_TSP_GAP_REAL;
	}
	if ((owner != 0 && owner != 1) || (tracking_eye != 0 && tracking_eye != 1)) {
		return LEIA_TSP_GAP_UNKNOWN;
	}
	if (owner == tracking_eye) {
		return LEIA_TSP_GAP_OWN;
	}
	if (!est_usable) {
		return LEIA_TSP_GAP_UNKNOWN;
	}
	*out_offset_ns = tracking_eye == 1 ? gap_rl_ns : -gap_rl_ns;
	return LEIA_TSP_GAP_CORRECT;
}
