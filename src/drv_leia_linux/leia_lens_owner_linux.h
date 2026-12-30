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
 *    mask = 3D, all-zero mask = 2D) write the SAME vote of that instance, so
 *    turning 3D off withdraws both. A mask clear hands the vote back to the
 *    display mode: what the instance requested last, or no vote if it never
 *    requested (leia_lens_owner_on_voter_gone without the instance going away).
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
//! mask writer per screen): a mask with any 3D pixel = 3D, an all-zero mask =
//! 2D. A clear is not a mask: it hands the lens back to the display mode
//! (struct leia_zone_wish). Commit exactly like leia_lens_owner_on_vote().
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
 * The runtime's contract for that slot (runtime #3172, ADR-067 R8):
 *
 *  - publish_local_zone_mask with a NEW content generation `seq` is a
 *    declaration. A mask with any non-zero cell says "some area of this screen
 *    is 3D"; an ALL-ZERO mask says "no 3D area on this screen". The runtime
 *    publishes the all-zero mask too (every window declares nothing, none of
 *    its 3D areas can be seen, or the screen starts with zero areas). A publish
 *    with the same `seq` repeats the same content (a drag moves the anchor).
 *  - clear_local_zone_mask is NOT an empty mask. It says "no declaration from
 *    me any more": hand the lens back to the display mode. The runtime sends it
 *    to an instance that stopped writing the screen's mask (after the new
 *    writer has published) and at teardown.
 *
 * The Linux display processor gets the mask as a GPU image only, so it reads
 * the content asynchronously (leia_display_processor_linux.c: one tiny compute
 * pass per new generation, collected by a thread that waits on its fence,
 * never waited for in the submit path). struct leia_zone_reads is the bookkeeping of those reads,
 * struct leia_zone_wish turns their results, the display-mode requests and the
 * clears into this instance's vote in the table above:
 *
 *  - a read result: non-empty = vote 3D, empty = vote 2D. Cast when it differs
 *    from the mask vote this instance holds, or when a request_display_mode
 *    came since (the newer mask content is the newer statement);
 *  - request_display_mode: the instance's own vote (sent by the caller); the
 *    wish only remembers what it asked, for the clear;
 *  - clear: back to the display mode. Vote what request_display_mode asked
 *    last; withdraw the vote if it never asked; nothing when the mask holds no
 *    vote (it never cast one, or a request replaced it). So an in-process app
 *    that destroys its mask while in a 3D mode stays 3D.
 *
 * The state is per display-processor instance; the caller serialises the calls
 * on one instance with a lock of its own.
 *
 */

//! What the caller must do with this instance's vote.
enum leia_zone_cast
{
	LEIA_ZONE_CAST_NONE = 0, //!< no call
	LEIA_ZONE_CAST_2D,       //!< vote 2D (leiasr_lnx_set_zone_mask_wish(false))
	LEIA_ZONE_CAST_3D,       //!< vote 3D (leiasr_lnx_set_zone_mask_wish(true))
	LEIA_ZONE_CAST_WITHDRAW, //!< drop the vote (leiasr_lnx_zone_clear(-1))
};

struct leia_zone_wish
{
	bool cast;                //!< the table holds this instance's MASK vote (@ref want_3d)
	bool want_3d;             //!< the mask vote cast (valid when @ref cast)
	enum leia_lens_vote mode; //!< what request_display_mode asked last (NONE = never)
};

/*!
 * A mask read of the newest generation finished: @p want_3d = the mask had a
 * non-zero cell. Returns the cast to make (2D, 3D or none); then call
 * leia_zone_wish_record_mask() with the call's result.
 */
static inline enum leia_zone_cast
leia_zone_wish_on_result(const struct leia_zone_wish *z, bool want_3d)
{
	if (z->cast && z->want_3d == want_3d) {
		return LEIA_ZONE_CAST_NONE;
	}
	return want_3d ? LEIA_ZONE_CAST_3D : LEIA_ZONE_CAST_2D;
}

