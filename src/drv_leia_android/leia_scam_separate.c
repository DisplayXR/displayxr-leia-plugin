// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Front pair on two separate capture sessions (leia_scam_separate.h).
 * @ingroup drv_leia_android
 */

#include "leia_scam_separate.h"

#include <math.h>
#include <string.h>

bool
leia_scam_front_gate(const char *model, const char *override_value)
{
	if (override_value != NULL && override_value[0] != '\0') {
		return strcmp(override_value, "0") != 0 && strcmp(override_value, "false") != 0 &&
		       strcmp(override_value, "off") != 0;
	}
	return model != NULL && strcmp(model, LEIA_SCAM_FRONT_GATE_MODEL) == 0;
}

enum leia_scam_route
leia_scam_route_pick(const struct leia_scam_route_in *in, enum leia_scam_route_why *out_why)
{
	enum leia_scam_route_why why = LEIA_SCAM_ROUTE_WHY_FREE_RUNNING;
	if (!in->front) {
		why = LEIA_SCAM_ROUTE_WHY_REAR;
	} else if (in->sync_calibrated) {
		why = LEIA_SCAM_ROUTE_WHY_CALIBRATED;
	} else if (!in->switch_on) {
		why = LEIA_SCAM_ROUTE_WHY_SWITCH_OFF;
	} else if (!in->have_lens_ids) {
		why = LEIA_SCAM_ROUTE_WHY_NO_LENS_IDS;
	} else if (in->fell_back) {
		why = LEIA_SCAM_ROUTE_WHY_FELL_BACK;
	}
	if (out_why != NULL) {
		*out_why = why;
	}
	return why == LEIA_SCAM_ROUTE_WHY_FREE_RUNNING ? LEIA_SCAM_ROUTE_SEPARATE : LEIA_SCAM_ROUTE_LOGICAL;
}

const char *
leia_scam_route_why_str(enum leia_scam_route_why why)
{
	switch (why) {
	case LEIA_SCAM_ROUTE_WHY_FREE_RUNNING: return "front pair without calibrated sensor sync";
	case LEIA_SCAM_ROUTE_WHY_REAR: return "rear pair";
	case LEIA_SCAM_ROUTE_WHY_CALIBRATED: return "the pair declares calibrated sensor sync";
	case LEIA_SCAM_ROUTE_WHY_SWITCH_OFF: return "switched off";
	case LEIA_SCAM_ROUTE_WHY_NO_LENS_IDS: return "the two physical lens ids are not known";
	case LEIA_SCAM_ROUTE_WHY_FELL_BACK: return "a lens could not be used alone earlier in this open";
	default: return "?";
	}
}

enum leia_scam_sep_action
leia_scam_sep_on_failure(enum leia_scam_sep_fail f)
{
	switch (f) {
	case LEIA_SCAM_SEP_FAIL_REFUSED:
	case LEIA_SCAM_SEP_FAIL_TAKEN:
	case LEIA_SCAM_SEP_FAIL_OURS_BUSY: return LEIA_SCAM_SEP_RETRY;
	case LEIA_SCAM_SEP_FAIL_TOO_MANY:
	case LEIA_SCAM_SEP_FAIL_CONFIG:
	case LEIA_SCAM_SEP_FAIL_OTHER:
	default: return LEIA_SCAM_SEP_FALL_BACK;
	}
}

enum leia_scam_sep_action
leia_scam_sep_on_no_pair(bool stalled, bool disconnected, uint32_t times)
{
	if (disconnected) {
		return LEIA_SCAM_SEP_RETRY;
	}
	return stalled || times >= 2 ? LEIA_SCAM_SEP_FALL_BACK : LEIA_SCAM_SEP_RETRY;
}

void
leia_scam_sep_follow_reset(struct leia_scam_sep_follow *f)
{
	memset(f, 0, sizeof(*f));
	leia_scam_relock_reset(&f->relock, 0);
}

void
leia_scam_sep_follow_target(const struct leia_scam_sep_follow *f,
                            int64_t ts,
                            bool is_left,
                            int64_t period_ns,
                            int64_t tol_unknown_ns,
                            int64_t *out_target,
                            int64_t *out_tol)
{
	const int64_t gap = f->have && period_ns > 0 ? f->gap_ns : 0;
	*out_target = is_left ? ts + gap : ts - gap;
	*out_tol = period_ns > 0 ? period_ns / 2 : tol_unknown_ns;
}

int64_t
leia_scam_sep_period_update(int64_t period_ns, int64_t interval_ns)
{
	if (interval_ns <= 0) {
		return period_ns;
	}
	if (period_ns <= 0) {
		return interval_ns < 200LL * 1000 * 1000 ? interval_ns : 0;
	}
	if (interval_ns * 2 > period_ns * 3 || interval_ns * 3 < period_ns * 2) {
		return period_ns;
	}
	return interval_ns;
}

