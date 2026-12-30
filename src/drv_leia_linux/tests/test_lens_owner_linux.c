// Copyright 2026, Leia Inc / DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Unit test for the Linux lens-ownership rules (leia_lens_owner_linux.h).
 *
 * No SDK, no Vulkan, no panel: the rules are a small state machine, and the
 * point of keeping them out of leia_sr_linux_sdk.c is that they can be checked
 * on any box. Each case replays the SDK calls leiasr_lnx_request_display_mode()
 * and the context bring-up would make, against a model of LeiaSR #266's
 * ownership flag, and asserts both the calls and who owns the lens after them.
 */

#include "leia_lens_owner_linux.h"
#include "leia_zone_worker_linux.h"

#include <stdio.h>
#include <stdlib.h>

static int g_failures;

#define CHECK(cond)                                                                                                    \
	do {                                                                                                           \
		if (!(cond)) {                                                                                         \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);                       \
			g_failures++;                                                                                  \
		}                                                                                                      \
	} while (0)

/*! Model of one SR context on the SDK side (LeiaSR #266). */
struct fake_ctx
{
	bool app_owns; //!< SwitchableLensHintClient::applicationOwnsPreference
	int enables, disables;
	bool pref_on;   //!< the context's lens preference slot
	bool pref_set;  //!< false = never written by anyone
};

static void
fake_new_ctx(struct fake_ctx *c)
{
	*c = (struct fake_ctx){0};
}

/*! The weaver's write: ignored once the application owns the preference. */
static void
fake_weaver_vote(struct fake_ctx *c, bool on)
{
	if (!c->app_owns) {
		c->pref_on = on;
		c->pref_set = true;
	}
}

static void
fake_send(struct fake_ctx *c, struct leia_lens_owner *o, enum leia_lens_action a)
{
	if (a == LEIA_LENS_ACTION_NONE) {
		return;
	}
	c->app_owns = true; // first srLensEnable/Disable marks the context
	if (a == LEIA_LENS_ACTION_ENABLE) {
		c->enables++;
		c->pref_on = true;
	} else {
		c->disables++;
		c->pref_on = false;
	}
	c->pref_set = true;
	leia_lens_owner_commit(o, a);
}

static void
request(struct fake_ctx *c, struct leia_lens_owner *o, bool want_3d)
{
	fake_send(c, o, leia_lens_owner_on_request(o, want_3d));
}

static void
new_context(struct fake_ctx *c, struct leia_lens_owner *o)
{
	fake_new_ctx(c);
	fake_send(c, o, leia_lens_owner_on_new_context(o));
}

/* Startup makes no lens call; the session-begin 3D request is left to the weaver. */
static void
test_untoggled_session_leaves_the_weaver_in_charge(void)
{
	struct leia_lens_owner o = {0};
	struct fake_ctx c;
	new_context(&c, &o);
	CHECK(c.enables == 0 && c.disables == 0);
	CHECK(!c.app_owns);

	request(&c, &o, true); // xrBeginSession asks for the session's (3D) mode
	CHECK(c.enables == 0);
	CHECK(!c.app_owns);
	CHECK(!o.ctx_app_owned);

	// So the weaver keeps its off-panel release.
	fake_weaver_vote(&c, true);
	CHECK(c.pref_on);
	fake_weaver_vote(&c, false); // 500 ms off the panel
	CHECK(!c.pref_on);
}

/* The first 2D takes ownership; 3D afterwards must be SENT, the weaver will not. */
static void
test_first_2d_takes_ownership_and_3d_is_then_sent(void)
{
	struct leia_lens_owner o = {0};
	struct fake_ctx c;
	new_context(&c, &o);
	request(&c, &o, true);

	request(&c, &o, false);
	CHECK(c.disables == 1);
	CHECK(c.app_owns && o.ctx_app_owned);
	CHECK(o.last_sent == LEIA_LENS_REQ_2D);

	fake_weaver_vote(&c, true); // would re-light it pre-#266; now ignored
	CHECK(!c.pref_on);

	request(&c, &o, true);
	CHECK(c.enables == 1);
	CHECK(c.pref_on);
	CHECK(o.last_sent == LEIA_LENS_REQ_3D);
}

/* A new context re-applies the last request sent, whichever it was. */
static void
test_new_context_reapplies_last_request(void)
{
	struct leia_lens_owner o = {0};
	struct fake_ctx c;
	new_context(&c, &o);
	request(&c, &o, false);

	new_context(&c, &o); // SRService restarted: context invalidated + replaced
	CHECK(c.disables == 1 && c.enables == 0);
	CHECK(c.app_owns && o.ctx_app_owned);
	CHECK(!c.pref_on);
	fake_weaver_vote(&c, true);
	CHECK(!c.pref_on); // the app's 2D survives the restart

	request(&c, &o, true);
	new_context(&c, &o);
	CHECK(c.enables == 1 && c.disables == 0);
	CHECK(c.pref_on);
}

/* Nothing sent before the restart: nothing re-applied, the new weaver owns it. */
static void
test_new_context_without_history_stays_weaver_owned(void)
{
	struct leia_lens_owner o = {0};
	struct fake_ctx c;
	new_context(&c, &o);
	request(&c, &o, true);
	new_context(&c, &o);
	CHECK(c.enables == 0 && c.disables == 0);
	CHECK(!c.app_owns && !o.ctx_app_owned);
}

/* A failed SDK call is not remembered as sent. */
static void
test_uncommitted_call_is_not_recorded(void)
{
	struct leia_lens_owner o = {0};
	enum leia_lens_action a = leia_lens_owner_on_request(&o, false);
	CHECK(a == LEIA_LENS_ACTION_DISABLE);
	// (srLensDisable failed: no commit)
	CHECK(o.last_sent == LEIA_LENS_REQ_NONE);
	CHECK(leia_lens_owner_on_request(&o, true) == LEIA_LENS_ACTION_NONE);
	CHECK(leia_lens_owner_on_new_context(&o) == LEIA_LENS_ACTION_NONE);
}

/* Multi-screen M4: an EXTERNAL-routed weaver never votes, so the plug-in turns
 * the lens on at its creation and off after the last one is gone. */
static void
external_created(struct fake_ctx *c, struct leia_lens_owner *o)
{
	fake_send(c, o, leia_lens_owner_on_external_weaver_created(o));
}

static void
external_destroyed(struct fake_ctx *c, struct leia_lens_owner *o)
{
	const enum leia_lens_action a = leia_lens_owner_on_external_weaver_destroyed(o);
	if (a == LEIA_LENS_ACTION_NONE) {
		return;
	}
	CHECK(a == LEIA_LENS_ACTION_DISABLE);
	c->app_owns = true;
	c->disables++;
	c->pref_on = false;
	c->pref_set = true;
	leia_lens_owner_commit_release(o);
}

static void
test_external_weaver_turns_the_lens_on_and_releases_it(void)
{
	struct leia_lens_owner o = {0};
	struct fake_ctx c;
	new_context(&c, &o);

	external_created(&c, &o);
	CHECK(c.enables == 1 && c.pref_on && c.app_owns);
	CHECK(o.external_weavers == 1);

	// The session-begin 3D request: the context is ours now, so it is sent
	// (every request is, once owned — redundant, harmless).
	request(&c, &o, true);
	CHECK(c.enables == 2 && c.pref_on);

	// A second EXTERNAL weaver (a segment DP next to the window's own DP).
	external_created(&c, &o);
	CHECK(c.enables == 2 && o.external_weavers == 2); // already on from us: no call
	external_destroyed(&c, &o);
	CHECK(c.disables == 0 && c.pref_on); // one still weaving

	external_destroyed(&c, &o);
	CHECK(c.disables == 1 && !c.pref_on);
	CHECK(o.external_weavers == 0);
	// A release is not a 2D wish: nothing to re-apply to a later context ...
	CHECK(o.last_sent == LEIA_LENS_REQ_NONE);
	// ... and the next session's EXTERNAL weaver turns the lens back on.
	external_created(&c, &o);
	CHECK(c.enables == 3 && c.pref_on);
	external_destroyed(&c, &o);
	CHECK(c.disables == 2);
}