//! Record a mask cast of @p want_3d. A failed call is not recorded, so the
//! next result casts again.
static inline void
leia_zone_wish_record_mask(struct leia_zone_wish *z, bool want_3d, bool ok)
{
	if (ok) {
		z->cast = true;
		z->want_3d = want_3d;
	}
}

//! request_display_mode(@p want_3d) on this instance: it writes the same vote
//! (the caller sends it), so the table no longer holds the mask's vote.
static inline void
leia_zone_wish_on_mode_request(struct leia_zone_wish *z, bool want_3d)
{
	z->mode = leia_lens_vote_of(want_3d);
	z->cast = false;
}

/*!
 * A clear arrived: hand the lens back to the display mode. Returns the cast to
 * make; then call leia_zone_wish_record_clear() with the call's result.
 */
static inline enum leia_zone_cast
leia_zone_wish_on_clear(const struct leia_zone_wish *z)
{
	if (!z->cast) {
		return LEIA_ZONE_CAST_NONE; // the table holds the mode's vote, or none
	}
	switch (z->mode) {
	case LEIA_LENS_VOTE_3D: return z->want_3d ? LEIA_ZONE_CAST_NONE : LEIA_ZONE_CAST_3D;
	case LEIA_LENS_VOTE_2D: return z->want_3d ? LEIA_ZONE_CAST_2D : LEIA_ZONE_CAST_NONE;
	default: return LEIA_ZONE_CAST_WITHDRAW;
	}
}

//! Record a clear's cast. A failed call keeps the mask's vote recorded, so a
//! later clear tries again; a successful one (or none needed) leaves the table
//! with the mode's vote.
static inline void
leia_zone_wish_record_clear(struct leia_zone_wish *z, bool ok)
{
	if (ok) {
		z->cast = false;
	}
}

/*
 * The asynchronous mask reads (one per new generation).
 *
 * A read is started at a publish of a new generation (the view is valid only
 * during that call) and collected once its fence has signalled (by the DP's
 * collector thread, leia_zone_worker_linux.h).
 * Newer wins: a newer generation marks every read in flight stale, and a stale
 * result is dropped when collected. A publish of the same generation starts no
 * read, unless the generation's read could not start (every slot busy), which
 * the next publish retries. A clear marks every read stale and forgets the
 * generation, so a later publish (even of the same generation) reads again.
 */
#define LEIA_ZONE_READ_SLOTS 2

struct leia_zone_reads
{
	bool busy[LEIA_ZONE_READ_SLOTS];      //!< the slot's read is in flight
	bool current[LEIA_ZONE_READ_SLOTS];   //!< ... and reads the newest generation
	uint64_t slot_seq[LEIA_ZONE_READ_SLOTS];
	bool have_seq;                        //!< a generation was published since the last clear
	uint64_t seq;                         //!< the newest generation published
	bool started;                         //!< a read of @ref seq was started
};

/*!
 * A publish of generation @p seq. Returns the slot to start a read of it in,
 * or -1 for none (already read or being read, or no slot free); then call
 * leia_zone_reads_started() with the start's result.
 */
static inline int
leia_zone_reads_on_publish(struct leia_zone_reads *r, uint64_t seq)
{
	if (!r->have_seq || r->seq != seq) {
		for (int i = 0; i < LEIA_ZONE_READ_SLOTS; i++) {
			r->current[i] = false;
		}
		r->have_seq = true;
		r->seq = seq;
		r->started = false;
	}
	if (r->started) {
		return -1;
	}
	for (int i = 0; i < LEIA_ZONE_READ_SLOTS; i++) {
		if (!r->busy[i]) {
			return i;
		}
	}
	return -1;
}

//! The read of the newest generation in @p slot was submitted (@p ok) or not.
static inline void
leia_zone_reads_started(struct leia_zone_reads *r, int slot, bool ok)
{
	if (!ok || slot < 0 || slot >= LEIA_ZONE_READ_SLOTS) {
		return;
	}
	r->busy[slot] = true;
	r->current[slot] = true;
	r->slot_seq[slot] = r->seq;
	r->started = true;
}