int
leia_scam_sep_follow_feed(struct leia_scam_sep_follow *f, int64_t left_ns, int64_t right_ns, int64_t period_ns)
{
	const int64_t d = right_ns - left_ns;
	f->pairs++;
	f->last_gap_ns = d;
	if (period_ns <= 0) {
		f->gap_ns = d;
		f->have = true;
		return 0;
	}
	int old = 0;
	if (!leia_scam_relock_feed(&f->relock, left_ns, d, period_ns, &old)) {
		f->gap_ns = f->relock.n > 0 ? f->relock.gap_ns : d;
		f->have = true;
		return 0;
	}
	// The gap has been past half a period by the margin for the dwell: the
	// partner one frame over is nearer now. Follow that one from here, with
	// the re-lock rebased on it (shift 0 again, its hold-off kept).
	const int step = f->relock.shift - old;
	f->gap_ns = f->relock.gap_ns + (int64_t)f->relock.shift * period_ns;
	f->have = true;
	f->steps++;
	const uint32_t switches = f->relock.switches;
	leia_scam_relock_reset(&f->relock, 0);
	f->relock.switched = true;
	f->relock.last_switch_ns = left_ns;
	f->relock.switches = switches;
	f->relock.gap_ns = f->gap_ns;
	f->relock.period_ns = period_ns;
	return step;
}

static bool
rel_moved(double a, double b)
{
	const double m = fabs(a) > fabs(b) ? fabs(a) : fabs(b);
	return m > 0.0 && fabs(a - b) > LEIA_SCAM_SEP_AE_REL * m;
}

bool
leia_scam_sep_ae_changed(const struct leia_scam_sep_ae *applied, const struct leia_scam_sep_ae *now)
{
	if (now->have_exposure &&
	    (!applied->have_exposure || rel_moved((double)applied->exposure_ns, (double)now->exposure_ns))) {
		return true;
	}
	if (now->have_iso && (!applied->have_iso || rel_moved((double)applied->iso, (double)now->iso))) {
		return true;
	}
	if (now->have_boost && (!applied->have_boost || rel_moved((double)applied->boost, (double)now->boost))) {
		return true;
	}
	if (now->have_gains) {
		if (!applied->have_gains) {
			return true;
		}
		for (int i = 0; i < 4; i++) {
			if (rel_moved(applied->gains[i], now->gains[i])) {
				return true;
			}
		}
	}
	if (now->have_xform) {
		if (!applied->have_xform) {
			return true;
		}
		for (int i = 0; i < 9; i++) {
			const int32_t an = applied->xform[2 * i], ad = applied->xform[2 * i + 1];
			const int32_t nn = now->xform[2 * i], nd = now->xform[2 * i + 1];
			const double a = ad != 0 ? (double)an / (double)ad : 0.0;
			const double n = nd != 0 ? (double)nn / (double)nd : 0.0;
			if (fabs(a - n) > LEIA_SCAM_SEP_AE_REL) { // the matrix's elements are of order 1
				return true;
			}
		}
	}
	return false;
}

int64_t
leia_scam_sep_align_look(struct leia_scam_sep_align *a, int64_t now_ns, int64_t gap_ns, int64_t period_ns)
{
	if (a->state == LEIA_SCAM_SEP_ALIGN_FAILED || period_ns <= 0 ||
	    (a->look_ns != 0 && now_ns - a->look_ns < LEIA_SCAM_SEP_ALIGN_LOOK_NS)) {
		return 0;
	}
	a->look_ns = now_ns;
	// Folded into (-period/2, period/2].
	int64_t g = gap_ns % period_ns;
	if (g > period_ns / 2) {
		g -= period_ns;
	} else if (g <= -(period_ns - period_ns / 2)) {
		g += period_ns;
	}
	// Steady = the same place on the circle: the two sides of half a period are near.
	int64_t d = g - a->prev_gap_ns;
	d = d < 0 ? -d : d;
	d = period_ns - d < d ? period_ns - d : d;
	const bool steady = a->have_prev && d <= LEIA_SCAM_SEP_ALIGN_STABLE_NS;
	a->have_prev = true;
	a->prev_gap_ns = g;
	const int64_t mag = g < 0 ? -g : g;
	if (a->state == LEIA_SCAM_SEP_ALIGN_DONE) {
		if (mag <= LEIA_SCAM_SEP_ALIGN_REDO_NS || now_ns - a->corrected_ns < LEIA_SCAM_SEP_ALIGN_REDO_WAIT_NS) {
			return 0;
		}
		a->state = LEIA_SCAM_SEP_ALIGN_MEASURE;
	}
	if (!steady) {
		return 0;
	}
	if (mag <= LEIA_SCAM_SEP_ALIGN_DONE_NS) {
		a->state = LEIA_SCAM_SEP_ALIGN_DONE;
		a->tries = 0;
		return 0;
	}
	if (a->tries >= LEIA_SCAM_SEP_ALIGN_TRIES) {
		a->state = LEIA_SCAM_SEP_ALIGN_FAILED;
		return 0;
	}
	a->tries++;
	a->corrected_ns = now_ns;
	a->have_prev = false;
	const int64_t delay = g < 0 ? -g : period_ns - g;
	const int64_t per = delay / LEIA_SCAM_SEP_ALIGN_FRAMES;
	return per > 0 ? per : 1;
}