/* With an EXTERNAL weaver alive a 3D wish is sent even before any 2D. */
static void
test_external_weaver_3d_request_is_sent(void)
{
	struct leia_lens_owner o = {0};
	o.external_weavers = 1; // created while the enable failed (not committed)
	CHECK(leia_lens_owner_on_request(&o, true) == LEIA_LENS_ACTION_ENABLE);
}

/* An app 2D wish survives a new EXTERNAL weaver; the 3D request restores it. */
static void
test_external_weaver_respects_2d(void)
{
	struct leia_lens_owner o = {0};
	struct fake_ctx c;
	new_context(&c, &o);
	external_created(&c, &o);
	request(&c, &o, false); // V toggle
	CHECK(c.disables == 1 && !c.pref_on);

	external_created(&c, &o); // a segment DP comes up mid-2D
	CHECK(c.enables == 1 && !c.pref_on);

	request(&c, &o, true);
	CHECK(c.enables == 2 && c.pref_on);

	// While the app is in 2D at teardown, the release has nothing to do.
	request(&c, &o, false);
	external_destroyed(&c, &o);
	external_destroyed(&c, &o);
	CHECK(c.disables == 2);
	CHECK(o.last_sent == LEIA_LENS_REQ_2D);
}

/* Review 4: the last EXTERNAL weaver dies after SRService invalidated the
 * context, so srLensDisable fails on the dead lens. The release is recorded
 * anyway, so the NEXT context does not re-apply ENABLE with no weaver alive. */
static void
test_failed_release_is_still_recorded(void)
{
	struct leia_lens_owner o = {0};
	struct fake_ctx c;
	new_context(&c, &o);
	external_created(&c, &o);
	CHECK(o.last_sent == LEIA_LENS_REQ_3D);

	// SRService restarts: the context is invalid, the disable fails.
	CHECK(leia_lens_owner_on_external_weaver_destroyed(&o) == LEIA_LENS_ACTION_DISABLE);
	leia_lens_owner_commit_release(&o); // recorded despite the failure
	CHECK(o.external_weavers == 0 && o.last_sent == LEIA_LENS_REQ_NONE);

	// The replacement context gets nothing re-applied: the lens stays off.
	new_context(&c, &o);
	CHECK(c.enables == 0 && c.disables == 0 && !c.app_owns);
}

/*
 *
 * The vote table: several display processors, one SR context, one lens.
 *
 */

/* Instance identities: any distinct pointers. */
static int g_dp_a, g_dp_b, g_dp_c, g_dp_d;
#define DP_A ((const void *)&g_dp_a)
#define DP_B ((const void *)&g_dp_b)
#define DP_C ((const void *)&g_dp_c)
#define DP_D ((const void *)&g_dp_d)

/* What leiasr_lnx_request_display_mode / leiasr_lnx_set_zone_mask_wish do:
 * send, then on success commit the action and record the vote. */
static void
vote(struct fake_ctx *c, struct leia_lens_owner *o, const void *id, bool want_3d)
{
	fake_send(c, o, leia_lens_owner_on_vote(o, id, want_3d));
	CHECK(leia_lens_owner_record_vote(o, id, want_3d));
}

static void
mask(struct fake_ctx *c, struct leia_lens_owner *o, const void *id, bool mask_has_3d)
{
	fake_send(c, o, leia_lens_owner_on_zone_mask(o, id, mask_has_3d));
	CHECK(leia_lens_owner_record_vote(o, id, mask_has_3d));
}

/* What leiasr_lnx_destroy does for the vote. */
static void
gone(struct fake_ctx *c, struct leia_lens_owner *o, const void *id)
{
	fake_send(c, o, leia_lens_owner_on_voter_gone(o, id));
}

/* Rule: the lens is ON while at least one live instance votes 3D (the bug: one
 * window's 2D turned the lens off under all four). */
static void
test_votes_n_instances(void)
{
	struct leia_lens_owner o = {0};
	struct fake_ctx c;
	new_context(&c, &o);
	// Four woven windows begin their sessions (3D, delegated: no call).
	vote(&c, &o, DP_A, true);
	vote(&c, &o, DP_B, true);
	vote(&c, &o, DP_C, true);
	vote(&c, &o, DP_D, true);
	CHECK(c.enables == 0 && c.disables == 0 && !c.app_owns);
	fake_weaver_vote(&c, true); // first woven frame
	CHECK(c.pref_on);

	// One window asks for 2D: the others still want 3D, so no 2D is sent and
	// the weaver keeps the lens (no ownership taken for nothing).
	vote(&c, &o, DP_B, false);
	CHECK(c.disables == 0 && c.pref_on && !c.app_owns);
	CHECK(leia_lens_owner_combined(&o) == LEIA_LENS_VOTE_3D);
	CHECK(leia_lens_owner_count_3d(&o) == 3);
	CHECK(leia_lens_owner_vote_of(&o, DP_B) == LEIA_LENS_VOTE_2D);
	CHECK(leia_lens_owner_vote_of(&o, DP_A) == LEIA_LENS_VOTE_3D);

	// All four in 2D: the last 3D vote withdrawn turns the lens off.
	vote(&c, &o, DP_A, false);
	vote(&c, &o, DP_C, false);
	CHECK(c.disables == 0 && c.pref_on);
	vote(&c, &o, DP_D, false);
	CHECK(c.disables == 1 && !c.pref_on && c.app_owns);

	// One back to 3D: lens on (sent: the context is ours now).
	vote(&c, &o, DP_C, true);
	CHECK(c.enables == 1 && c.pref_on);
	// Another asking 2D while C wants 3D: lens stays on.
	vote(&c, &o, DP_A, false);
	CHECK(c.pref_on && c.disables == 1);
	vote(&c, &o, DP_C, false);
	CHECK(!c.pref_on && c.disables == 2);
}

/* Rule: a destroyed instance loses its vote, whatever it was. */
static void
test_destroy_loses_vote(void)
{
	struct leia_lens_owner o = {0};
	struct fake_ctx c;
	new_context(&c, &o);
	vote(&c, &o, DP_A, false); // A takes ownership with 2D
	CHECK(c.disables == 1 && !c.pref_on);
	vote(&c, &o, DP_B, true);  // B wants 3D: lens on
	CHECK(c.enables == 1 && c.pref_on);

	// B (the only 3D) closes: A's 2D decides, lens off.
	gone(&c, &o, DP_B);
	CHECK(c.disables == 2 && !c.pref_on);
	CHECK(o.last_sent == LEIA_LENS_REQ_2D);

	// A 3D voter closing while another 3D remains changes nothing.
	vote(&c, &o, DP_B, true);
	vote(&c, &o, DP_C, true);
	const int e = c.enables, d = c.disables;
	gone(&c, &o, DP_C);
	CHECK(c.enables == e && c.disables == d && c.pref_on);

	// A 2D voter that was overruled closing changes nothing.
	gone(&c, &o, DP_A);
	CHECK(c.enables == e && c.disables == d && c.pref_on);

	// A 2D voter closes while a 3D voter that was delegated (weaver-owned) remains.
	struct leia_lens_owner o2 = {0};
	struct fake_ctx c2;
	new_context(&c2, &o2);
	vote(&c2, &o2, DP_A, true); // delegated
	vote(&c2, &o2, DP_B, false); // overruled, delegated: no call
	CHECK(c2.enables == 0 && c2.disables == 0);
	gone(&c2, &o2, DP_B);
	CHECK(c2.enables == 0 && c2.disables == 0 && !c2.app_owns); // still the weaver's
	// ... and the other way: the delegated 3D closes, the 2D voter now decides.
	vote(&c2, &o2, DP_B, false);
	gone(&c2, &o2, DP_A);
	CHECK(c2.disables == 1 && c2.app_owns && o2.last_sent == LEIA_LENS_REQ_2D);
}

