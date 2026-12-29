// Copyright 2026, Leia Inc / DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Who owns the SR lens preference on Linux: the weaver, or us.
 *
 * Pure decision logic, no SDK calls, so it is unit-testable without hardware
 * (tests/test_lens_owner_linux.c). leia_sr_linux_sdk.c is the only caller.
 *
 * ## The SDK rule this encodes (LeiaSR #266)
 *
 * SRService keeps ONE lens preference per client connection, i.e. per SR
 * context, and the last writer wins: `srCreateLens` and the weaver share the
 * same SwitchableLensHint. The FIRST `srLensEnable` / `srLensDisable` on a
 * context makes the preference the application's for the rest of that
 * context's life, and from then on the Linux weaver never writes it again --
 * not on panel exit or re-entry, not after tracking loss, not from a weaver
 * recreated on the same context. Before that first call the weaver owns it:
 * it votes the lens on at the first woven frame and withdraws the vote after
 * 500 ms continuously off the panel. A NEW context starts over with the
 * weaver in charge.
 *
 * ## What that means for us
 *
 * The plug-in keeps one process-wide SR context, so the first lens call we
 * make owns the lens for the rest of the process's context, and nobody else
 * will ever turn it back on or off. Two consequences:
 *
 *  1. **3D before any 2D is delegated, not sent.** The runtime asks for 3D at
 *     every xrBeginSession (it requests the session's mode, which defaults to
 *     3D). Turning that into `srLensEnable` would take ownership at startup
 *     and throw away the weaver's automatic "lens off when the window leaves
 *     the panel" -- the Windows-parity behaviour an untoggled session should
 *     get. The weaver already turns the lens on at its first woven frame, so
 *     a 3D wish needs no call at all until something has turned the lens off.
 *  2. **The first 2D request takes ownership, deliberately.** From then on
 *     every request is sent, because the weaver will not act on our behalf
 *     any more. That is the reason every runtime path that asks for 2D must
 *     pair with one that asks for the previous state back.
 *
 * ## Across contexts
 *
 * The last request actually sent is remembered process-wide. When a NEW SR
 * context comes up (first creation, or a re-creation after the SR context was
 * invalidated by an SRService restart), the lens state is re-applied, so "the
 * application took control" survives the restart. If nothing was ever sent,
 * nothing is re-applied and the new context's weaver owns the lens, which is
 * what the SDK intends. What is re-applied is the COMBINED vote below when any
 * live instance has voted, else the last request sent.
 *
 * ## Several display processors, one lens: the vote table
 *
 * Every display-processor instance in the service shares the ONE SR context,
 * so it shares one lens preference too. Sending each instance's wish straight
 * through made the lens follow whichever window asked last: one window's 2D
 * turned the lens off under every other woven window. So each instance has
 * ONE vote (2D or 3D), and the lens is ON while at least one live instance
 * votes 3D:
 *
 *  - A request (`request_display_mode`) and a local-zone mask (non-empty 3D
 *    mask = 3D, empty = 2D) write the SAME vote of that instance, so turning
 *    3D off withdraws both.
 *  - An instance that never voted counts as nothing: creating a window does not
 *    switch the lens on or off. (An EXTERNAL-routed weaver's creation still
 *    turns the lens on, as before: that rule stands in for the vote such a
 *    weaver never casts itself, see on_external_weaver_created.)
 *  - A destroyed instance loses its vote, whatever it was; the lens follows the
 *    remaining votes. The last one gone changes nothing by itself (exactly as
 *    before), and the last EXTERNAL weaver gone releases the lens, as before.
 *  - The combined vote is fed through the SAME single-wish rules above
 *    (leia_lens_owner_on_request), so the delegation of an untoggled 3D and the
 *    LeiaSR #266 ownership semantics are unchanged.
 *
 * **One instance is exactly the old behaviour**: with one voter the combined
 * vote IS that voter's wish, so leia_lens_owner_on_vote() returns what
 * leia_lens_owner_on_request() returned for that wish; a vote is recorded only
 * when its call succeeded, so the combined vote never differs from the last
 * request sent except where that request was itself delegated (sent nothing)
 * or released, and on_new_context() re-applies nothing in exactly those cases;
 * and the single voter's removal leaves no vote, which makes no call. Callers
 * with one owner per DP (macOS) keep using on_request() + commit() and never
 * touch the table.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! The last lens request actually sent to the SDK (process-wide).
