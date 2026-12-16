// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Re-lock: the pairing shift follows the lenses' gap (leia_stereo_camera_android_relock.h).
 * @ingroup drv_leia_android
 */

#include "leia_stereo_camera_android_relock.h"

#include <string.h>

void
leia_scam_relock_reset(struct leia_scam_relock *r, int shift)
{
	memset(r, 0, sizeof(*r));
	if (shift > LEIA_SCAM_RELOCK_MAX_SHIFT) {
		shift = LEIA_SCAM_RELOCK_MAX_SHIFT;
	} else if (shift < -LEIA_SCAM_RELOCK_MAX_SHIFT) {
		shift = -LEIA_SCAM_RELOCK_MAX_SHIFT;
	}
	r->shift = shift;
	r->candidate = shift;
}

int64_t
leia_scam_relock_margin_ns(int64_t period_ns)
{
	const int64_t m = period_ns / 8;
	return m > LEIA_SCAM_RELOCK_MARGIN_MIN_NS ? m : LEIA_SCAM_RELOCK_MARGIN_MIN_NS;
}

static int64_t
abs_i64(int64_t v)
{
	return v < 0 ? -v : v;
}

int
leia_scam_relock_best_shift(int64_t gap_ns, int64_t period_ns, int prefer)
{
	int best = 0;
	int64_t best_a = abs_i64(gap_ns);
	for (int s = -LEIA_SCAM_RELOCK_MAX_SHIFT; s <= LEIA_SCAM_RELOCK_MAX_SHIFT; s++) {
		const int64_t a = abs_i64(gap_ns + (int64_t)s * period_ns);
		const bool tie = a == best_a;
		if (a < best_a || (tie && s == prefer) || (tie && best != prefer && abs_i64(s) < abs_i64(best))) {
			best = s;
			best_a = a;
		}
	}
	return best;
}

static int64_t
window_median(const struct leia_scam_relock *r)
{
	int64_t v[LEIA_SCAM_RELOCK_WINDOW];
	memcpy(v, r->g, sizeof(int64_t) * r->n);
	for (uint32_t i = 1; i < r->n; i++) { // insertion sort: n <= 15
		const int64_t x = v[i];
		uint32_t j = i;
		while (j > 0 && v[j - 1] > x) {
			v[j] = v[j - 1];
			j--;
		}
		v[j] = x;
	}
	return v[r->n / 2];
}

bool
leia_scam_relock_feed(struct leia_scam_relock *r, int64_t t_ns, int64_t gap_ns, int64_t period_ns, int *out_old)
{
	if (period_ns <= 0) {
		return false;
	}
	r->g[r->next] = gap_ns;
	r->next = (r->next + 1) % LEIA_SCAM_RELOCK_WINDOW;
	if (r->n < LEIA_SCAM_RELOCK_WINDOW) {
		r->n++;
	}
	r->period_ns = period_ns;
	r->gap_ns = window_median(r);
	r->residual_ns = r->gap_ns + (int64_t)r->shift * period_ns;
	if (r->n < LEIA_SCAM_RELOCK_WINDOW) {
		return false; // not a full window yet: no verdict on a handful of requests
	}
	const int best = leia_scam_relock_best_shift(r->gap_ns, period_ns, r->shift);
	const int64_t gain = abs_i64(r->residual_ns) - abs_i64(r->gap_ns + (int64_t)best * period_ns);
	if (best == r->shift || gain <= leia_scam_relock_margin_ns(period_ns)) {
		r->candidate = r->shift; // not (or no longer) clearly better: the dwell starts over
		return false;
	}
	if (best != r->candidate) {
		r->candidate = best;
		r->candidate_since_ns = t_ns;
		return false;
	}
	if (t_ns - r->candidate_since_ns < LEIA_SCAM_RELOCK_DWELL_NS) {
		return false;
	}
	if (r->switched && t_ns - r->last_switch_ns < LEIA_SCAM_RELOCK_HOLDOFF_NS) {
		return false;
	}
	if (out_old != NULL) {
		*out_old = r->shift;
	}
	r->shift = best;
	r->candidate = best;
	r->switched = true;
	r->last_switch_ns = t_ns;
	r->switches++;
	r->residual_ns = r->gap_ns + (int64_t)best * period_ns;
	return true;
}

bool
leia_scam_relock_log_due(struct leia_scam_relock_log *g, int64_t now_ns, uint32_t *out_unlogged)
{
	g->changes++;
	const bool due = g->changes <= LEIA_SCAM_RELOCK_LOG_FREE || !g->logged_any ||
	                 now_ns - g->last_warn_ns >= LEIA_SCAM_RELOCK_LOG_INTERVAL_NS;
	if (!due) {
		g->unlogged++;
		return false;
	}
	if (out_unlogged != NULL) {
		*out_unlogged = g->unlogged;
	}
	g->unlogged = 0;
	g->logged_any = true;
	g->last_warn_ns = now_ns;
	return true;
}