/* Rule: an instance that never voted counts as nothing, alive or destroyed. */
static void
test_never_voted_is_nothing(void)
{
	struct leia_lens_owner o = {0};
	struct fake_ctx c;
	new_context(&c, &o);
	vote(&c, &o, DP_A, false);
	CHECK(c.disables == 1);
	// B exists (window created) but never voted: A's 2D stands, no call.
	CHECK(leia_lens_owner_combined(&o) == LEIA_LENS_VOTE_2D);
	gone(&c, &o, DP_B); // B destroyed without voting: nothing
	CHECK(c.enables == 0 && c.disables == 1);

	vote(&c, &o, DP_A, true);
	CHECK(c.enables == 1);
	gone(&c, &o, DP_C);
	CHECK(c.enables == 1 && c.disables == 1 && c.pref_on);

	// The only voter closes while B (never voted) is still open: B does not
	// count as 2D, so nothing is sent and the lens stays as it was ...
	gone(&c, &o, DP_A);
	CHECK(c.enables == 1 && c.disables == 1 && c.pref_on);
	CHECK(leia_lens_owner_combined(&o) == LEIA_LENS_VOTE_NONE);
	// ... and a new context re-applies the last request, as before.
	new_context(&c, &o);
	CHECK(c.enables == 1 && c.disables == 0 && c.pref_on);

	// Even while the lens lags the votes (a failed send), a never-voter's
	// close makes no call.
	vote(&c, &o, DP_A, true);
	vote(&c, &o, DP_B, false);
	CHECK(leia_lens_owner_on_voter_gone(&o, DP_A) == LEIA_LENS_ACTION_DISABLE); // (fails: no commit)
	const int e = c.enables, d = c.disables;
	gone(&c, &o, DP_C);
	CHECK(c.enables == e && c.disables == d);
}

/* Rule: a new SR context gets the COMBINED vote, not the last vote. */
static void
test_reapply_sends_combined(void)
{
	struct leia_lens_owner o = {0};
	struct fake_ctx c;
	new_context(&c, &o);
	vote(&c, &o, DP_A, false); // ownership
	vote(&c, &o, DP_A, true);
	vote(&c, &o, DP_B, false); // the LAST vote is 2D, but A still wants 3D
	CHECK(c.pref_on);
	new_context(&c, &o);
	CHECK(c.enables == 1 && c.disables == 0 && c.pref_on);

	// The combined vote moved without a successful send (the disable on A's
	// close failed): the new context gets the combined 2D, not the 3D last sent.
	CHECK(leia_lens_owner_on_voter_gone(&o, DP_A) == LEIA_LENS_ACTION_DISABLE);
	// (srLensDisable failed: no commit)
	CHECK(o.last_sent == LEIA_LENS_REQ_3D);
	new_context(&c, &o);
	CHECK(c.disables == 1 && c.enables == 0 && !c.pref_on);

	// No live vote left: the last request sent is re-applied, as before.
	gone(&c, &o, DP_B);
	new_context(&c, &o);
	CHECK(c.disables == 1 && !c.pref_on);
}

/* Rule: with ONE instance, every call sequence gives exactly the old answers.
 * Replays every sequence of up to 6 steps over {3D, 2D, new context, EXTERNAL
 * created, EXTERNAL destroyed, failed 2D, failed 3D} through the old
 * single-wish API and the vote API side by side, comparing each action and the
 * state after it. The instance closing is checked at every point too. */
enum step
{
	STEP_3D,
	STEP_2D,
	STEP_NEW_CTX,
	STEP_EXT_CREATED,
	STEP_EXT_DESTROYED,
	STEP_FAIL_2D,
	STEP_FAIL_3D,
	STEP_COUNT,
};

static bool
same_state(const struct leia_lens_owner *a, const struct leia_lens_owner *b)
{
	return a->last_sent == b->last_sent && a->ctx_app_owned == b->ctx_app_owned &&
	       a->external_weavers == b->external_weavers;
}

static int g_single_mismatches;

static void
single_step(struct leia_lens_owner *old_o, struct leia_lens_owner *new_o, enum step s)
{
	enum leia_lens_action a_old = LEIA_LENS_ACTION_NONE, a_new = LEIA_LENS_ACTION_NONE;
	switch (s) {
	case STEP_3D:
	case STEP_2D:
	case STEP_FAIL_2D:
	case STEP_FAIL_3D: {
		const bool want = s == STEP_3D || s == STEP_FAIL_3D;
		const bool fails = s == STEP_FAIL_2D || s == STEP_FAIL_3D;
		a_old = leia_lens_owner_on_request(old_o, want);
		a_new = leia_lens_owner_on_vote(new_o, DP_A, want);
		// A NONE action "succeeds" (no call); a real call may fail.
		if (!(fails && a_old != LEIA_LENS_ACTION_NONE)) {
			leia_lens_owner_commit(old_o, a_old);
		}
		if (!(fails && a_new != LEIA_LENS_ACTION_NONE)) {
			leia_lens_owner_commit(new_o, a_new);
			leia_lens_owner_record_vote(new_o, DP_A, want);
		}
		break;
	}
	case STEP_NEW_CTX:
		a_old = leia_lens_owner_on_new_context(old_o);
		a_new = leia_lens_owner_on_new_context(new_o);
		leia_lens_owner_commit(old_o, a_old);
		leia_lens_owner_commit(new_o, a_new);
		break;
	case STEP_EXT_CREATED:
		a_old = leia_lens_owner_on_external_weaver_created(old_o);
		a_new = leia_lens_owner_on_external_weaver_created(new_o);
		leia_lens_owner_commit(old_o, a_old);
		leia_lens_owner_commit(new_o, a_new);
		break;
	case STEP_EXT_DESTROYED:
		a_old = leia_lens_owner_on_external_weaver_destroyed(old_o);
		a_new = leia_lens_owner_on_external_weaver_destroyed(new_o);
		if (a_old == LEIA_LENS_ACTION_DISABLE) {
			leia_lens_owner_commit_release(old_o);
		}
		if (a_new == LEIA_LENS_ACTION_DISABLE) {
			leia_lens_owner_commit_release(new_o);
		}
		break;
	default: break;
	}
	if (a_old != a_new || !same_state(old_o, new_o)) {
		g_single_mismatches++;
	}
}

