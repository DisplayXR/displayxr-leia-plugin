// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The front pair's opt-in fast sensor mode (leia_stereo_camera_android_fast.h).
 * @ingroup drv_leia_android
 */

#include "leia_stereo_camera_android_fast.h"

#include <stdlib.h>
#include <string.h>

int
leia_scam_fast_parse(const char *value, bool *out_bad)
{
	if (out_bad != NULL) {
		*out_bad = false;
	}
	if (value == NULL || value[0] == '\0' || strcmp(value, "0") == 0 || strcmp(value, "off") == 0 ||
	    strcmp(value, "auto") == 0) {
		return 0;
	}
	char *end = NULL;
	const long v = strtol(value, &end, 10);
	if (end != NULL && *end == '\0' && (v == 60 || v == 90)) {
		return (int)v;
	}
	if (out_bad != NULL) {
		*out_bad = true;
	}
	return 0;
}

int
leia_scam_fast_session_rate(int fast, int normal)
{
	return fast > normal ? fast : normal;
}

uint32_t
leia_scam_decim_factor(int sensor_fps, int app_fps)
{
	if (sensor_fps <= 0 || app_fps <= 0 || sensor_fps <= app_fps) {
		return 1;
	}
	return (uint32_t)((sensor_fps + app_fps - 1) / app_fps);
}

void
leia_scam_decim_init(struct leia_scam_decim *d, uint32_t n)
{
	d->n = n == 0 ? 1 : n;
	d->have = false;
	d->last_ts = 0;
	d->since = 0;
}

bool
leia_scam_decim_take(struct leia_scam_decim *d, int64_t ts, int64_t period_ns)
{
	if (d->n <= 1) {
		return true;
	}
	bool take;
	if (!d->have || ts < d->last_ts) {
		take = true;
	} else if (period_ns > 0) {
		take = ts - d->last_ts >= (int64_t)d->n * period_ns - period_ns / 2;
	} else {
		take = d->since + 1 >= d->n;
	}
	if (take) {
		d->have = true;
		d->last_ts = ts;
		d->since = 0;
	} else {
		d->since++;
	}
	return take;
}

void
leia_scam_rate_check_init(struct leia_scam_rate_check *rc, int asked_fps)
{
	memset(rc, 0, sizeof(*rc));
	rc->asked = asked_fps > 0 ? asked_fps : 0;
	rc->state = rc->asked > 0 ? LEIA_SCAM_RATE_MEASURING : LEIA_SCAM_RATE_OFF;
}

//! Sorts @p v (@p n <= LEIA_SCAM_RATE_MAX_INTERVALS) in place: insertion sort, once per session.
static void
sort_intervals(int64_t *v, uint32_t n)
{
	for (uint32_t i = 1; i < n; i++) {
		const int64_t x = v[i];
		uint32_t j = i;
		while (j > 0 && v[j - 1] > x) {
			v[j] = v[j - 1];
			j--;
		}
		v[j] = x;
	}
}

//! The verdict from the intervals collected (at least one).
static void
rate_check_decide(struct leia_scam_rate_check *rc)
{
	int64_t sorted[LEIA_SCAM_RATE_MAX_INTERVALS];
	const uint32_t m = rc->n_iv;
	memcpy(sorted, rc->iv, (size_t)m * sizeof(sorted[0]));
	sort_intervals(sorted, m);
	rc->median_ns = (m & 1) ? sorted[m / 2] : (sorted[m / 2 - 1] + sorted[m / 2]) / 2;
	rc->max_gap_ns = sorted[m - 1];
	rc->long_gaps = 0;
	const double long_ns = LEIA_SCAM_RATE_LONG_FRAC * (double)rc->median_ns;
	for (uint32_t i = 0; i < m; i++) {
		if ((double)rc->iv[i] > long_ns) {
			rc->long_gaps++;
		}
	}
	const int64_t span = rc->last_ts - rc->first_ts;
	rc->delivered = span > 0 ? (double)(rc->n - 1) * 1e9 / (double)span : 0.0;
	rc->rate = rc->median_ns > 0 ? 1e9 / (double)rc->median_ns : 0.0;
	rc->state = rc->rate >= LEIA_SCAM_RATE_HONOUR_FRAC * (double)rc->asked ? LEIA_SCAM_RATE_HONOURED
	                                                                        : LEIA_SCAM_RATE_NOT_HONOURED;
}

enum leia_scam_rate_state
leia_scam_rate_check_push(struct leia_scam_rate_check *rc, int64_t ts, bool *out_decided)
{
	if (out_decided != NULL) {
		*out_decided = false;
	}
	if (rc->state != LEIA_SCAM_RATE_MEASURING) {
		return rc->state;
	}
	if (rc->skipped < LEIA_SCAM_RATE_SKIP) {
		rc->skipped++;
		return rc->state;
	}
	if (rc->n != 0 && ts <= rc->last_ts) {
		// A stamp that goes back (or repeats): measure again from here.
		rc->n = 0;
		rc->n_iv = 0;
	}
	if (rc->n == 0) {
		rc->first_ts = ts;
	} else {
		rc->iv[rc->n_iv++] = ts - rc->last_ts;
	}
	rc->last_ts = ts;
	rc->n++;
	const bool full = rc->n_iv >= LEIA_SCAM_RATE_MAX_INTERVALS;
	if (!full && (rc->last_ts - rc->first_ts < LEIA_SCAM_RATE_WINDOW_NS || rc->n_iv < LEIA_SCAM_RATE_MIN_INTERVALS)) {
		return rc->state;
	}
	rate_check_decide(rc);
	if (out_decided != NULL) {
		*out_decided = true;
	}
	return rc->state;
}

int64_t
leia_scam_rate_check_period_ns(const struct leia_scam_rate_check *rc)
{
	if (rc->state == LEIA_SCAM_RATE_HONOURED && rc->median_ns > 0) {
		return rc->median_ns;
	}
	if (rc->asked > 0) {
		return (int64_t)(1e9 / (double)rc->asked + 0.5);
	}
	return 0;
}
