// Copyright 2026, Leia Inc / DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Per-display user presence (SR system event 20): message parsing and
 *         the per-DP present / absent / unknown state. Plain C, no SDK types,
 *         so the rules are host-testable (tests/test_sr_presence.c); the
 *         SDK-typed monitor that feeds them is leia_sr_presence_win.cpp.
 *
 * ## Why
 *
 * On a multi-screen rig (laptop panel + DS1) each screen's DP must say "a
 * viewer is present at MY screen" from its OWN camera. Before this, the only
 * per-DP signal was the eye-pair heuristic (a collapsed pair = lost), which
 * follows whatever presence the SR weaver itself acts on, and the only
 * presence events were SR's machine-wide USER_FOUND / USER_LOST (an OR across
 * trackers on a new service, the active display alone on an old one). So
 * covering the laptop camera could read as "viewer lost" on the other panel.
 *
 * LeiaSR (q4 line, 1.39.0+2344 on) raises SR_EVENT_TYPE_DISPLAY_USER_PRESENCE
 * per display on every change, with no debounce (SR owns any smoothing; the
 * plug-in deliberately adds none), and replays every display's last state when
 * a callback is added. It is capability-gated:
 * SrDisplayUserPresenceCapabilities::displayUserPresenceEvent.
 *
 * ## The three states, and why "unknown" exists
 *
 * A display's tracker runs only while some client holds an eye tracker bound
 * to it; otherwise it is paused ("Camera resting") and reports present=0. That
 * 0 means "nobody is looking", not "the viewer left". So:
 *
 * - **UNKNOWN** until this DP has seen its display report present=1 at least
 *   once since the monitor attached. The add-callback replay arrives before
 *   the DP's own senses start (srInitialize runs after the senses exist), i.e.
 *   while the tracker may still be resting: its 0 is exactly the paused 0.
 *   Also UNKNOWN when the capability is absent, the event never names this
 *   display, or the DP has no tracker of its own (a pinned-viewer segment
 *   never initialises its senses, so it attaches no monitor at all).
 * - **PRESENT** on present=1.
 * - **ABSENT** on present=0 after the first 1.
 *
 * UNKNOWN falls back to the eye-pair heuristic, i.e. exactly today's
 * behaviour, which is also what the runtime would do with "no answer", so
 * "unknown" never has to cross the plug-in ABI (see @ref leia_sr_presence_apply).
 *
 * ## Matching an event to this DP
 *
 * The message is `display=<id> serial=<serial> present=<0|1>`, id in decimal
 * as srEnumerateDisplays reports it to the RECEIVING instance. The monitor is
 * created on the DP's own SR instance, the same one that resolved the DP's
 * display (leia_sr_v2_display_info::display_id), so a non-zero id is matched
 * by id. id 0 ("the runtime cannot name the display") falls back to the FPC
 * serial when this DP knows its display's serial. Per display only the event
 * with the latest timeUs counts: the replay (calling thread) can overlap a
 * live event (delivery thread).
 *
 * @ingroup drv_leia
 */
#pragma once

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

//! The serial field's capacity (SR: printable ASCII, no spaces).
#define LEIA_SR_PRESENCE_SERIAL_MAX 64

enum leia_sr_presence
{
	LEIA_SR_PRESENCE_UNKNOWN = 0, //!< No usable answer: fall back to the eye pair.
	LEIA_SR_PRESENCE_ABSENT = 1,  //!< This display's own tracker sees no face.
	LEIA_SR_PRESENCE_PRESENT = 2, //!< This display's own tracker sees a face.
};

//! One parsed event-20 message.
struct leia_sr_presence_msg
{
	uint64_t display_id; //!< 0 = the runtime could not name the display.
	char serial[LEIA_SR_PRESENCE_SERIAL_MAX];
	bool present;
};

//! Match literal @p lit at @p *pos (advancing past it).
static inline bool
leia_sr_presence_eat(const char *msg, uint32_t len, uint32_t *pos, const char *lit)
{
	const size_t n = strlen(lit);
	if (*pos + n > len || memcmp(msg + *pos, lit, n) != 0) {
		return false;
	}
	*pos += (uint32_t)n;
	return true;
}

/*!
 * Parse `display=<id> serial=<serial> present=<0|1>` (id decimal). @p len is
 * the SDK's messageLength (the message need not be terminated within it).
 * Rejects anything else, notably an older runtime that passes the service's
 * message through without the `display=` field (SR documents that case).
 * Hand-rolled rather than sscanf (MSVC C4996, and no locale surprises).
 */