enum leia_lens_req
{
	LEIA_LENS_REQ_NONE = 0, //!< never sent: the weaver owns the lens
	LEIA_LENS_REQ_2D,       //!< srLensDisable was the last call sent
	LEIA_LENS_REQ_3D,       //!< srLensEnable was the last call sent
};

//! One display-processor instance's vote (see "the vote table" above).
enum leia_lens_vote
{
	LEIA_LENS_VOTE_NONE = 0, //!< never voted (or gone): counts as nothing
	LEIA_LENS_VOTE_2D,
	LEIA_LENS_VOTE_3D,
};

//! Live instances a table holds. A display processor is one window or one
//! screen segment; a service with more than this is far outside any use.
#define LEIA_LENS_MAX_VOTERS 64

struct leia_lens_voter
{
	const void *id; //!< the instance's identity (its struct leiasr_lnx *); NULL = free slot
	enum leia_lens_vote vote;
};

//! What the caller must do with the SDK.
enum leia_lens_action
{
	LEIA_LENS_ACTION_NONE = 0, //!< make no call (leave it to the weaver / nothing to re-apply)
	LEIA_LENS_ACTION_DISABLE,  //!< call srLensDisable
	LEIA_LENS_ACTION_ENABLE,   //!< call srLensEnable
};

struct leia_lens_owner
{
	//! Last request sent through srLensEnable/srLensDisable, on ANY context.
	//! Survives context re-creation; NONE until the first one is sent.
	enum leia_lens_req last_sent;
	//! True once the CURRENT context has been sent a request, i.e. the SDK has
	//! marked this context's preference application-owned. Cleared by
	//! leia_lens_owner_on_new_context().
	bool ctx_app_owned;
	/*!
	 * Weavers alive with SR_WEAVER_ROUTING_EXTERNAL (multi-screen M4). Such a
	 * weaver NEVER votes the lens (sr_weaver.h: "the controller owns the lens
	 * through srLensEnable / srLensDisable"), so while one is alive "3D before
	 * any 2D is delegated, not sent" no longer holds: nobody would turn the
	 * lens on. See leia_lens_owner_on_external_weaver_created().
	 */
	uint32_t external_weavers;
	//! One vote per live instance that has voted. Survives context
	//! re-creation (it is the instances' wish, not the context's state).
	struct leia_lens_voter voters[LEIA_LENS_MAX_VOTERS];
};

/*
 *
 * The vote table.
 *
 */

static inline enum leia_lens_vote
leia_lens_vote_of(bool want_3d)
{
	return want_3d ? LEIA_LENS_VOTE_3D : LEIA_LENS_VOTE_2D;
}

//! The combined vote of the live instances: 3D if any votes 3D, else 2D if
//! any votes 2D, else NONE (nobody has voted).
static inline enum leia_lens_vote
leia_lens_owner_combined(const struct leia_lens_owner *o)
{
	enum leia_lens_vote c = LEIA_LENS_VOTE_NONE;
	for (uint32_t i = 0; i < LEIA_LENS_MAX_VOTERS; i++) {
		if (o->voters[i].id == NULL) {
			continue;
		}
		if (o->voters[i].vote == LEIA_LENS_VOTE_3D) {
			return LEIA_LENS_VOTE_3D;
		}
		if (o->voters[i].vote == LEIA_LENS_VOTE_2D) {
			c = LEIA_LENS_VOTE_2D;
		}
	}
	return c;
}

//! The combined vote if @p id's vote were @p vote (the table is not changed).
static inline enum leia_lens_vote
leia_lens_owner_combined_with(const struct leia_lens_owner *o, const void *id, enum leia_lens_vote vote)
{
	if (vote == LEIA_LENS_VOTE_3D) {
		return LEIA_LENS_VOTE_3D;
	}
	enum leia_lens_vote c = vote;
	for (uint32_t i = 0; i < LEIA_LENS_MAX_VOTERS; i++) {
		if (o->voters[i].id == NULL || o->voters[i].id == id) {
			continue;
		}
		if (o->voters[i].vote == LEIA_LENS_VOTE_3D) {
			return LEIA_LENS_VOTE_3D;
		}
		if (o->voters[i].vote == LEIA_LENS_VOTE_2D) {
			c = LEIA_LENS_VOTE_2D;
		}
	}
	return c;
}

//! Instance @p id's current vote (NONE if it never voted).
static inline enum leia_lens_vote
leia_lens_owner_vote_of(const struct leia_lens_owner *o, const void *id)
{
	for (uint32_t i = 0; i < LEIA_LENS_MAX_VOTERS; i++) {
		if (id != NULL && o->voters[i].id == id) {
			return o->voters[i].vote;
		}
	}
	return LEIA_LENS_VOTE_NONE;
}