//! The read in @p slot finished (its fence signalled, or it was lost): the slot
//! is free. Returns true when its result is the newest generation's and must be
//! cast (leia_zone_wish_on_result), false when it is stale.
static inline bool
leia_zone_reads_on_done(struct leia_zone_reads *r, int slot)
{
	if (slot < 0 || slot >= LEIA_ZONE_READ_SLOTS || !r->busy[slot]) {
		return false;
	}
	const bool cur = r->current[slot];
	r->busy[slot] = false;
	r->current[slot] = false;
	return cur;
}

//! A clear: every read in flight is stale and the generation is forgotten.
static inline void
leia_zone_reads_on_clear(struct leia_zone_reads *r)
{
	for (int i = 0; i < LEIA_ZONE_READ_SLOTS; i++) {
		r->current[i] = false;
	}
	r->have_seq = false;
	r->started = false;
}

/*
 * Make before break across instances: the held clear (runtime #3172 risk 2).
 *
 * On a carrier change the runtime publishes the new carrier's mask BEFORE it
 * clears the old carrier, but the new carrier's vote only exists once its
 * asynchronous read is collected (one or two frames later). If the old
 * carrier's clear took its 3D vote away at once, the lens could go off for
 * those frames and back on. So a clear (or a teardown) that would take a 3D
 * vote away while ANOTHER instance has a mask read in flight is HELD: the old
 * vote keeps counting until every other instance's read in flight has been
 * collected (its result cast first), or until the hold's deadline
 * (LEIA_LENS_HOLD_NS, ~100 ms) passes, so a stuck read can never pin the lens.
 * A clear with no other read in flight applies at once. Any newer vote of the
 * held instance cancels its hold. The single-read rule is unchanged: one
 * collected result casts.
 *
 * Reads in flight are counted per instance (struct leia_lens_readers, its own
 * lock in the caller, so the frame path never waits behind the context lock);
 * holds live in the owner (under the context lock). Pure logic, no clock: the
 * caller passes the time.
 */
#define LEIA_LENS_HOLD_NS 100000000ull

struct leia_lens_reader
{
	const void *id; //!< NULL = free slot
	uint32_t n;     //!< mask reads in flight
};

struct leia_lens_readers
{
	struct leia_lens_reader r[LEIA_LENS_MAX_VOTERS];
};

//! Instance @p id submitted a mask read.
static inline void
leia_lens_readers_started(struct leia_lens_readers *rs, const void *id)
{
	struct leia_lens_reader *free_slot = NULL;
	for (uint32_t i = 0; i < LEIA_LENS_MAX_VOTERS; i++) {
		if (rs->r[i].id == id) {
			rs->r[i].n++;
			return;
		}
		if (rs->r[i].id == NULL && free_slot == NULL) {
			free_slot = &rs->r[i];
		}
	}
	if (free_slot != NULL) {
		free_slot->id = id;
		free_slot->n = 1;
	}
}

//! One of instance @p id's mask reads was collected (or dropped, or lost).
static inline void
leia_lens_readers_done(struct leia_lens_readers *rs, const void *id)
{
	for (uint32_t i = 0; i < LEIA_LENS_MAX_VOTERS; i++) {
		if (rs->r[i].id == id && id != NULL) {
			if (rs->r[i].n > 0) {
				rs->r[i].n--;
			}
			if (rs->r[i].n == 0) {
				rs->r[i].id = NULL;
			}
			return;
		}
	}
}

//! Instance @p id goes away: forget its count.
static inline void
leia_lens_readers_forget(struct leia_lens_readers *rs, const void *id)
{
	for (uint32_t i = 0; i < LEIA_LENS_MAX_VOTERS; i++) {
		if (rs->r[i].id == id && id != NULL) {
			rs->r[i].id = NULL;
			rs->r[i].n = 0;
		}
	}
}

//! Does any instance other than @p id have a mask read in flight?
static inline bool
leia_lens_readers_others(const struct leia_lens_readers *rs, const void *id)
{
	for (uint32_t i = 0; i < LEIA_LENS_MAX_VOTERS; i++) {
		if (rs->r[i].id != NULL && rs->r[i].id != id && rs->r[i].n > 0) {
			return true;
		}
	}
	return false;
}