static inline bool
leia_sr_presence_parse(const char *msg, uint32_t len, struct leia_sr_presence_msg *out)
{
	if (msg == NULL || out == NULL) {
		return false;
	}
	uint32_t pos = 0;
	if (!leia_sr_presence_eat(msg, len, &pos, "display=")) {
		return false;
	}
	uint64_t id = 0;
	uint32_t digits = 0;
	while (pos < len && msg[pos] >= '0' && msg[pos] <= '9') {
		const uint64_t d = (uint64_t)(msg[pos] - '0');
		if (id > (UINT64_MAX - d) / 10) {
			return false; // overflow
		}
		id = id * 10 + d;
		pos++;
		digits++;
	}
	if (digits == 0 || !leia_sr_presence_eat(msg, len, &pos, " serial=")) {
		return false;
	}
	char serial[LEIA_SR_PRESENCE_SERIAL_MAX] = {0};
	uint32_t n = 0;
	while (pos < len && msg[pos] != ' ' && msg[pos] != '\0') {
		if (n + 1 >= sizeof(serial)) {
			return false;
		}
		serial[n++] = msg[pos++];
	}
	if (!leia_sr_presence_eat(msg, len, &pos, " present=") || pos >= len) {
		return false;
	}
	const char p = msg[pos++];
	if (p != '0' && p != '1') {
		return false;
	}
	// Nothing but a terminator / whitespace may follow.
	while (pos < len && msg[pos] != '\0') {
		if (msg[pos] != ' ' && msg[pos] != '\r' && msg[pos] != '\n') {
			return false;
		}
		pos++;
	}
	out->display_id = id;
	memcpy(out->serial, serial, sizeof(out->serial));
	out->present = p == '1';
	return true;
}

/*!
 * One DP's presence state. Initialise with @ref leia_sr_presence_init.
 */
struct leia_sr_presence_state
{
	uint64_t display_id; //!< The DP's display as its SR instance names it (0 = unknown).
	char serial[LEIA_SR_PRESENCE_SERIAL_MAX]; //!< Its FPC serial, "" = unknown.
	uint64_t last_time;  //!< timeUs of the newest event applied.
	bool have_time;      //!< @ref last_time is meaningful.
	bool seen_present;   //!< present=1 has arrived since attach (see file comment).
	enum leia_sr_presence state;
};

static inline void
leia_sr_presence_init(struct leia_sr_presence_state *s, uint64_t display_id, const char *serial)
{
	memset(s, 0, sizeof(*s));
	s->display_id = display_id;
	if (serial != NULL) {
		size_t n = strlen(serial);
		if (n >= sizeof(s->serial)) {
			n = sizeof(s->serial) - 1;
		}
		memcpy(s->serial, serial, n);
	}
	s->state = LEIA_SR_PRESENCE_UNKNOWN;
}

//! Does @p m name this DP's display?
static inline bool
leia_sr_presence_matches(const struct leia_sr_presence_state *s, const struct leia_sr_presence_msg *m)
{
	if (m->display_id != 0) {
		return s->display_id != 0 && m->display_id == s->display_id;
	}
	// The runtime could not name it: the serial is the only key left.
	return s->serial[0] != '\0' && m->serial[0] != '\0' && strcmp(s->serial, m->serial) == 0;
}

/*!
 * Feed one event. @p time is the event's timeUs (a wall-clock tick; only ever
 * compared with other events' timeUs, never with any other clock).
 *
 * @return true when this DP's state changed.
 */
static inline bool
leia_sr_presence_feed(struct leia_sr_presence_state *s, uint64_t time, const struct leia_sr_presence_msg *m)
{
	if (!leia_sr_presence_matches(s, m)) {
		return false;
	}
	if (s->have_time && time < s->last_time) {
		// An older state (the replay racing a live event): the newer one
		// already applied wins.
		return false;
	}
	s->have_time = true;
	s->last_time = time;

	enum leia_sr_presence next;
	if (m->present) {
		s->seen_present = true;
		next = LEIA_SR_PRESENCE_PRESENT;
	} else {
		// 0 before the first 1 is a resting / starting tracker, not a viewer
		// who left.
		next = s->seen_present ? LEIA_SR_PRESENCE_ABSENT : LEIA_SR_PRESENCE_UNKNOWN;
	}
	const bool changed = next != s->state;
	s->state = next;
	return changed;
}

/*!
 * The DP's is_tracking: its own display's presence when known, else the
 * eye-pair heuristic (today's behaviour, byte for byte).
 *
 * @param p                  This DP's presence.
 * @param eye_pair_tracking  The collapsed-pair heuristic on the raw pair.
 */
static inline bool
leia_sr_presence_apply(enum leia_sr_presence p, bool eye_pair_tracking)
{
	switch (p) {
	case LEIA_SR_PRESENCE_PRESENT: return true;
	case LEIA_SR_PRESENCE_ABSENT: return false;
	default: return eye_pair_tracking;
	}
}

/*!
 * What the DP's own weaver says about its eyes (LeiaSR srWeaverGetTrackingState).
 * UNKNOWN = no answer: an SR runtime or SDK without the query, a v1 weaver, or
 * no weaver yet.
 */