//! Live instances voting 3D (for the log).
static inline uint32_t
leia_lens_owner_count_3d(const struct leia_lens_owner *o)
{
	uint32_t n = 0;
	for (uint32_t i = 0; i < LEIA_LENS_MAX_VOTERS; i++) {
		if (o->voters[i].id != NULL && o->voters[i].vote == LEIA_LENS_VOTE_3D) {
			n++;
		}
	}
	return n;
}

/*!
 * What a request_display_mode(@p want_3d) must send. Does not change state:
 * call leia_lens_owner_commit() once the SDK call (if any) succeeded, so a
 * failed call is not remembered as sent.
 */
static inline enum leia_lens_action
leia_lens_owner_on_request(const struct leia_lens_owner *o, bool want_3d)
{
	if (want_3d && o->last_sent == LEIA_LENS_REQ_NONE && !o->ctx_app_owned && o->external_weavers == 0) {
		// Never turned the lens off: the weaver still owns it and brings it
		// up when it weaves. Sending srLensEnable here would take ownership
		// for nothing and lose the weaver's off-panel release. (Not so with
		// an EXTERNAL-routed weaver alive, which never votes, nor once this
		// context is ours: then a 3D wish must be sent.)
		return LEIA_LENS_ACTION_NONE;
	}
	return want_3d ? LEIA_LENS_ACTION_ENABLE : LEIA_LENS_ACTION_DISABLE;
}

/*!
 * What instance @p id wishing @p want_3d (a request_display_mode, or a zone
 * mask: non-empty 3D mask = true, empty = false) must send: the single-wish
 * rule of leia_lens_owner_on_request() applied to the COMBINED vote with this
 * wish in it. So a 2D wish while another instance still votes 3D sends 3D (or
 * nothing, while the weaver still owns the lens). Does not change state: once
 * the call (if any) succeeded, commit the action with leia_lens_owner_commit()
 * and the vote with leia_lens_owner_record_vote(), so a failed call is neither
 * remembered as sent nor counted.
 */
static inline enum leia_lens_action
leia_lens_owner_on_vote(const struct leia_lens_owner *o, const void *id, bool want_3d)
{
	const enum leia_lens_vote c = leia_lens_owner_combined_with(o, id, leia_lens_vote_of(want_3d));
	return leia_lens_owner_on_request(o, c == LEIA_LENS_VOTE_3D);
}

//! A local-zone mask is the same vote as a request (ADR-027 wish; ADR-067: one
//! mask writer per screen): a mask with any 3D pixel = 3D, an empty or cleared
//! mask = 2D. Commit exactly like leia_lens_owner_on_vote().
static inline enum leia_lens_action
leia_lens_owner_on_zone_mask(const struct leia_lens_owner *o, const void *id, bool mask_has_3d)
{
	return leia_lens_owner_on_vote(o, id, mask_has_3d);
}

/*!
 * Does the display processor hold the lens off now -- so every instance must
 * give a clean flat picture (one view, no weave pattern) instead of a weave?
 * True while the last call sent was srLensDisable and no live instance votes
 * 3D. (Combined 2D implies the first: a 2D vote is recorded only after its
 * DISABLE succeeded. With every voter gone the lens stays off, so this stays
 * true until a 3D vote turns it on again.) A lens the weaver still owns
 * (nothing ever sent) or one released for an EXTERNAL weaver is not held.
 * Votes and masks keep being taken while it holds: 3D comes back the moment
 * any instance votes 3D.
 */
static inline bool
leia_lens_owner_holds_2d(const struct leia_lens_owner *o)
{
	return o->last_sent == LEIA_LENS_REQ_2D && leia_lens_owner_combined(o) != LEIA_LENS_VOTE_3D;
}

/*!
 * Record instance @p id's vote, after its call succeeded. Returns false when
 * the table is full (the vote is then not counted; the caller logs it).
 */
static inline bool
leia_lens_owner_record_vote(struct leia_lens_owner *o, const void *id, bool want_3d)
{
	struct leia_lens_voter *free_slot = NULL;
	for (uint32_t i = 0; i < LEIA_LENS_MAX_VOTERS; i++) {
		if (o->voters[i].id == id) {
			o->voters[i].vote = leia_lens_vote_of(want_3d);
			return true;
		}
		if (o->voters[i].id == NULL && free_slot == NULL) {
			free_slot = &o->voters[i];
		}
	}
	if (free_slot == NULL) {
		return false;
	}
	free_slot->id = id;
	free_slot->vote = leia_lens_vote_of(want_3d);
	return true;
}

