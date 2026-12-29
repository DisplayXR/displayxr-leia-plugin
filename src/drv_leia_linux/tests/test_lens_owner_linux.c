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
 * The DP's mask vote (struct leia_zone_wish): what leia_lnx_dp_publish_local_
 * zone_mask / _clear_local_zone_mask do, replayed against the #705 table.
 */
static void
dp_publish(struct fake_ctx *c, struct leia_lens_owner *o, struct leia_zone_wish *z, const void *id, uint64_t seq)
{
	if (leia_zone_wish_on_publish(z, seq)) {
		mask(c, o, id, true);
		leia_zone_wish_record(z, true, seq, true);
	}
}

static void
dp_clear(struct fake_ctx *c, struct leia_lens_owner *o, struct leia_zone_wish *z, const void *id)
{
	if (leia_zone_wish_on_clear(z)) {
		mask(c, o, id, false);
		leia_zone_wish_record(z, false, 0, true);
	}
}

/* Rule: publish = 3D, clear = 2D; edges only; a failed cast is retried. */
static void
test_zone_wish_gate(void)
{
	struct leia_zone_wish z = {0};
	CHECK(!leia_zone_wish_on_clear(&z)); // never published: nothing to withdraw
	CHECK(leia_zone_wish_on_publish(&z, 1));
	leia_zone_wish_record(&z, true, 1, false); // the call failed ...
	CHECK(leia_zone_wish_on_publish(&z, 1));   // ... so the same publish casts again
	leia_zone_wish_record(&z, true, 1, true);
	CHECK(!leia_zone_wish_on_publish(&z, 1)); // same generation (a drag): nothing
	CHECK(leia_zone_wish_on_publish(&z, 2));  // new content: a new statement
	leia_zone_wish_record(&z, true, 2, true);
	CHECK(leia_zone_wish_on_clear(&z));
	leia_zone_wish_record(&z, false, 0, false); // failed clear: retried
	CHECK(leia_zone_wish_on_clear(&z));
	leia_zone_wish_record(&z, false, 0, true);
	CHECK(!leia_zone_wish_on_clear(&z)); // already 2D
	CHECK(leia_zone_wish_on_publish(&z, 2)); // 3D again, even at the old generation
}

/* The window-object path of the multi-window engine: no request_display_mode,
 * only mask publish / clear. The lens must follow the mask through the table. */
static void
test_zone_wish_drives_the_table(void)
{
	struct leia_lens_owner o = {0};
	struct fake_ctx c;
	struct leia_zone_wish za = {0}, zb = {0};
	new_context(&c, &o);
	vote(&c, &o, DP_B, false); // another instance asked 2D: lens off, ours
	CHECK(c.disables == 1 && !c.pref_on);

	// A's mask has a 3D area: lens on, though B still votes 2D.
	dp_publish(&c, &o, &za, DP_A, 7);
	CHECK(c.pref_on && c.enables == 1);
	const int e = c.enables;
	dp_publish(&c, &o, &za, DP_A, 7); // republish, same content: no call
	CHECK(c.enables == e);

	// A's mask goes away (runtime clears when no 3D area is left): lens off.
	dp_clear(&c, &o, &za, DP_A);
	CHECK(!c.pref_on && leia_lens_owner_combined(&o) == LEIA_LENS_VOTE_2D);

	// B never published: its clear withdraws nothing and sends nothing.
	const int d = c.disables;
	dp_clear(&c, &o, &zb, DP_B);
	CHECK(c.disables == d);

	// A publishes again, then asks 2D by request (one vote): off. Its next
	// publish of the SAME content does not override that; new content does.
	dp_publish(&c, &o, &za, DP_A, 8);
	CHECK(c.pref_on);
	vote(&c, &o, DP_A, false);
	CHECK(!c.pref_on);
	dp_publish(&c, &o, &za, DP_A, 8);
	CHECK(!c.pref_on);
	dp_publish(&c, &o, &za, DP_A, 9);
	CHECK(c.pref_on);

	// A closes with its mask up: B's 2D decides.
	gone(&c, &o, DP_A);
	CHECK(!c.pref_on);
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
	vote(&c, &o, DP_B, false); // another 2D: still held
	CHECK(leia_lens_owner_holds_2d(&o));

	// A window's mask says 3D: lens on, not held, sent (the context is ours).
	struct leia_zone_wish zb = {0};
	dp_publish(&c, &o, &zb, DP_B, 1);
	CHECK(c.pref_on && !leia_lens_owner_holds_2d(&o));
	// Its mask is cleared: held again.
	dp_clear(&c, &o, &zb, DP_B);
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
	test_zone_wish_drives_the_table();
	test_holds_2d_follows_the_lens_we_turned_off();
	if (g_failures != 0) {
		fprintf(stderr, "test_lens_owner_linux: %d failure(s)\n", g_failures);
		return EXIT_FAILURE;
	}
	printf("test_lens_owner_linux: all checks passed\n");
	return EXIT_SUCCESS;
}
