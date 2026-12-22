// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Host test: the MULTI_VIEWER setting's parse and resolve rules (#446)
 *         and the rules of the "Multi-viewer" 3D entry.
 */

#include "leia_multi_viewer.h"

#include <stdio.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond)                                                                                                    \
	do {                                                                                                           \
		if (!(cond)) {                                                                                         \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                \
			g_failures++;                                                                                  \
		}                                                                                                      \
	} while (0)

static void
check_parse(const char *s, bool ok, enum leia_multi_viewer want)
{
	enum leia_multi_viewer v = LEIA_MULTI_VIEWER_ON; // poisoned: parse must always write
	const bool got = leia_multi_viewer_parse(s, &v);
	CHECK(got == ok);
	CHECK(v == want);
}

/*
 * One weave of one weaver, as leia_sr_v2_apply_multiviewer() does the weights:
 * what the weaver should have, and a call only when needed. @p calls counts
 * the calls, @p answer is what the SR runtime would say.
 */
static void
weave_weights(struct leia_mv_weights_state *st,
              uint32_t entry,
              bool on_in_effect,
              enum leia_mv_weights_result answer,
              int *calls)
{
	const enum leia_multi_viewer wanted = leia_multi_viewer_for_entry(entry, 3, LEIA_MULTI_VIEWER_SYSTEM);
	const enum leia_mv_weights want = leia_multi_viewer_weights(wanted, on_in_effect);
	if (leia_mv_weights_needs_set(st, want)) {
		(*calls)++;
		leia_mv_weights_note(st, want, answer);
	}
}

