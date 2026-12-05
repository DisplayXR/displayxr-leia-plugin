// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Lens phase re-lock: keep choosing the pairing shift after the lock decided.
 * @ingroup drv_leia_android
 */

#include "leia_stereo_camera_android_relock.h"

#include <string.h>

int
leia_scam_relock_max(const struct leia_scam_relock *r)
{
	return r->max_shift > 0 ? r->max_shift : LEIA_SCAM_RELOCK_MAX_SHIFT;
}

void
leia_scam_relock_set_max(struct leia_scam_relock *r, int max_shift)
{
	r->max_shift = max_shift <= 0 ? 0 : (max_shift > LEIA_SCAM_RELOCK_MAX_SHIFT_LIMIT ? LEIA_SCAM_RELOCK_MAX_SHIFT_LIMIT : max_shift);
}

void
leia_scam_relock_reset(struct leia_scam_relock *r, int shift)
{
	leia_scam_relock_reset_within(r, shift, 0);
}

void
leia_scam_relock_reset_within(struct leia_scam_relock *r, int shift, int max_shift)
{
	memset(r, 0, sizeof(*r));
	leia_scam_relock_set_max(r, max_shift);
	const int m = leia_scam_relock_max(r);
	if (shift > m) {
		shift = m;
	} else if (shift < -m) {
		shift = -m;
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
	return leia_scam_relock_best_shift_within(gap_ns, period_ns, prefer, LEIA_SCAM_RELOCK_MAX_SHIFT, NULL);
}

int
leia_scam_relock_best_shift_within(int64_t gap_ns, int64_t period_ns, int prefer, int max_shift, bool *out_saturated)
{
	if (out_saturated != NULL) {
		// The unbounded answer: the nearest whole number of periods to -gap.
		bool sat = false;
		if (period_ns > 0) {
			const int64_t half = period_ns / 2;
			const int64_t q = gap_ns >= 0 ? (gap_ns + half) / period_ns : -((-gap_ns + half) / period_ns);
			sat = q > max_shift || q < -max_shift;
		}
		*out_saturated = sat;
	}
	int best = 0;
	int64_t best_a = abs_i64(gap_ns);
	for (int s = -max_shift; s <= max_shift; s++) {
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
	bool sat = false;
	const int best = leia_scam_relock_best_shift_within(r->gap_ns, period_ns, r->shift, leia_scam_relock_max(r), &sat);
	if (sat && !r->saturated) {
		r->saturations++;
	}
	r->saturated = sat;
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

void
leia_scam_follow_init(struct leia_scam_follow *f, const struct leia_scam_follow_cfg *cfg)
{
	memset(f, 0, sizeof(*f));
	f->cfg = *cfg;
	leia_scam_relock_reset_within(&f->relock, 0, f->cfg.max_shift);
}

void
leia_scam_follow_session(struct leia_scam_follow *f)
{
	const struct leia_scam_follow_cfg cfg = f->cfg;
	leia_scam_follow_init(f, &cfg);
}

bool
leia_scam_follow_active(const struct leia_scam_follow *f, const struct leia_scam_phase_lock *l)
{
	if (!f->cfg.follow || !l->cfg.repair) {
		return false;
	}
	if (l->state != LEIA_SCAM_PHASE_LOCKED && l->state != LEIA_SCAM_PHASE_ACCEPTED) {
		return false;
	}
	return f->kind != LEIA_SCAM_STAMPS_COPY || f->estimating;
}

void
leia_scam_follow_set_estimate(struct leia_scam_follow *f, bool usable, int64_t gap_ns, int64_t sigma_ns)
{
	f->est_usable = usable;
	f->est_gap_ns = usable ? gap_ns : 0;
	f->est_sigma_ns = usable ? sigma_ns : 0;
}

//! The lock decided on stamps that were all copies: shift 0, the gap unknown (reported as 0).
static void
decide_copy(struct leia_scam_phase_lock *l)
{
	l->state = LEIA_SCAM_PHASE_LOCKED;
	l->shift = 0;
	l->gap_ns = 0;
	l->residual_ns = 0;
}

static void
judge(struct leia_scam_phase_lock *l, int64_t gap_ns)
{
	const int64_t judged = l->cfg.judge_raw_gap ? gap_ns : l->residual_ns;
	l->state = abs_i64(judged) <= l->cfg.threshold_ns ? LEIA_SCAM_PHASE_LOCKED : LEIA_SCAM_PHASE_ACCEPTED;
}

static uint32_t
follow_feed(struct leia_scam_follow *f,
            struct leia_scam_phase_lock *l,
            bool have_stamps,
            int64_t logical_ns,
            int64_t left_ns,
            int64_t right_ns,
            int64_t period_ns);

uint32_t
leia_scam_follow_feed(struct leia_scam_follow *f,
                      struct leia_scam_phase_lock *l,
                      bool have_stamps,
                      int64_t logical_ns,
                      int64_t left_ns,
                      int64_t right_ns,
                      int64_t period_ns)
{
	uint32_t out = follow_feed(f, l, have_stamps, logical_ns, left_ns, right_ns, period_ns);
	if (f->relock.saturated != f->sat_reported) {
		f->sat_reported = f->relock.saturated;
		out |= f->sat_reported ? LEIA_SCAM_FOLLOW_SATURATED : LEIA_SCAM_FOLLOW_UNSATURATED;
	}
	return out;
}

static uint32_t
follow_feed(struct leia_scam_follow *f,
            struct leia_scam_phase_lock *l,
            bool have_stamps,
            int64_t logical_ns,
            int64_t left_ns,
            int64_t right_ns,
            int64_t period_ns)
{
	// Identical stamps on a pair without calibrated sync: no sample (copy_pin),
	// or, the old way, a sample of 0.
	const bool identical = have_stamps && left_ns == right_ns && !f->cfg.sync_calibrated;
	const bool copy = identical && f->cfg.copy_pin && f->cfg.follow;
	if (identical) {
		f->copies++;
		f->copy_run++;
		f->copy_of_logical = logical_ns != 0 && left_ns == logical_ns;
	} else if (have_stamps) {
		f->copy_run = 0;
	}
	const int64_t p = period_ns > 0 ? period_ns : 0;

	if (l->state == LEIA_SCAM_PHASE_MEASURING) {
		enum leia_scam_phase_action a;
		bool as_copy = false;
		if (have_stamps && !copy) {
			a = leia_scam_phase_feed(l, right_ns - left_ns, p);
		} else {
			a = leia_scam_phase_pair_without_sample(l);
			// All copies so far: decided as soon as a real lock would have been.
			// Some real stamps but too few to lock on (UNKNOWN): as COPY too,
			// followed once they come back.
			const bool all_copies = copy && l->n == 0 && f->copy_run >= l->cfg.samples;
			const bool too_few = a == LEIA_SCAM_PHASE_UNKNOWN && f->copies > 0 && f->cfg.copy_pin && f->cfg.follow;
			if (all_copies || too_few) {
				decide_copy(l);
				a = l->state;
				as_copy = true;
			}
		}
		if (a == LEIA_SCAM_PHASE_MEASURING) {
			return 0;
		}
		uint32_t out = LEIA_SCAM_FOLLOW_DECIDED;
		if (as_copy) {
			f->kind = LEIA_SCAM_STAMPS_COPY;
			out |= LEIA_SCAM_FOLLOW_TO_COPY;
		} else if (a == LEIA_SCAM_PHASE_UNKNOWN) {
			f->kind = LEIA_SCAM_STAMPS_PENDING; // no per-lens stamps at all
		} else if (leia_scam_phase_stamps_identical(l)) {
			// Only reachable when identical stamps count as samples: calibrated sync, or the old way.
			f->kind = f->cfg.sync_calibrated ? LEIA_SCAM_STAMPS_SYNCED : LEIA_SCAM_STAMPS_COPY;
			if (f->kind == LEIA_SCAM_STAMPS_COPY) {
				out |= LEIA_SCAM_FOLLOW_TO_COPY;
			}
		} else {
			f->kind = LEIA_SCAM_STAMPS_REAL;
		}
		leia_scam_relock_reset_within(&f->relock, a == LEIA_SCAM_PHASE_REOPEN ? 0 : l->shift, f->cfg.max_shift);
		return out;
	}

	if (!f->cfg.follow || !l->cfg.repair ||
	    (l->state != LEIA_SCAM_PHASE_LOCKED && l->state != LEIA_SCAM_PHASE_ACCEPTED) || !have_stamps) {
		return 0;
	}
	uint32_t out = 0;
	const bool est = f->cfg.use_estimate && f->est_usable;
	if (copy) {
		if (f->kind == LEIA_SCAM_STAMPS_REAL) {
			if (f->copy_run < LEIA_SCAM_FOLLOW_COPY_RUN) {
				return 0; // no sample; a REAL session keeps its shift through a short run of copies
			}
			f->kind = LEIA_SCAM_STAMPS_COPY;
			f->to_copy++;
			f->last_real_gap_ns = f->relock.gap_ns;
			out |= LEIA_SCAM_FOLLOW_TO_COPY;
			if (est) {
				// The estimate takes the stamps' place: keep following from the shift in force.
				f->estimating = true;
				f->est_follows++;
				leia_scam_relock_reset_within(&f->relock, l->shift, f->cfg.max_shift);
				return out | LEIA_SCAM_FOLLOW_EST_FOLLOW;
			}
			// No estimate: release to the request's pairing.
			if (l->shift != 0) {
				f->old_shift = l->shift;
				out |= LEIA_SCAM_FOLLOW_SHIFT_CHANGED;
			}
			decide_copy(l);
			leia_scam_relock_reset_within(&f->relock, 0, f->cfg.max_shift);
			return out;
		}
		if (f->kind != LEIA_SCAM_STAMPS_COPY) {
			return 0;
		}
		if (!est) {
			if (!f->estimating) {
				return 0; // no sample, nothing followed: the request's pairing
			}
			// The followed estimate is gone (the device was still too long): release.
			f->estimating = false;
			f->est_losses++;
			out |= LEIA_SCAM_FOLLOW_EST_LOST;
			if (l->shift != 0) {
				f->old_shift = l->shift;
				out |= LEIA_SCAM_FOLLOW_SHIFT_CHANGED;
			}
			decide_copy(l);
			leia_scam_relock_reset_within(&f->relock, 0, f->cfg.max_shift);
			return out;
		}
		if (!f->estimating) {
			f->estimating = true;
			f->est_follows++;
			leia_scam_relock_reset_within(&f->relock, l->shift, f->cfg.max_shift);
			out |= LEIA_SCAM_FOLLOW_EST_FOLLOW;
		}
		f->est_samples++;
		int old_e = l->shift;
		if (!leia_scam_relock_feed(&f->relock, left_ns, f->est_gap_ns, period_ns, &old_e)) {
			return out;
		}
		f->old_shift = old_e;
		l->shift = f->relock.shift;
		l->residual_ns = f->relock.residual_ns;
		judge(l, f->relock.gap_ns);
		return out | LEIA_SCAM_FOLLOW_SHIFT_CHANGED;
	}
	if (f->kind == LEIA_SCAM_STAMPS_COPY) {
		// Differing stamps again: follow again, from the shift in force.
		f->kind = LEIA_SCAM_STAMPS_REAL;
		f->to_real++;
		f->estimating = false;
		leia_scam_relock_reset_within(&f->relock, l->shift, f->cfg.max_shift);
		out |= LEIA_SCAM_FOLLOW_TO_REAL;
	} else if (f->kind == LEIA_SCAM_STAMPS_PENDING) {
		f->kind = LEIA_SCAM_STAMPS_REAL;
	}
	int old = l->shift;
	const bool changed = leia_scam_relock_feed(&f->relock, left_ns, right_ns - left_ns, period_ns, &old);
	if (est && !f->cfg.sync_calibrated && f->relock.n >= LEIA_SCAM_RELOCK_WINDOW) {
		// Real stamps win; the estimate is only checked against them.
		const int64_t d = f->relock.gap_ns - f->est_gap_ns;
		const int64_t lim = 3 * f->est_sigma_ns > LEIA_SCAM_FOLLOW_DISAGREE_MIN_NS ? 3 * f->est_sigma_ns
		                                                                         : LEIA_SCAM_FOLLOW_DISAGREE_MIN_NS;
		if (abs_i64(d) > lim) {
			f->est_disagrees++;
			f->disagree_ns = d;
			out |= LEIA_SCAM_FOLLOW_EST_DISAGREE;
		}
	}
	if (!changed) {
		return out;
	}
	f->old_shift = old;
	l->shift = f->relock.shift;
	l->residual_ns = f->relock.residual_ns;
	judge(l, f->relock.gap_ns);
	return out | LEIA_SCAM_FOLLOW_SHIFT_CHANGED;
}

const char *
leia_scam_stamp_kind_str(enum leia_scam_stamp_kind k)
{
	switch (k) {
	case LEIA_SCAM_STAMPS_REAL: return "per-lens";
	case LEIA_SCAM_STAMPS_COPY: return "COPIES (gap unknown)";
	case LEIA_SCAM_STAMPS_SYNCED: return "identical (calibrated sync)";
	default: return "not known yet";
	}
}

void
leia_scam_cadence_reset(struct leia_scam_cadence *c)
{
	memset(c, 0, sizeof(*c));
}

int64_t
leia_scam_cadence_tolerance_ns(int64_t period_ns)
{
	const int64_t t = period_ns / 8;
	return t > 1000000 ? t : 1000000;
}

enum leia_scam_cadence_event
leia_scam_cadence_feed(struct leia_scam_cadence *c, int64_t ts_ns, int64_t period_ns, int64_t *out_offset_ns)
{
	if (c->last_ns != 0 && ts_ns <= c->last_ns) {
		return LEIA_SCAM_CADENCE_NONE;
	}
	const int64_t prev = c->last_ns;
	c->last_ns = ts_ns;
	if (prev == 0 || period_ns <= 0) {
		c->pending = false;
		return LEIA_SCAM_CADENCE_NONE;
	}
	const int64_t d = ts_ns - prev;
	const int64_t tol = leia_scam_cadence_tolerance_ns(period_ns);
	const int64_t dev = d - period_ns;
	const bool regular = abs_i64(dev) <= tol;
	// A whole number (>= 2) of periods: frames dropped, the clock did not move.
	const int64_t k = (d + period_ns / 2) / period_ns;
	const bool drop = !regular && k >= 2 && abs_i64(d - k * period_ns) <= tol;
	enum leia_scam_cadence_event ev = LEIA_SCAM_CADENCE_NONE;
	int64_t off = 0;
	if (c->pending) {
		if (!regular && !drop && abs_i64(c->pending_dev_ns + dev) <= tol) {
			ev = LEIA_SCAM_CADENCE_PAIRED;
			off = c->pending_dev_ns;
			c->paired++;
			c->last_intervals_ns[0] = c->pending_interval_ns;
			c->last_intervals_ns[1] = d;
			c->pending = false;
		} else if (regular || drop) {
			ev = LEIA_SCAM_CADENCE_STEP;
			off = c->pending_dev_ns;
			c->steps++;
			c->last_intervals_ns[0] = c->pending_interval_ns;
			c->last_intervals_ns[1] = 0;
			c->pending = false;
		} else {
			// Off again, not the mirror of the last: the last was a step, this one starts over.
			ev = LEIA_SCAM_CADENCE_STEP;
			off = c->pending_dev_ns;
			c->steps++;
			c->last_intervals_ns[0] = c->pending_interval_ns;
			c->last_intervals_ns[1] = 0;
			c->pending = true;
			c->pending_dev_ns = dev;
			c->pending_interval_ns = d;
		}
	} else if (!regular && !drop) {
		c->pending = true;
		c->pending_dev_ns = dev;
		c->pending_interval_ns = d;
	}
	if (ev != LEIA_SCAM_CADENCE_NONE) {
		c->last_offset_ns = off;
		if (out_offset_ns != NULL) {
			*out_offset_ns = off;
		}
	}
	return ev;
}