static void
single_walk(const struct leia_lens_owner *old_o, const struct leia_lens_owner *new_o, int depth)
{
	// The one instance closing here must make no call (the old code made none),
	// and what follows must still match: the re-apply, an EXTERNAL release.
	{
		struct leia_lens_owner o1 = *old_o, n1 = *new_o;
		if (leia_lens_owner_on_voter_gone(&n1, DP_A) != LEIA_LENS_ACTION_NONE) {
			g_single_mismatches++;
		}
		single_step(&o1, &n1, STEP_EXT_DESTROYED);
		single_step(&o1, &n1, STEP_NEW_CTX);
	}
	if (depth == 0) {
		return;
	}
	for (int s = 0; s < STEP_COUNT; s++) {
		struct leia_lens_owner o1 = *old_o, n1 = *new_o;
		single_step(&o1, &n1, (enum step)s);
		single_walk(&o1, &n1, depth - 1);
	}
}

static void
test_single_instance_unchanged(void)
{
	struct leia_lens_owner old_o = {0}, new_o = {0};
	g_single_mismatches = 0;
	single_walk(&old_o, &new_o, 6);
	CHECK(g_single_mismatches == 0);
	if (g_single_mismatches != 0) {
		fprintf(stderr, "  single-instance mismatches: %d\n", g_single_mismatches);
	}
}

/* Rule: a zone mask and a request are the same vote of an instance. */
static void
test_mask_and_request_one_table(void)
{
	struct leia_lens_owner o = {0};
	struct fake_ctx c;
	new_context(&c, &o);
	vote(&c, &o, DP_A, false); // ownership, lens off
	CHECK(c.disables == 1);

	// B's mask has 3D pixels: lens on.
	mask(&c, &o, DP_B, true);
	CHECK(c.enables == 1 && c.pref_on);
	// A request 2D from another instance does not override B's mask ...
	vote(&c, &o, DP_C, false);
	CHECK(c.pref_on);
	// ... nor does another instance's empty mask.
	mask(&c, &o, DP_A, false);
	CHECK(c.pref_on && c.disables == 1);
	// B turns 3D off by request: that withdraws its mask's 3D too (one vote).
	vote(&c, &o, DP_B, false);
	CHECK(!c.pref_on);
	CHECK(leia_lens_owner_combined(&o) == LEIA_LENS_VOTE_2D);

	// B asks 3D by request, then its mask goes empty: the empty mask is 2D.
	vote(&c, &o, DP_B, true);
	CHECK(c.pref_on);
	mask(&c, &o, DP_B, false);
	CHECK(!c.pref_on);

	// A's mask 3D + B's request 3D, B closes: A's mask keeps the lens on.
	mask(&c, &o, DP_A, true);
	vote(&c, &o, DP_B, true);
	CHECK(c.pref_on);
	gone(&c, &o, DP_B);
	CHECK(c.pref_on);
	gone(&c, &o, DP_A); // C's earlier 2D request now decides
	CHECK(!c.pref_on);
	const int e = c.enables, d = c.disables;
	gone(&c, &o, DP_C); // last vote gone: no call by itself (as before)
	CHECK(c.enables == e && c.disables == d && !c.pref_on);
}

/* The table reuses a closed instance's slot and refuses past its size. */
static void
test_table_capacity(void)
{
	struct leia_lens_owner o = {0};
	static int ids[LEIA_LENS_MAX_VOTERS + 1];
	for (int i = 0; i < LEIA_LENS_MAX_VOTERS; i++) {
		CHECK(leia_lens_owner_record_vote(&o, &ids[i], false));
	}
	CHECK(!leia_lens_owner_record_vote(&o, &ids[LEIA_LENS_MAX_VOTERS], true));
	CHECK(leia_lens_owner_combined(&o) == LEIA_LENS_VOTE_2D);
	(void)leia_lens_owner_on_voter_gone(&o, &ids[3]);
	CHECK(leia_lens_owner_record_vote(&o, &ids[LEIA_LENS_MAX_VOTERS], true));
	CHECK(leia_lens_owner_combined(&o) == LEIA_LENS_VOTE_3D);
}

/*
 * The DP's mask vote (struct leia_zone_wish + struct leia_zone_reads): what
 * leia_lnx_dp_publish_local_zone_mask / the collection in process_atlas /
 * _clear_local_zone_mask / _request_display_mode do, replayed against the #705
 * table (runtime #3172: an all-zero mask = no 3D area, a clear = back to the
 * display mode).
 */
static void
dp_apply(struct fake_ctx *c, struct leia_lens_owner *o, const void *id, enum leia_zone_cast k)
{
	switch (k) {
	case LEIA_ZONE_CAST_2D: mask(c, o, id, false); break;
	case LEIA_ZONE_CAST_3D: mask(c, o, id, true); break;
	case LEIA_ZONE_CAST_WITHDRAW: gone(c, o, id); break; // leiasr_lnx_zone_clear(-1), no hold
	default: break;
	}
}

/* A collected read of the newest generation: @p nonzero = a non-zero cell. */
static void
dp_result(struct fake_ctx *c, struct leia_lens_owner *o, struct leia_zone_wish *z, const void *id, bool nonzero)
{
	const enum leia_zone_cast k = leia_zone_wish_on_result(z, nonzero);
	dp_apply(c, o, id, k);
	if (k != LEIA_ZONE_CAST_NONE) {
		leia_zone_wish_record_mask(z, nonzero, true);
	}
}

/* process_atlas (or a later publish) finds slot @p slot's fence signalled. */
static void
dp_collect(struct fake_ctx *c,
           struct leia_lens_owner *o,
           struct leia_zone_wish *z,
           struct leia_zone_reads *r,
           const void *id,
           int slot,
           bool nonzero)
{
	if (leia_zone_reads_on_done(r, slot)) {
		dp_result(c, o, z, id, nonzero);
	}
}

/* A publish whose read is started; returns the slot (or -1). */
static int
dp_publish_start(struct leia_zone_reads *r, uint64_t seq)
{
	(void)leia_zone_reads_on_publish(r, seq); // mark older reads stale
	const int s = leia_zone_reads_on_publish(r, seq);
	if (s >= 0) {
		leia_zone_reads_started(r, s, true);
	}
	return s;
}

/* A publish whose read finishes before the next call. */
static void
dp_publish(struct fake_ctx *c,
           struct leia_lens_owner *o,
           struct leia_zone_wish *z,
           struct leia_zone_reads *r,
           const void *id,
           uint64_t seq,
           bool nonzero)
{
	const int s = dp_publish_start(r, seq);
	if (s >= 0) {
		dp_collect(c, o, z, r, id, s, nonzero);
	}
}

static void
dp_clear(struct fake_ctx *c, struct leia_lens_owner *o, struct leia_zone_wish *z, struct leia_zone_reads *r,
         const void *id)
{
	leia_zone_reads_on_clear(r);
	const enum leia_zone_cast k = leia_zone_wish_on_clear(z);
	dp_apply(c, o, id, k);
	leia_zone_wish_record_clear(z, true);
}

static void
dp_mode(struct fake_ctx *c, struct leia_lens_owner *o, struct leia_zone_wish *z, const void *id, bool want_3d)
{
	leia_zone_wish_on_mode_request(z, want_3d);
	vote(c, o, id, want_3d);
}

/* Rule: a result votes its content on an edge; a clear goes back to the mode,
 * or withdraws the vote when no mode was requested; a failed call is retried. */