static void
test_weights(void)
{
	const uint32_t dflt = LEIA_MV_ENTRY_3D;
	const uint32_t multi = LEIA_MV_ENTRY_MULTI_VIEWER;

	// Equal weights only with multi-viewer weaving wanted AND in effect.
	CHECK(leia_multi_viewer_weights(LEIA_MULTI_VIEWER_ON, true) == LEIA_MV_WEIGHTS_EQUAL_ATTENTION);
	CHECK(leia_multi_viewer_weights(LEIA_MULTI_VIEWER_ON, false) == LEIA_MV_WEIGHTS_FOLLOW_CONFIG); // refused
	CHECK(leia_multi_viewer_weights(LEIA_MULTI_VIEWER_SYSTEM, false) == LEIA_MV_WEIGHTS_FOLLOW_CONFIG);
	CHECK(leia_multi_viewer_weights(LEIA_MULTI_VIEWER_OFF, false) == LEIA_MV_WEIGHTS_FOLLOW_CONFIG);
	// Leaving ON failed: the mode stays, the policy still goes.
	CHECK(leia_multi_viewer_weights(LEIA_MULTI_VIEWER_SYSTEM, true) == LEIA_MV_WEIGHTS_FOLLOW_CONFIG);
	CHECK(leia_multi_viewer_weights(LEIA_MULTI_VIEWER_OFF, true) == LEIA_MV_WEIGHTS_FOLLOW_CONFIG);

	// Default on a fresh weaver: no call, ever.
	{
		struct leia_mv_weights_state st = {0};
		int calls = 0;
		for (int i = 0; i < 3; i++) {
			weave_weights(&st, dflt, false, LEIA_MV_WEIGHTS_OK, &calls);
		}
		CHECK(calls == 0);
		CHECK(st.applied == LEIA_MV_WEIGHTS_FOLLOW_CONFIG);
	}
	// Default -> Multi-viewer -> Default -> Multi-viewer: one call per change,
	// and Default takes the policy away.
	{
		struct leia_mv_weights_state st = {0};
		int calls = 0;
		for (int i = 0; i < 3; i++) {
			weave_weights(&st, multi, true, LEIA_MV_WEIGHTS_OK, &calls);
		}
		CHECK(calls == 1);
		CHECK(st.applied == LEIA_MV_WEIGHTS_EQUAL_ATTENTION);
		for (int i = 0; i < 3; i++) {
			weave_weights(&st, dflt, false, LEIA_MV_WEIGHTS_OK, &calls);
		}
		CHECK(calls == 2);
		CHECK(st.applied == LEIA_MV_WEIGHTS_FOLLOW_CONFIG);
		weave_weights(&st, multi, true, LEIA_MV_WEIGHTS_OK, &calls);
		CHECK(calls == 3);
		CHECK(st.applied == LEIA_MV_WEIGHTS_EQUAL_ATTENTION);
	}
	// The mode was refused: no policy call.
	{
		struct leia_mv_weights_state st = {0};
		int calls = 0;
		weave_weights(&st, multi, false, LEIA_MV_WEIGHTS_OK, &calls);
		CHECK(calls == 0);
	}
	// An SR runtime without the policy: asked once per weaver, not again on a
	// later switch.
	{
		struct leia_mv_weights_state st = {0};
		int calls = 0;
		for (int i = 0; i < 3; i++) {
			weave_weights(&st, multi, true, LEIA_MV_WEIGHTS_UNAVAILABLE, &calls);
		}
		weave_weights(&st, dflt, false, LEIA_MV_WEIGHTS_UNAVAILABLE, &calls);
		weave_weights(&st, multi, true, LEIA_MV_WEIGHTS_UNAVAILABLE, &calls);
		CHECK(calls == 1);
		CHECK(st.applied == LEIA_MV_WEIGHTS_FOLLOW_CONFIG);
	}
	// Another failure: not retried per frame, but once more after a switch
	// away and back.
	{
		struct leia_mv_weights_state st = {0};
		int calls = 0;
		for (int i = 0; i < 3; i++) {
			weave_weights(&st, multi, true, LEIA_MV_WEIGHTS_FAILED, &calls);
		}
		CHECK(calls == 1);
		CHECK(st.applied == LEIA_MV_WEIGHTS_FOLLOW_CONFIG);
		weave_weights(&st, dflt, false, LEIA_MV_WEIGHTS_OK, &calls);
		CHECK(calls == 1); // nothing to take away
		weave_weights(&st, multi, true, LEIA_MV_WEIGHTS_OK, &calls);
		CHECK(calls == 2);
		CHECK(st.applied == LEIA_MV_WEIGHTS_EQUAL_ATTENTION);
	}
	// Taking the policy away failed: not retried per frame, and known to be
	// still in effect, so Multi-viewer needs no call; the next return to
	// Default tries again.
	{
		struct leia_mv_weights_state st = {0};
		int calls = 0;
		weave_weights(&st, multi, true, LEIA_MV_WEIGHTS_OK, &calls);
		for (int i = 0; i < 3; i++) {
			weave_weights(&st, dflt, false, LEIA_MV_WEIGHTS_FAILED, &calls);
		}
		CHECK(calls == 2);
		CHECK(st.applied == LEIA_MV_WEIGHTS_EQUAL_ATTENTION);
		weave_weights(&st, multi, true, LEIA_MV_WEIGHTS_OK, &calls);
		CHECK(calls == 2);
		weave_weights(&st, dflt, false, LEIA_MV_WEIGHTS_OK, &calls);
		CHECK(calls == 3);
		CHECK(st.applied == LEIA_MV_WEIGHTS_FOLLOW_CONFIG);
	}
}