/*!
 * Instance @p id is being destroyed: it loses its vote, whatever it was.
 * Returns what the remaining votes need sent, committed with
 * leia_lens_owner_commit() once the call succeeded:
 *  - nothing, if @p id never voted (it counted as nothing), or if no live
 *    instance has a vote left (the last one gone changes nothing by itself,
 *    as before; an EXTERNAL weaver's release is on_external_weaver_destroyed);
 *  - the combined vote, if it differs from what was last sent (3D still
 *    delegated to the weaver while it owns the lens, as for a request).
 */
static inline enum leia_lens_action
leia_lens_owner_on_voter_gone(struct leia_lens_owner *o, const void *id)
{
	bool had_vote = false;
	for (uint32_t i = 0; i < LEIA_LENS_MAX_VOTERS; i++) {
		if (id != NULL && o->voters[i].id == id) {
			had_vote = o->voters[i].vote != LEIA_LENS_VOTE_NONE;
			o->voters[i].id = NULL;
			o->voters[i].vote = LEIA_LENS_VOTE_NONE;
		}
	}
	if (!had_vote) {
		return LEIA_LENS_ACTION_NONE;
	}
	switch (leia_lens_owner_combined(o)) {
	case LEIA_LENS_VOTE_3D:
		if (o->last_sent == LEIA_LENS_REQ_3D) {
			return LEIA_LENS_ACTION_NONE;
		}
		return leia_lens_owner_on_request(o, true);
	case LEIA_LENS_VOTE_2D:
		if (o->last_sent == LEIA_LENS_REQ_2D) {
			return LEIA_LENS_ACTION_NONE;
		}
		return LEIA_LENS_ACTION_DISABLE;
	case LEIA_LENS_VOTE_NONE:
	default: return LEIA_LENS_ACTION_NONE;
	}
}

//! Record that @p action was sent successfully (NONE is a no-op).
static inline void
leia_lens_owner_commit(struct leia_lens_owner *o, enum leia_lens_action action)
{
	switch (action) {
	case LEIA_LENS_ACTION_ENABLE:
		o->last_sent = LEIA_LENS_REQ_3D;
		o->ctx_app_owned = true;
		break;
	case LEIA_LENS_ACTION_DISABLE:
		o->last_sent = LEIA_LENS_REQ_2D;
		o->ctx_app_owned = true;
		break;
	case LEIA_LENS_ACTION_NONE:
	default: break;
	}
}

/*!
 * A new SR context (and lens handle) exists. Returns the request to re-apply
 * to it: NONE if no request is standing (none was ever sent, or the last one
 * was released; then the new context's weaver owns the lens), else the
 * COMBINED vote of the live instances, or the last request sent when no live
 * instance has voted. Commit the result the same way as a request once the
 * call succeeded.
 */
static inline enum leia_lens_action
leia_lens_owner_on_new_context(struct leia_lens_owner *o)
{
	o->ctx_app_owned = false;
	if (o->last_sent != LEIA_LENS_REQ_NONE) {
		switch (leia_lens_owner_combined(o)) {
		case LEIA_LENS_VOTE_3D: return LEIA_LENS_ACTION_ENABLE;
		case LEIA_LENS_VOTE_2D: return LEIA_LENS_ACTION_DISABLE;
		case LEIA_LENS_VOTE_NONE:
		default: break;
		}
	}
	switch (o->last_sent) {
	case LEIA_LENS_REQ_3D: return LEIA_LENS_ACTION_ENABLE;
	case LEIA_LENS_REQ_2D: return LEIA_LENS_ACTION_DISABLE;
	case LEIA_LENS_REQ_NONE:
	default: return LEIA_LENS_ACTION_NONE;
	}
}

/*!
 * An SR_WEAVER_ROUTING_EXTERNAL weaver was just created (multi-screen M4).
 * It never votes the lens, so the lens is ours to turn on: returns ENABLE
 * unless the last request sent was 2D (respect it — the runtime asks for 3D
 * again at xrBeginSession or when the reason for 2D clears) or this context
 * already has 3D from us. Commit the result with leia_lens_owner_commit()
 * once the call succeeded. Always counts the weaver.
 */