static void
test_zone_wish_gate(void)
{
	struct leia_zone_wish z = {0};
	CHECK(leia_zone_wish_on_clear(&z) == LEIA_ZONE_CAST_NONE); // the mask never voted
	CHECK(leia_zone_wish_on_result(&z, true) == LEIA_ZONE_CAST_3D);
	leia_zone_wish_record_mask(&z, true, false); // the call failed ...
	CHECK(leia_zone_wish_on_result(&z, true) == LEIA_ZONE_CAST_3D); // ... so it casts again
	leia_zone_wish_record_mask(&z, true, true);
	CHECK(leia_zone_wish_on_result(&z, true) == LEIA_ZONE_CAST_NONE); // same verdict: nothing
	CHECK(leia_zone_wish_on_result(&z, false) == LEIA_ZONE_CAST_2D);  // all-zero mask: 2D
	leia_zone_wish_record_mask(&z, false, true);
	CHECK(leia_zone_wish_on_result(&z, false) == LEIA_ZONE_CAST_NONE);

	// A clear with no mode ever requested: the vote is withdrawn, not 2D.
	CHECK(leia_zone_wish_on_clear(&z) == LEIA_ZONE_CAST_WITHDRAW);
	leia_zone_wish_record_clear(&z, false); // failed: retried at the next clear
	CHECK(leia_zone_wish_on_clear(&z) == LEIA_ZONE_CAST_WITHDRAW);
	leia_zone_wish_record_clear(&z, true);
	CHECK(leia_zone_wish_on_clear(&z) == LEIA_ZONE_CAST_NONE);

	// A mode request replaces the mask's vote; the next result casts again
	// even with the old verdict (the newer statement).
	CHECK(leia_zone_wish_on_result(&z, true) == LEIA_ZONE_CAST_3D);
	leia_zone_wish_record_mask(&z, true, true);
	leia_zone_wish_on_mode_request(&z, true);
	CHECK(leia_zone_wish_on_clear(&z) == LEIA_ZONE_CAST_NONE); // the table holds the mode already
	CHECK(leia_zone_wish_on_result(&z, true) == LEIA_ZONE_CAST_3D);
	leia_zone_wish_record_mask(&z, true, true);
	CHECK(leia_zone_wish_on_clear(&z) == LEIA_ZONE_CAST_NONE); // mode 3D = mask 3D
	leia_zone_wish_record_clear(&z, true);

	// In a 3D mode, an empty mask then a clear: back to 3D.
	CHECK(leia_zone_wish_on_result(&z, false) == LEIA_ZONE_CAST_2D);
	leia_zone_wish_record_mask(&z, false, true);
	CHECK(leia_zone_wish_on_clear(&z) == LEIA_ZONE_CAST_3D);
	leia_zone_wish_record_clear(&z, true);

	// In a 2D mode, a 3D mask then a clear: back to 2D.
	leia_zone_wish_on_mode_request(&z, false);
	CHECK(leia_zone_wish_on_result(&z, true) == LEIA_ZONE_CAST_3D);
	leia_zone_wish_record_mask(&z, true, true);
	CHECK(leia_zone_wish_on_clear(&z) == LEIA_ZONE_CAST_2D);
}

/* Rule: one read per generation; newer wins; a read that could not start is
 * retried at the next publish; a clear drops the reads in flight. */
static void
test_zone_reads_slots(void)
{
	struct leia_zone_reads r = {0};

	// Same generation: one read only.
	int a = dp_publish_start(&r, 1);
	CHECK(a >= 0);
	CHECK(dp_publish_start(&r, 1) == -1); // a drag republish: no new read
	CHECK(leia_zone_reads_any_busy(&r));
	CHECK(leia_zone_reads_on_done(&r, a)); // current: cast it
	CHECK(!leia_zone_reads_any_busy(&r));
	CHECK(dp_publish_start(&r, 1) == -1); // already read
	CHECK(!leia_zone_reads_on_done(&r, a)); // not busy any more: nothing

	// Newer wins over a pending read, whichever finishes first.
	a = dp_publish_start(&r, 5);
	int b = dp_publish_start(&r, 6);
	CHECK(a >= 0 && b >= 0 && a != b);
	CHECK(!leia_zone_reads_on_done(&r, a)); // generation 5: stale
	CHECK(leia_zone_reads_on_done(&r, b));  // generation 6: cast
	a = dp_publish_start(&r, 7);
	b = dp_publish_start(&r, 8);
	CHECK(leia_zone_reads_on_done(&r, b));  // 8 first: cast
	CHECK(!leia_zone_reads_on_done(&r, a)); // 7 later: stale, never casts over 8

	// Every slot busy: the generation is owed, read at the next publish of it.
	a = dp_publish_start(&r, 10);
	b = dp_publish_start(&r, 11);
	CHECK(dp_publish_start(&r, 12) == -1);
	CHECK(!r.started);
	CHECK(!leia_zone_reads_on_done(&r, a));
	CHECK(!leia_zone_reads_on_done(&r, b));
	a = dp_publish_start(&r, 12); // the runtime republishes generation 12
	CHECK(a >= 0);
	CHECK(leia_zone_reads_on_done(&r, a));

	// A submit that failed is retried at the next publish of the generation.
	int s = leia_zone_reads_on_publish(&r, 20);
	CHECK(s >= 0);
	leia_zone_reads_started(&r, s, false);
	CHECK(leia_zone_reads_on_publish(&r, 20) >= 0);

	// A clear drops the read in flight and forgets the generation.
	a = dp_publish_start(&r, 30);
	CHECK(a >= 0);
	leia_zone_reads_on_clear(&r);
	CHECK(!leia_zone_reads_on_done(&r, a));
	CHECK(dp_publish_start(&r, 30) >= 0); // the same generation is read again
}

/* The window-object path of the multi-window engine: no request_display_mode,
 * only mask publish / clear. The lens must follow the mask CONTENT. */
static void
test_zone_wish_drives_the_table(void)
{
	struct leia_lens_owner o = {0};
	struct fake_ctx c;
	struct leia_zone_wish za = {0}, zb = {0}, zc = {0};
	struct leia_zone_reads ra = {0}, rb = {0}, rc = {0};
	new_context(&c, &o);
	vote(&c, &o, DP_B, false); // another instance asked 2D: lens off, ours
	CHECK(c.disables == 1 && !c.pref_on);

	// A's mask has a 3D area: lens on, though B still votes 2D.
	dp_publish(&c, &o, &za, &ra, DP_A, 7, true);
	CHECK(c.pref_on && c.enables == 1);
	const int e = c.enables;
	dp_publish(&c, &o, &za, &ra, DP_A, 7, true); // republish, same content: no read, no call
	CHECK(c.enables == e);

	// The DS1 bug: every window declares no 3D area, the runtime publishes an
	// ALL-ZERO mask (a new generation). Lens off -- it used to stay 3D.
	dp_publish(&c, &o, &za, &ra, DP_A, 8, false);
	CHECK(!c.pref_on && leia_lens_owner_combined(&o) == LEIA_LENS_VOTE_2D);

	// A 3D area again; then the carrier moves to C: C publishes BEFORE A is
	// cleared, and A's clear withdraws its vote (A never asked a mode).
	dp_publish(&c, &o, &za, &ra, DP_A, 9, true);
	CHECK(c.pref_on);
	dp_publish(&c, &o, &zc, &rc, DP_C, 9, true);
	dp_clear(&c, &o, &za, &ra, DP_A);
	CHECK(c.pref_on && leia_lens_owner_vote_of(&o, DP_A) == LEIA_LENS_VOTE_NONE);
	// C's screen loses its last 3D area: B's 2D and C's 2D: off.
	dp_publish(&c, &o, &zc, &rc, DP_C, 10, false);
	CHECK(!c.pref_on);

	// B never published: its clear changes nothing and sends nothing.
	const int d = c.disables;
	dp_clear(&c, &o, &zb, &rb, DP_B);
	CHECK(c.disables == d && leia_lens_owner_vote_of(&o, DP_B) == LEIA_LENS_VOTE_2D);

	// C asks 2D by request (one vote), then new mask content with a 3D area:
	// the newer statement wins.
	dp_mode(&c, &o, &zc, DP_C, false);
	dp_publish(&c, &o, &zc, &rc, DP_C, 11, true);
	CHECK(c.pref_on);

	// C closes with its mask up: B's 2D decides.
	gone(&c, &o, DP_C);
	CHECK(!c.pref_on);
}