struct leia_lens_hold
{
	const void *id;          //!< NULL = free slot
	enum leia_lens_vote to;  //!< the vote to apply; NONE = withdraw
	uint64_t deadline_ns;    //!< apply by then whatever the reads do
};

struct leia_lens_holds
{
	struct leia_lens_hold h[LEIA_LENS_MAX_VOTERS];
};

/*!
 * Must instance @p id's change to @p to (NONE = withdraw) be held? Only a
 * change that takes a 3D vote away, and only while another instance has a mask
 * read in flight.
 */
static inline bool
leia_lens_hold_needed(const struct leia_lens_owner *o,
                      const struct leia_lens_readers *rs,
                      const void *id,
                      enum leia_lens_vote to)
{
	return leia_lens_owner_vote_of(o, id) == LEIA_LENS_VOTE_3D && to != LEIA_LENS_VOTE_3D &&
	       leia_lens_readers_others(rs, id);
}

//! Cancel instance @p id's hold (a newer vote, or it went away). True if one was held.
static inline bool
leia_lens_hold_cancel(struct leia_lens_holds *hs, const void *id)
{
	bool had = false;
	for (uint32_t i = 0; i < LEIA_LENS_MAX_VOTERS; i++) {
		if (hs->h[i].id == id && id != NULL) {
			hs->h[i].id = NULL;
			had = true;
		}
	}
	return had;
}

//! Hold instance @p id's change to @p to until @p deadline_ns (replaces an older
//! hold of it). False when the table is full: the caller applies it at once.
static inline bool
leia_lens_hold_add(struct leia_lens_holds *hs, const void *id, enum leia_lens_vote to, uint64_t deadline_ns)
{
	(void)leia_lens_hold_cancel(hs, id);
	for (uint32_t i = 0; i < LEIA_LENS_MAX_VOTERS; i++) {
		if (hs->h[i].id == NULL) {
			hs->h[i].id = id;
			hs->h[i].to = to;
			hs->h[i].deadline_ns = deadline_ns;
			return true;
		}
	}
	return false;
}

//! Any hold pending?
static inline bool
leia_lens_hold_any(const struct leia_lens_holds *hs)
{
	for (uint32_t i = 0; i < LEIA_LENS_MAX_VOTERS; i++) {
		if (hs->h[i].id != NULL) {
			return true;
		}
	}
	return false;
}

/*!
 * Take one hold that is due at @p now_ns: no other instance has a read in
 * flight any more, or its deadline passed. Returns false when none is due.
 * The caller applies it (vote @p out_to, or withdraw for NONE) and calls again.
 */
static inline bool
leia_lens_hold_take_due(struct leia_lens_holds *hs,
                        const struct leia_lens_readers *rs,
                        uint64_t now_ns,
                        const void **out_id,
                        enum leia_lens_vote *out_to)
{
	for (uint32_t i = 0; i < LEIA_LENS_MAX_VOTERS; i++) {
		struct leia_lens_hold *h = &hs->h[i];
		if (h->id == NULL) {
			continue;
		}
		if (now_ns >= h->deadline_ns || !leia_lens_readers_others(rs, h->id)) {
			*out_id = h->id;
			*out_to = h->to;
			h->id = NULL;
			return true;
		}
	}
	return false;
}

//! Move instance @p from's vote to identity @p to (an instance torn down while
//! its 3D vote is held keeps counting under a stand-in identity until the hold
//! is applied). False if @p from has no vote.
static inline bool
leia_lens_owner_rekey(struct leia_lens_owner *o, const void *from, const void *to)
{
	for (uint32_t i = 0; i < LEIA_LENS_MAX_VOTERS; i++) {
		if (o->voters[i].id == from && from != NULL) {
			o->voters[i].id = to;
			return true;
		}
	}
	return false;
}

//! Any read in flight (the caller polls its fence)?
static inline bool
leia_zone_reads_any_busy(const struct leia_zone_reads *r)
{
	for (int i = 0; i < LEIA_ZONE_READ_SLOTS; i++) {
		if (r->busy[i]) {
			return true;
		}
	}
	return false;
}


#ifdef __cplusplus
}
#endif