static inline enum leia_lens_action
leia_lens_owner_on_external_weaver_created(struct leia_lens_owner *o)
{
	o->external_weavers++;
	if (o->last_sent == LEIA_LENS_REQ_2D) {
		return LEIA_LENS_ACTION_NONE;
	}
	if (o->ctx_app_owned && o->last_sent == LEIA_LENS_REQ_3D) {
		return LEIA_LENS_ACTION_NONE;
	}
	return LEIA_LENS_ACTION_ENABLE;
}

/*!
 * An SR_WEAVER_ROUTING_EXTERNAL weaver was destroyed. When it was the last
 * one and the lens is on because of us, returns DISABLE: SRService keeps the
 * lens ON while ANY client holds an ENABLE preference, and the plug-in's SR
 * context outlives the session (it is process-lifetime, and the service
 * process is long-lived), so without this release the panel would stay
 * lenticular over a 2D desktop. Commit a DISABLE from here with
 * leia_lens_owner_commit_release(), NOT leia_lens_owner_commit(): this is not
 * a 2D wish to re-apply, and the next EXTERNAL weaver must turn the lens back
 * on.
 */
static inline enum leia_lens_action
leia_lens_owner_on_external_weaver_destroyed(struct leia_lens_owner *o)
{
	if (o->external_weavers > 0) {
		o->external_weavers--;
	}
	if (o->external_weavers == 0 && o->ctx_app_owned && o->last_sent == LEIA_LENS_REQ_3D) {
		return LEIA_LENS_ACTION_DISABLE;
	}
	return LEIA_LENS_ACTION_NONE;
}

//! Record a release from leia_lens_owner_on_external_weaver_destroyed() —
//! successful OR failed (a dead context's lens handle; its preference died with
//! the connection): the context stays ours (the SDK does not hand it back), but
//! there is no wish left to re-apply to a later context.
static inline void
leia_lens_owner_commit_release(struct leia_lens_owner *o)
{
	o->last_sent = LEIA_LENS_REQ_NONE;
	o->ctx_app_owned = true;
}

/*
 *
 * The local-zone mask as a vote (ADR-027 Decision 6, ADR-067 §6.3).
 *
 * The Linux display processor is given the mask as a GPU image only
 * (publish_local_zone_mask: a VkImageView, a size, the screen anchor and a
 * content generation `seq`). It does not read the pixels back. It relies on the
 * runtime's rule for that slot instead: the runtime publishes a mask only while
 * some area of it is 3D, and calls clear_local_zone_mask when no 3D area is left
 * (or when the instance stops being the screen's mask writer). So:
 *
 *  - publish = this instance votes 3D;
 *  - clear   = this instance votes 2D, if its mask had voted before (an
 *              instance that never published has no mask vote to withdraw).
 *
 * A caller that wants an all-2D mask to turn the lens off must send it as a
 * clear, not as a publish of an all-zero image.
 *
 * The vote is cast on an edge only: when the wish changes, when a publish
 * carries a new content generation (a new statement, so it wins over a
 * request_display_mode the same instance made since), or after a cast that
 * failed. A same-generation republish (a drag moves only the anchor) casts
 * nothing. The state is per display-processor instance; the runtime makes one
 * call at a time per instance, so it needs no lock of its own.
 *
 */

struct leia_zone_wish
{
	bool cast;     //!< a mask vote was cast successfully
	bool want_3d;  //!< the last vote cast (valid when @ref cast)
	uint64_t seq;  //!< the publish generation of the last vote cast
};

/*!
 * A publish of generation @p seq arrived. Returns true when the caller must cast
 * the 3D vote now; then call leia_zone_wish_record() with the call's result.
 */
static inline bool
leia_zone_wish_on_publish(const struct leia_zone_wish *z, uint64_t seq)
{
	return !z->cast || !z->want_3d || z->seq != seq;
}

/*!
 * A clear arrived. Returns true when the caller must cast the 2D vote now (the
 * mask had voted 3D); then call leia_zone_wish_record() with the result.
 */
static inline bool
leia_zone_wish_on_clear(const struct leia_zone_wish *z)
{
	return z->cast && z->want_3d;
}

//! Record a cast of @p want_3d (generation @p seq; ignored for a clear). A
//! failed call is not recorded, so the next publish or clear casts again.
static inline void
leia_zone_wish_record(struct leia_zone_wish *z, bool want_3d, uint64_t seq, bool ok)
{
	if (!ok) {
		return;
	}
	z->cast = true;
	z->want_3d = want_3d;
	if (want_3d) {
		z->seq = seq;
	}
}

#ifdef __cplusplus
}
#endif