/* A screen that starts with zero areas: the first publish is all-zero, and it
 * is a 2D vote (it takes the lens, like any 2D). */
static void
test_zone_first_publish_empty(void)
{
	struct leia_lens_owner o = {0};
	struct fake_ctx c;
	struct leia_zone_wish z = {0};
	struct leia_zone_reads r = {0};
	new_context(&c, &o);
	fake_weaver_vote(&c, true); // the weaver lit the lens at its first frame
	dp_publish(&c, &o, &z, &r, DP_A, 1, false);
	CHECK(c.disables == 1 && !c.pref_on);
	dp_publish(&c, &o, &z, &r, DP_A, 2, true); // a 3D area appears
	CHECK(c.enables == 1 && c.pref_on);
}

/* The in-process app: a 3D mode, a mask that goes empty, then the mask is
 * destroyed. The clear hands the lens back to the mode: 3D. */
static void
test_zone_clear_back_to_mode(void)
{
	struct leia_lens_owner o = {0};
	struct fake_ctx c;
	struct leia_zone_wish z = {0};
	struct leia_zone_reads r = {0};
	new_context(&c, &o);
	dp_mode(&c, &o, &z, DP_A, false); // ownership
	dp_mode(&c, &o, &z, DP_A, true);  // the app's 3D mode
	CHECK(c.pref_on);
	dp_publish(&c, &o, &z, &r, DP_A, 1, false); // empty mask: 2D
	CHECK(!c.pref_on);
	dp_clear(&c, &o, &z, &r, DP_A); // mask destroyed: back to the 3D mode
	CHECK(c.pref_on && leia_lens_owner_vote_of(&o, DP_A) == LEIA_LENS_VOTE_3D);

	// And a 3D mask in a 2D mode: back to 2D.
	dp_mode(&c, &o, &z, DP_A, false);
	dp_publish(&c, &o, &z, &r, DP_A, 2, true);
	CHECK(c.pref_on);
	dp_clear(&c, &o, &z, &r, DP_A);
	CHECK(!c.pref_on);
}

/* The last publish is all-zero and no publish follows it: its read, started in
 * the publish, is collected by process_atlas, and the older read still in
 * flight never casts over it. */
static void
test_zone_empty_last_publish_collected(void)
{
	struct leia_lens_owner o = {0};
	struct fake_ctx c;
	struct leia_zone_wish z = {0};
	struct leia_zone_reads r = {0};
	new_context(&c, &o);
	vote(&c, &o, DP_B, false); // lens ours, off
	dp_publish(&c, &o, &z, &r, DP_A, 2, true);
	CHECK(c.pref_on);

	const int s3 = dp_publish_start(&r, 3); // still a 3D area (read in flight)
	const int s4 = dp_publish_start(&r, 4); // the last 3D area gone: all-zero
	CHECK(s3 >= 0 && s4 >= 0);
	CHECK(c.pref_on); // nothing collected yet: the vote stands
	// No further publish. process_atlas polls:
	dp_collect(&c, &o, &z, &r, DP_A, s3, true); // stale: dropped
	CHECK(c.pref_on);
	dp_collect(&c, &o, &z, &r, DP_A, s4, false); // collected: 2D
	CHECK(!c.pref_on && leia_lens_owner_vote_of(&o, DP_A) == LEIA_LENS_VOTE_2D);
}

/* A newer generation wins over a read still pending, also when the older read
 * finishes LAST. */
static void
test_zone_newer_seq_wins(void)
{
	struct leia_lens_owner o = {0};
	struct fake_ctx c;
	struct leia_zone_wish z = {0};
	struct leia_zone_reads r = {0};
	new_context(&c, &o);
	vote(&c, &o, DP_B, false);
	const int s5 = dp_publish_start(&r, 5); // a 3D area
	const int s6 = dp_publish_start(&r, 6); // empty
	dp_collect(&c, &o, &z, &r, DP_A, s6, false);
	const int e = c.enables;
	dp_collect(&c, &o, &z, &r, DP_A, s5, true); // finishes last: dropped
	CHECK(c.enables == e && !c.pref_on);
	CHECK(leia_lens_owner_vote_of(&o, DP_A) == LEIA_LENS_VOTE_2D);
}

/*
 * Make before break across instances: what leiasr_lnx_zone_clear /
 * _zone_read_started / _zone_read_done / _zone_tick / leiasr_lnx_destroy do
 * with the hold table, replayed with an explicit clock.
 */
struct hold_env
{
	struct fake_ctx c;
	struct leia_lens_owner o;
	struct leia_lens_readers rs;
	struct leia_lens_holds hs;
	uint64_t now;
};

static void
he_apply_due(struct hold_env *e)
{
	const void *id = NULL;
	enum leia_lens_vote to = LEIA_LENS_VOTE_NONE;
	while (leia_lens_hold_take_due(&e->hs, &e->rs, e->now, &id, &to)) {
		if (to == LEIA_LENS_VOTE_NONE) {
			gone(&e->c, &e->o, id);
		} else {
			mask(&e->c, &e->o, id, to == LEIA_LENS_VOTE_3D);
		}
	}
}

/* leiasr_lnx_zone_clear: to = NONE withdraws. Returns true when held. */
static bool
he_clear(struct hold_env *e, const void *id, enum leia_lens_vote to)
{
	(void)leia_lens_hold_cancel(&e->hs, id);
	if (leia_lens_hold_needed(&e->o, &e->rs, id, to) &&
	    leia_lens_hold_add(&e->hs, id, to, e->now + LEIA_LENS_HOLD_NS)) {
		return true;
	}
	if (to == LEIA_LENS_VOTE_NONE) {
		gone(&e->c, &e->o, id);
	} else {
		mask(&e->c, &e->o, id, to == LEIA_LENS_VOTE_3D);
	}
	he_apply_due(e);
	return false;
}

/* A collected read: cast first, then count it done (DP order). */
static void
he_read_done(struct hold_env *e, const void *id, bool cast, bool nonzero)
{
	if (cast) {
		(void)leia_lens_hold_cancel(&e->hs, id); // a newer vote of id
		mask(&e->c, &e->o, id, nonzero);
	}
	leia_lens_readers_done(&e->rs, id);
	he_apply_due(e);
}

static void
he_init(struct hold_env *e)
{
	*e = (struct hold_env){0};
	new_context(&e->c, &e->o);
	e->now = 1000000000ull;
}

/* Rule: on a carrier change the lens never goes off between the old carrier's
 * clear and the new carrier's first collected result. */