enum leia_sr_weaver_tracking
{
	LEIA_SR_WEAVER_TRACKING_UNKNOWN = 0,
	LEIA_SR_WEAVER_TRACKING_TRACKING = 1, //!< The eyes follow a viewer.
	LEIA_SR_WEAVER_TRACKING_LOST = 2,     //!< Tracking runs but has no face (lags a real loss).
	LEIA_SR_WEAVER_TRACKING_RESTED = 3,   //!< The weaver's tracking rests: nobody is being looked for.
	//! MANUAL weavers only: a viewer is tracked but outside the viewing zone.
	LEIA_SR_WEAVER_TRACKING_OUT_OF_ZONE = 4,
};

/*!
 * Fold the weaver's own answer into the display's presence. RESTED wins over
 * everything: a rested weaver serves a collapsed or nominal pair, and
 * presence can still read PRESENT when another client keeps the shared camera
 * streaming, which would otherwise call that pair a tracked viewer. Every
 * other answer leaves @p p as it is (LOST lags a real loss by the tracker's
 * face-lost delay, so presence and the pair heuristic stay the faster signal).
 */
static inline enum leia_sr_presence
leia_sr_presence_with_weaver(enum leia_sr_presence p, enum leia_sr_weaver_tracking w)
{
	return w == LEIA_SR_WEAVER_TRACKING_RESTED ? LEIA_SR_PRESENCE_ABSENT : p;
}

/*!
 * The same fold for a weaver in MANUAL tracking-loss mode
 * (XR_EYE_TRACKING_MODE_MANUAL_DXR; docs/specs/vendor/eye-tracking-modes.md).
 *
 * MANUAL's contract is "isTracking flips immediately", and there nothing
 * collapses the eye pair any more (the weaver holds the last pair on a loss and
 * passes out-of-zone eyes through), so the pair heuristic would read "tracked"
 * for ever. The weaver's own state is therefore authoritative, and alone:
 * TRACKING is a viewer; LOST (the tracker's own per-frame face detection of
 * this display's camera, debounced over ~3 frames so a blink is not a loss),
 * OUT_OF_ZONE and RESTED are none. Display presence (event 20) is NOT folded
 * in here: it is undebounced and can toggle per frame at the camera's edge,
 * which would put back the flicker the tracker's debounce removes. With no
 * answer (an SR runtime without the query, no weaver yet) it is the MANAGED
 * fold, i.e. presence, then the pair heuristic.
 *
 * @param manual  The weaver really is in MANUAL (the mode took), not merely
 *                that MANUAL was asked for.
 */
static inline enum leia_sr_presence
leia_sr_presence_with_weaver_mode(enum leia_sr_presence p, enum leia_sr_weaver_tracking w, bool manual)
{
	if (!manual) {
		return leia_sr_presence_with_weaver(p, w);
	}
	switch (w) {
	case LEIA_SR_WEAVER_TRACKING_TRACKING: return LEIA_SR_PRESENCE_PRESENT;
	case LEIA_SR_WEAVER_TRACKING_LOST:
	case LEIA_SR_WEAVER_TRACKING_OUT_OF_ZONE:
	case LEIA_SR_WEAVER_TRACKING_RESTED: return LEIA_SR_PRESENCE_ABSENT;
	default: return leia_sr_presence_with_weaver(p, w);
	}
}

/*!
 * Is @p text a single test viewer as SR_SIMULATED_VIEWER documents it,
 * "x,y,z,ipd" in millimetres? As strict as SR, which ignores a malformed value
 * and keeps the real tracker: exactly four finite numbers and nothing after
 * them, in front of the display (z > 0), eyes more than 1 mm apart.
 */
static inline bool
leia_sr_simulated_viewer_valid(const char *text)
{
	if (text == NULL) {
		return false;
	}
	float v[4] = {0.0f, 0.0f, 0.0f, 0.0f};
	const char *p = text;
	for (int i = 0; i < 4; i++) {
		char *end = NULL;
		v[i] = strtof(p, &end);
		if (end == p || *end != (i < 3 ? ',' : '\0') || !isfinite(v[i])) {
			return false;
		}
		p = end + 1;
	}
	return v[2] > 0.0f && v[3] > 1.0f;
}

/*!
 * @ref leia_sr_presence_with_weaver_mode for a weaver that may be weaving for
 * the SR_SIMULATED_VIEWER test viewer. Display presence comes from the real
 * camera, which sees nobody in an unattended test, while the weaver weaves for
 * (and reports) the simulated pair: then the weaver's TRACKING is the viewer,
 * or the views would be framed for the nominal viewer and woven for another.
 * Every other weaver answer, RESTED included, folds as without it.
 *
 * @param env_viewer  SR_SIMULATED_VIEWER is in effect on this weaver. Never for
 *                    a viewer the DP pinned itself: that is an untracked screen.
 */
static inline enum leia_sr_presence
leia_sr_presence_with_weaver_viewer(enum leia_sr_presence p,
                                    enum leia_sr_weaver_tracking w,
                                    bool manual,
                                    bool env_viewer)
{
	if (env_viewer && w == LEIA_SR_WEAVER_TRACKING_TRACKING) {
		return LEIA_SR_PRESENCE_PRESENT;
	}
	return leia_sr_presence_with_weaver_mode(p, w, manual);
}

#ifdef __cplusplus
}
#endif