int
main(void)
{
	test_weights();

	// The three words, any case, surrounding blanks ignored.
	check_parse("system", true, LEIA_MULTI_VIEWER_SYSTEM);
	check_parse("on", true, LEIA_MULTI_VIEWER_ON);
	check_parse("off", true, LEIA_MULTI_VIEWER_OFF);
	check_parse("ON", true, LEIA_MULTI_VIEWER_ON);
	check_parse("System", true, LEIA_MULTI_VIEWER_SYSTEM);
	check_parse("  off\r\n", true, LEIA_MULTI_VIEWER_OFF);
	check_parse("\ton ", true, LEIA_MULTI_VIEWER_ON);

	// Unset: false, default.
	check_parse(NULL, false, LEIA_MULTI_VIEWER_SYSTEM);
	check_parse("", false, LEIA_MULTI_VIEWER_SYSTEM);
	check_parse("   ", false, LEIA_MULTI_VIEWER_SYSTEM);

	// Anything else: false, default (the caller warns). No prefixes, no
	// numbers, no near-misses.
	check_parse("1", false, LEIA_MULTI_VIEWER_SYSTEM);
	check_parse("0", false, LEIA_MULTI_VIEWER_SYSTEM);
	check_parse("o", false, LEIA_MULTI_VIEWER_SYSTEM);
	check_parse("onn", false, LEIA_MULTI_VIEWER_SYSTEM);
	check_parse("of", false, LEIA_MULTI_VIEWER_SYSTEM);
	check_parse("sys", false, LEIA_MULTI_VIEWER_SYSTEM);
	check_parse("systems", false, LEIA_MULTI_VIEWER_SYSTEM);
	check_parse("o n", false, LEIA_MULTI_VIEWER_SYSTEM);
	check_parse("aware", false, LEIA_MULTI_VIEWER_SYSTEM);

	// Resolve: supported => the setting; unsupported => ignored (system).
	CHECK(leia_multi_viewer_effective(LEIA_MULTI_VIEWER_SYSTEM, true) == LEIA_MULTI_VIEWER_SYSTEM);
	CHECK(leia_multi_viewer_effective(LEIA_MULTI_VIEWER_ON, true) == LEIA_MULTI_VIEWER_ON);
	CHECK(leia_multi_viewer_effective(LEIA_MULTI_VIEWER_OFF, true) == LEIA_MULTI_VIEWER_OFF);
	CHECK(leia_multi_viewer_effective(LEIA_MULTI_VIEWER_SYSTEM, false) == LEIA_MULTI_VIEWER_SYSTEM);
	CHECK(leia_multi_viewer_effective(LEIA_MULTI_VIEWER_ON, false) == LEIA_MULTI_VIEWER_SYSTEM);
	CHECK(leia_multi_viewer_effective(LEIA_MULTI_VIEWER_OFF, false) == LEIA_MULTI_VIEWER_SYSTEM);
	CHECK(leia_multi_viewer_effective((enum leia_multi_viewer)7, true) == LEIA_MULTI_VIEWER_SYSTEM);

	// Names round-trip through the parser; the default word is "system".
	CHECK(strcmp(leia_multi_viewer_name(LEIA_MULTI_VIEWER_SYSTEM), "system") == 0);
	CHECK(strcmp(leia_multi_viewer_name(LEIA_MULTI_VIEWER_ON), "on") == 0);
	CHECK(strcmp(leia_multi_viewer_name(LEIA_MULTI_VIEWER_OFF), "off") == 0);
	CHECK(strcmp(leia_multi_viewer_name((enum leia_multi_viewer)7), "?") == 0);
	for (int i = 0; i <= 2; i++) {
		enum leia_multi_viewer v = LEIA_MULTI_VIEWER_SYSTEM;
		CHECK(leia_multi_viewer_parse(leia_multi_viewer_name((enum leia_multi_viewer)i), &v));
		CHECK((int)v == i);
	}
	{
		enum leia_multi_viewer v = LEIA_MULTI_VIEWER_ON;
		CHECK(leia_multi_viewer_parse(LEIA_MULTI_VIEWER_DEFAULT, &v));
		CHECK(v == LEIA_MULTI_VIEWER_SYSTEM);
	}
	CHECK(strcmp(LEIA_MULTI_VIEWER_KEY, "MULTI_VIEWER") == 0);

	// --- The declared 3D entries (runtime ADR-066 C1) ---

	// Which entries are declared: the third one needs BOTH an SR runtime that
	// weaves for several viewers and runtime headers with the entry contract.
	CHECK(leia_multi_viewer_entry_count(true, true) == 3);
	CHECK(leia_multi_viewer_entry_count(true, false) == 2);
	CHECK(leia_multi_viewer_entry_count(false, true) == 2);
	CHECK(leia_multi_viewer_entry_count(false, false) == 2);
	CHECK(LEIA_MV_ENTRY_2D == 0 && LEIA_MV_ENTRY_3D == 1 && LEIA_MV_ENTRY_MULTI_VIEWER == 2);

	// The names (the runtime's choice names are their slugs). Three entries:
	// "2D", "Default (primary viewer)", "Multi-viewer" (choice names `2d`,
	// `default_primary_viewer`, `multi_viewer`). Two entries keep "LeiaSR"
	// (`leiasr`): there is no second 3D mode to tell it apart from.
	CHECK(strcmp(leia_multi_viewer_entry_name(0, 3), "2D") == 0);
	CHECK(strcmp(leia_multi_viewer_entry_name(1, 3), "Default (primary viewer)") == 0);
	CHECK(strcmp(leia_multi_viewer_entry_name(2, 3), "Multi-viewer") == 0);
	CHECK(strcmp(leia_multi_viewer_entry_name(3, 3), "?") == 0);
	CHECK(strcmp(leia_multi_viewer_entry_name(0, 2), "2D") == 0);
	CHECK(strcmp(leia_multi_viewer_entry_name(1, 2), "LeiaSR") == 0);
	CHECK(strcmp(leia_multi_viewer_entry_name(2, 2), "?") == 0); // not declared
	CHECK(strcmp(leia_multi_viewer_entry_name(1, 0), "LeiaSR") == 0); // no list yet
	// The help names the entries the setting acts on.
	CHECK(strstr(LEIA_MULTI_VIEWER_HELP, "'Multi-viewer'") != NULL);
	CHECK(strstr(LEIA_MULTI_VIEWER_HELP, "'Default (primary viewer)'") != NULL);
	CHECK(strstr(LEIA_MULTI_VIEWER_HELP, "LeiaSR multi-viewer") == NULL);

	// The default 3D entry (also where a stored choice that names no entry
	// lands): MULTI_VIEWER=on names "Multi-viewer" where it is declared;
	// everything else names entry 1.
	CHECK(leia_multi_viewer_default_entry(LEIA_MULTI_VIEWER_ON, 3) == LEIA_MV_ENTRY_MULTI_VIEWER);
	CHECK(leia_multi_viewer_default_entry(LEIA_MULTI_VIEWER_SYSTEM, 3) == LEIA_MV_ENTRY_3D);
	CHECK(leia_multi_viewer_default_entry(LEIA_MULTI_VIEWER_OFF, 3) == LEIA_MV_ENTRY_3D);
	CHECK(leia_multi_viewer_default_entry(LEIA_MULTI_VIEWER_ON, 2) == LEIA_MV_ENTRY_3D);
	CHECK(leia_multi_viewer_default_entry(LEIA_MULTI_VIEWER_SYSTEM, 2) == LEIA_MV_ENTRY_3D);
	CHECK(leia_multi_viewer_default_entry(LEIA_MULTI_VIEWER_OFF, 2) == LEIA_MV_ENTRY_3D);
	CHECK(leia_multi_viewer_default_entry(LEIA_MULTI_VIEWER_ON, 0) == LEIA_MV_ENTRY_3D);
	CHECK(leia_multi_viewer_default_entry((enum leia_multi_viewer)7, 3) == LEIA_MV_ENTRY_3D);

	// The entry in effect: a 3D entry of the list replaces it; 2D and an index
	// outside the list keep it.
	CHECK(leia_multi_viewer_latch_entry(1, 2, 3) == 2);
	CHECK(leia_multi_viewer_latch_entry(2, 1, 3) == 1);
	CHECK(leia_multi_viewer_latch_entry(2, 0, 3) == 2);
	CHECK(leia_multi_viewer_latch_entry(1, 0, 3) == 1);
	CHECK(leia_multi_viewer_latch_entry(1, 3, 3) == 1);
	CHECK(leia_multi_viewer_latch_entry(0, 0, 3) == 0);
	CHECK(leia_multi_viewer_latch_entry(0, 2, 3) == 2);
	CHECK(leia_multi_viewer_latch_entry(1, 2, 2) == 1); // not declared: ignored
	CHECK(leia_multi_viewer_latch_entry(0, 1, 2) == 1);
	CHECK(leia_multi_viewer_latch_entry(1, 1, 0) == 1); // no list yet

	// What an entry weaves. Three entries: the multi-viewer entry is ON
	// whatever the setting; "Default (primary viewer)" is the setting's system or off, and
	// follows the system with the setting on (which only names the default).
	for (int i = 0; i < 3; i++) {
		CHECK(leia_multi_viewer_for_entry(2, 3, (enum leia_multi_viewer)i) == LEIA_MULTI_VIEWER_ON);
	}
	CHECK(leia_multi_viewer_for_entry(1, 3, LEIA_MULTI_VIEWER_SYSTEM) == LEIA_MULTI_VIEWER_SYSTEM);
	CHECK(leia_multi_viewer_for_entry(1, 3, LEIA_MULTI_VIEWER_OFF) == LEIA_MULTI_VIEWER_OFF);
	CHECK(leia_multi_viewer_for_entry(1, 3, LEIA_MULTI_VIEWER_ON) == LEIA_MULTI_VIEWER_SYSTEM);
	CHECK(leia_multi_viewer_for_entry(0, 3, LEIA_MULTI_VIEWER_ON) == LEIA_MULTI_VIEWER_SYSTEM);
	CHECK(leia_multi_viewer_for_entry(9, 3, LEIA_MULTI_VIEWER_OFF) == LEIA_MULTI_VIEWER_OFF);
	CHECK(leia_multi_viewer_for_entry(1, 3, (enum leia_multi_viewer)7) == LEIA_MULTI_VIEWER_SYSTEM);
	// Two entries (no contract, or an SR runtime without the feature): the
	// setting is the only switch, exactly as before.
	for (uint32_t e = 0; e < 4; e++) {
		CHECK(leia_multi_viewer_for_entry(e, 2, LEIA_MULTI_VIEWER_SYSTEM) == LEIA_MULTI_VIEWER_SYSTEM);
		CHECK(leia_multi_viewer_for_entry(e, 2, LEIA_MULTI_VIEWER_ON) == LEIA_MULTI_VIEWER_ON);
		CHECK(leia_multi_viewer_for_entry(e, 2, LEIA_MULTI_VIEWER_OFF) == LEIA_MULTI_VIEWER_OFF);
		CHECK(leia_multi_viewer_for_entry(e, 0, LEIA_MULTI_VIEWER_ON) == LEIA_MULTI_VIEWER_ON);
	}
	CHECK(leia_multi_viewer_for_entry(1, 2, (enum leia_multi_viewer)7) == LEIA_MULTI_VIEWER_SYSTEM);

	// A live switch, end to end: default entry -> latched entry -> weaver value.
	{
		const uint32_t n = leia_multi_viewer_entry_count(true, true);
		uint32_t e = leia_multi_viewer_default_entry(LEIA_MULTI_VIEWER_SYSTEM, n);
		CHECK(leia_multi_viewer_for_entry(e, n, LEIA_MULTI_VIEWER_SYSTEM) == LEIA_MULTI_VIEWER_SYSTEM);
		e = leia_multi_viewer_latch_entry(e, LEIA_MV_ENTRY_MULTI_VIEWER, n); // the user picks multi-viewer
		CHECK(leia_multi_viewer_for_entry(e, n, LEIA_MULTI_VIEWER_SYSTEM) == LEIA_MULTI_VIEWER_ON);
		e = leia_multi_viewer_latch_entry(e, LEIA_MV_ENTRY_2D, n); // the app goes to 2D
		CHECK(leia_multi_viewer_for_entry(e, n, LEIA_MULTI_VIEWER_SYSTEM) == LEIA_MULTI_VIEWER_ON);
		e = leia_multi_viewer_latch_entry(e, LEIA_MV_ENTRY_3D, n); // and back to "Default (primary viewer)"
		CHECK(leia_multi_viewer_for_entry(e, n, LEIA_MULTI_VIEWER_SYSTEM) == LEIA_MULTI_VIEWER_SYSTEM);
	}

	if (g_failures == 0) {
		printf("test_multi_viewer: all checks passed\n");
	}
	return g_failures == 0 ? 0 : 1;
}