static void
test_hold_carrier_change_no_flip(void)
{
	struct hold_env e;
	he_init(&e);
	vote(&e.c, &e.o, DP_B, false); // another window asked 2D: the lens is ours
	mask(&e.c, &e.o, DP_A, true);  // A carries a mask with a 3D area: on
	CHECK(e.c.pref_on);
	const int d0 = e.c.disables;

	// The runtime: C publishes (read submitted), THEN A is cleared.
	leia_lens_readers_started(&e.rs, DP_C);
	CHECK(he_clear(&e, DP_A, LEIA_LENS_VOTE_NONE)); // held
	CHECK(e.c.pref_on && e.c.disables == d0);
	e.now += 16000000ull; // a frame: still in flight, still held
	he_apply_due(&e);
	CHECK(e.c.pref_on && e.c.disables == d0);

	// C's read is collected: its 3D first, then A's withdrawal. No flip.
	he_read_done(&e, DP_C, true, true);
	CHECK(e.c.pref_on && e.c.disables == d0);
	CHECK(leia_lens_owner_vote_of(&e.o, DP_A) == LEIA_LENS_VOTE_NONE);
	CHECK(!leia_lens_hold_any(&e.hs));

	// Same with the old carrier TORN DOWN (window closed): its vote moves to a
	// stand-in identity and is held the same way.
	static char ghost;
	leia_lens_readers_started(&e.rs, DP_D);
	CHECK(leia_lens_hold_needed(&e.o, &e.rs, DP_C, LEIA_LENS_VOTE_NONE));
	CHECK(leia_lens_owner_rekey(&e.o, DP_C, &ghost));
	CHECK(leia_lens_hold_add(&e.hs, &ghost, LEIA_LENS_VOTE_NONE, e.now + LEIA_LENS_HOLD_NS));
	CHECK(e.c.pref_on && e.c.disables == d0);
	he_read_done(&e, DP_D, true, true);
	CHECK(e.c.pref_on && e.c.disables == d0);
	CHECK(leia_lens_owner_vote_of(&e.o, &ghost) == LEIA_LENS_VOTE_NONE);
}

/* Rule: a clear with no other read in flight applies at once; so does one that
 * takes no 3D vote away, and the clearing instance's own reads do not count. */
static void
test_hold_clear_without_reads_applies_at_once(void)
{
	struct hold_env e;
	he_init(&e);
	vote(&e.c, &e.o, DP_B, false);
	mask(&e.c, &e.o, DP_A, true);
	leia_lens_readers_started(&e.rs, DP_A); // A's own read: does not hold A
	CHECK(!he_clear(&e, DP_A, LEIA_LENS_VOTE_NONE));
	CHECK(!e.c.pref_on);

	// A 2D vote taken away (another read in flight): nothing to protect.
	mask(&e.c, &e.o, DP_C, false);
	leia_lens_readers_started(&e.rs, DP_D);
	CHECK(!he_clear(&e, DP_C, LEIA_LENS_VOTE_NONE));
	// A clear back to a 3D mode is never held.
	mask(&e.c, &e.o, DP_C, false);
	CHECK(!he_clear(&e, DP_C, LEIA_LENS_VOTE_3D));
	CHECK(e.c.pref_on);
}

/* Rule: the single-read rule stands with holds in play: the new carrier's one
 * empty result (no publish follows it) is collected and votes 2D, and the held
 * clear is applied after it -- the lens goes off, as the screen asks. */
static void
test_hold_empty_last_mask_votes_2d(void)
{
	struct hold_env e;
	he_init(&e);
	vote(&e.c, &e.o, DP_B, false);
	mask(&e.c, &e.o, DP_A, true);
	leia_lens_readers_started(&e.rs, DP_C); // C carries now; its mask is empty
	CHECK(he_clear(&e, DP_A, LEIA_LENS_VOTE_NONE));
	CHECK(e.c.pref_on);
	he_read_done(&e, DP_C, true, false); // one result, all-zero
	CHECK(!e.c.pref_on && leia_lens_owner_combined(&e.o) == LEIA_LENS_VOTE_2D);
	CHECK(!leia_lens_hold_any(&e.hs));
}

/* Rule: the hold is bounded: a read that is never collected cannot pin the
 * lens past LEIA_LENS_HOLD_NS. A newer vote of the held instance cancels it. */
static void
test_hold_expires(void)
{
	struct hold_env e;
	he_init(&e);
	vote(&e.c, &e.o, DP_B, false);
	mask(&e.c, &e.o, DP_A, true);
	leia_lens_readers_started(&e.rs, DP_C); // stuck: never collected
	CHECK(he_clear(&e, DP_A, LEIA_LENS_VOTE_2D));
	e.now += LEIA_LENS_HOLD_NS - 1;
	he_apply_due(&e);
	CHECK(e.c.pref_on); // not yet
	e.now += 1;
	he_apply_due(&e); // the frame-path tick
	CHECK(!e.c.pref_on && leia_lens_owner_vote_of(&e.o, DP_A) == LEIA_LENS_VOTE_2D);
	CHECK(!leia_lens_hold_any(&e.hs));

	// Cancelled by a newer vote of the held instance: nothing applied later.
	mask(&e.c, &e.o, DP_A, true);
	CHECK(he_clear(&e, DP_A, LEIA_LENS_VOTE_NONE));
	CHECK(leia_lens_hold_cancel(&e.hs, DP_A)); // e.g. a request_display_mode(3D)
	e.now += 2 * LEIA_LENS_HOLD_NS;
	he_apply_due(&e);
	CHECK(e.c.pref_on && leia_lens_owner_vote_of(&e.o, DP_A) == LEIA_LENS_VOTE_3D);
}

/*
 * The collector thread (leia_zone_worker_linux.h) with a fake GPU: a read
 * "finishes" 2 ms after its submit. The DS1 case: after the all-zero publish
 * NOTHING calls the display processor again (no publish, no process_atlas),
 * and the 2D vote must still land within 100 ms.
 */
struct wt_env
{
	pthread_mutex_t lock;
	struct fake_ctx c;
	struct leia_lens_owner o;
	struct leia_zone_wish z;
	struct leia_zone_reads r;
	bool nonzero[LEIA_ZONE_READ_SLOTS];
	uint64_t done_at[LEIA_ZONE_READ_SLOTS];
	int collects;
};

static bool
wt_has_work(void *ctx)
{
	return leia_zone_reads_any_busy(&((struct wt_env *)ctx)->r);
}

static void
wt_prepare(void *ctx)
{
	(void)ctx;
}

static void
wt_wait(void *ctx, uint64_t timeout_ns)
{
	struct wt_env *e = (struct wt_env *)ctx;
	const uint64_t end = leia_zone_worker_now_ns() + timeout_ns;
	for (;;) {
		pthread_mutex_lock(&e->lock);
		bool done = false;
		for (int i = 0; i < LEIA_ZONE_READ_SLOTS; i++) {
			done = done || (e->r.busy[i] && leia_zone_worker_now_ns() >= e->done_at[i]);
		}
		pthread_mutex_unlock(&e->lock);
		if (done || leia_zone_worker_now_ns() >= end) {
			return;
		}
		struct timespec ts = {0, 200000}; // 0.2 ms (a fence wait returns at once)
		nanosleep(&ts, NULL);
	}
}

static void
wt_collect(void *ctx)
{
	struct wt_env *e = (struct wt_env *)ctx;
	for (int i = 0; i < LEIA_ZONE_READ_SLOTS; i++) {
		if (e->r.busy[i] && leia_zone_worker_now_ns() >= e->done_at[i]) {
			e->collects++;
			dp_collect(&e->c, &e->o, &e->z, &e->r, DP_A, i, e->nonzero[i]);
		}
	}
}

/* A publish whose read takes 2 ms on the fake GPU. Lock held. */
static void
wt_publish(struct wt_env *e, struct leia_zone_worker *w, uint64_t seq, bool nonzero)
{
	const int s = dp_publish_start(&e->r, seq);
	CHECK(s >= 0);
	if (s >= 0) {
		e->nonzero[s] = nonzero;
		e->done_at[s] = leia_zone_worker_now_ns() + 2000000ull;
	}
	leia_zone_worker_notify(w);
}

/* Wait (lock NOT held) up to 200 ms for DP_A's vote to become @p want;
 * returns the ms it took, or -1. */
static int
wt_wait_vote(struct wt_env *e, enum leia_lens_vote want)
{
	const uint64_t t0 = leia_zone_worker_now_ns();
	for (;;) {
		pthread_mutex_lock(&e->lock);
		const enum leia_lens_vote v = leia_lens_owner_vote_of(&e->o, DP_A);
		pthread_mutex_unlock(&e->lock);
		const uint64_t dt = leia_zone_worker_now_ns() - t0;
		if (v == want) {
			return (int)(dt / 1000000ull);
		}
		if (dt > 200000000ull) {
			return -1;
		}
		struct timespec ts = {0, 500000};
		nanosleep(&ts, NULL);
	}
}

static void
test_worker_casts_without_later_calls(void)
{
	static struct wt_env e; // the worker thread reads it
	e = (struct wt_env){0};
	pthread_mutex_init(&e.lock, NULL);
	new_context(&e.c, &e.o);
	vote(&e.c, &e.o, DP_B, false); // the lens is ours

	static struct leia_zone_worker w;
	w = (struct leia_zone_worker){
	    .ctx = &e,
	    .has_work = wt_has_work,
	    .prepare = wt_prepare,
	    .wait = wt_wait,
	    .collect = wt_collect,
	};
	CHECK(leia_zone_worker_start(&w, &e.lock));

	// A 3D area: the vote lands without any further call.
	pthread_mutex_lock(&e.lock);
	wt_publish(&e, &w, 1, true);
	pthread_mutex_unlock(&e.lock);
	int ms = wt_wait_vote(&e, LEIA_LENS_VOTE_3D);
	CHECK(ms >= 0 && ms < 100);
	CHECK(e.c.pref_on);

	// The last 3D area goes away: ONE all-zero publish, then nothing at all
	// (no publish, no process_atlas, no get_hardware_3d_state). The 2D vote
	// still lands, within 100 ms.
	pthread_mutex_lock(&e.lock);
	wt_publish(&e, &w, 2, false);
	pthread_mutex_unlock(&e.lock);
	ms = wt_wait_vote(&e, LEIA_LENS_VOTE_2D);
	CHECK(ms >= 0 && ms < 100);
	pthread_mutex_lock(&e.lock);
	CHECK(!e.c.pref_on && e.collects == 2);
	pthread_mutex_unlock(&e.lock);

	// Newer wins with the thread too: 3 (3D) then 4 (empty) back to back.
	pthread_mutex_lock(&e.lock);
	wt_publish(&e, &w, 3, true);
	wt_publish(&e, &w, 4, false);
	pthread_mutex_unlock(&e.lock);
	struct timespec ts = {0, 50000000}; // 50 ms: both collected
	nanosleep(&ts, NULL);
	pthread_mutex_lock(&e.lock);
	CHECK(!e.c.pref_on && leia_lens_owner_vote_of(&e.o, DP_A) == LEIA_LENS_VOTE_2D);
	CHECK(!leia_zone_reads_any_busy(&e.r));
	pthread_mutex_unlock(&e.lock);

	leia_zone_worker_stop(&w);
	CHECK(!w.running);
	pthread_mutex_destroy(&e.lock);
}

/* Rule: while the DP holds the lens off, every instance gives a flat picture;
 * the first 3D vote ends it (and the lens comes back on, sent, not left to the
 * weaver). Votes keep counting while it holds. */
static void
test_holds_2d_follows_the_lens_we_turned_off(void)
{
	struct leia_lens_owner o = {0};
	struct fake_ctx c;
	new_context(&c, &o);
	CHECK(!leia_lens_owner_holds_2d(&o)); // the weaver owns the lens: never held
	vote(&c, &o, DP_A, true);               // delegated 3D: no call
	CHECK(!leia_lens_owner_holds_2d(&o));

	vote(&c, &o, DP_A, false); // the lens goes off: held
	CHECK(!c.pref_on && leia_lens_owner_holds_2d(&o));
	struct leia_zone_wish zb = {0};
	struct leia_zone_reads rb = {0};
	dp_mode(&c, &o, &zb, DP_B, false); // another 2D: still held
	CHECK(leia_lens_owner_holds_2d(&o));

	// A window's mask says 3D: lens on, not held, sent (the context is ours).
	dp_publish(&c, &o, &zb, &rb, DP_B, 1, true);
	CHECK(c.pref_on && !leia_lens_owner_holds_2d(&o));
	// Its mask goes empty: held again.
	dp_publish(&c, &o, &zb, &rb, DP_B, 2, false);
	CHECK(!c.pref_on && leia_lens_owner_holds_2d(&o));
	// 3D again, then cleared: back to B's 2D mode, held.
	dp_publish(&c, &o, &zb, &rb, DP_B, 3, true);
	CHECK(c.pref_on);
	dp_clear(&c, &o, &zb, &rb, DP_B);
	CHECK(!c.pref_on && leia_lens_owner_holds_2d(&o));

	// Every voter gone: no call, the lens stays off, so the hold stays.
	gone(&c, &o, DP_A);
	gone(&c, &o, DP_B);
	CHECK(!c.pref_on && leia_lens_owner_holds_2d(&o));
	// A new instance's 3D request ends it.
	vote(&c, &o, DP_C, true);
	CHECK(c.pref_on && !leia_lens_owner_holds_2d(&o));
	gone(&c, &o, DP_C);

	// A lens released for the last EXTERNAL weaver is not a 2D hold.
	struct leia_lens_owner e = {0};
	new_context(&c, &e);
	external_created(&c, &e);
	external_destroyed(&c, &e);
	CHECK(!c.pref_on && !leia_lens_owner_holds_2d(&e));
}

int
main(void)
{
	test_untoggled_session_leaves_the_weaver_in_charge();
	test_first_2d_takes_ownership_and_3d_is_then_sent();
	test_new_context_reapplies_last_request();
	test_new_context_without_history_stays_weaver_owned();
	test_uncommitted_call_is_not_recorded();
	test_external_weaver_turns_the_lens_on_and_releases_it();
	test_external_weaver_3d_request_is_sent();
	test_external_weaver_respects_2d();
	test_failed_release_is_still_recorded();
	test_votes_n_instances();
	test_destroy_loses_vote();
	test_never_voted_is_nothing();
	test_reapply_sends_combined();
	test_single_instance_unchanged();
	test_mask_and_request_one_table();
	test_table_capacity();
	test_zone_wish_gate();
	test_zone_reads_slots();
	test_zone_wish_drives_the_table();
	test_zone_first_publish_empty();
	test_zone_clear_back_to_mode();
	test_zone_empty_last_publish_collected();
	test_zone_newer_seq_wins();
	test_hold_carrier_change_no_flip();
	test_hold_clear_without_reads_applies_at_once();
	test_hold_empty_last_mask_votes_2d();
	test_hold_expires();
	test_worker_casts_without_later_calls();
	test_holds_2d_follows_the_lens_we_turned_off();
	if (g_failures != 0) {
		fprintf(stderr, "test_lens_owner_linux: %d failure(s)\n", g_failures);
		return EXIT_FAILURE;
	}
	printf("test_lens_owner_linux: all checks passed\n");
	return EXIT_SUCCESS;
}
