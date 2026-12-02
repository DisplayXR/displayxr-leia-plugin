// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Host unit test: holding a camera open back while the platform would
 *         refuse it (leia_camera_access_gate).
 */

#include "leia_camera_access_gate.h"

#include <stdio.h>

static int g_fail = 0;

#define CHECK(cond)                                                                                                    \
	do {                                                                                                           \
		if (!(cond)) {                                                                                         \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                 \
			g_fail++;                                                                                      \
		}                                                                                                      \
	} while (0)

#define MS(x) ((int64_t)(x) * 1000 * 1000)

static void
test_no_slot_or_allowed_opens_at_once(void)
{
	struct leia_cag g;
	enum leia_cag_event ev;
	int64_t held;
	const int answers[] = {LEIA_CAG_UNKNOWN, LEIA_CAG_ALLOWED, LEIA_CAG_DENIED, 17, -1};
	for (unsigned i = 0; i < sizeof(answers) / sizeof(answers[0]); i++) {
		leia_cag_reset(&g);
		CHECK(leia_cag_before_open(&g, answers[i], MS(1000), &ev, &held) == LEIA_CAG_OPEN);
		CHECK(ev == LEIA_CAG_EVENT_NONE);
		CHECK(held == 0);
		CHECK(g.hold_start_ns == 0);
	}
}

static void
test_waiting_holds_until_allowed(void)
{
	struct leia_cag g;
	enum leia_cag_event ev;
	int64_t held;
	leia_cag_reset(&g);

	CHECK(leia_cag_before_open(&g, LEIA_CAG_WAITING, MS(1000), &ev, &held) == LEIA_CAG_HOLD);
	CHECK(ev == LEIA_CAG_EVENT_HOLD_BEGAN);
	// Every later WAITING within the budget holds, silently.
	for (int t = 1050; t < 5200; t += 50) {
		CHECK(leia_cag_before_open(&g, LEIA_CAG_WAITING, MS(t), &ev, &held) == LEIA_CAG_HOLD);
		CHECK(ev == LEIA_CAG_EVENT_NONE);
	}
	// The platform applied the state: one LIFTED with the time held.
	CHECK(leia_cag_before_open(&g, LEIA_CAG_ALLOWED, MS(5230), &ev, &held) == LEIA_CAG_OPEN);
	CHECK(ev == LEIA_CAG_EVENT_LIFTED);
	CHECK(held == MS(4230));
	// 1 (began) + 83 (1050..5150 step 50) + 1 (the answer that lifted it).
	CHECK(g.held_checks == 85);
	CHECK(!leia_cag_after_open(&g, true, LEIA_CAG_ALLOWED));
	CHECK(!g.distrust);

	// A later open is a fresh question.
	CHECK(leia_cag_before_open(&g, LEIA_CAG_ALLOWED, MS(9000), &ev, &held) == LEIA_CAG_OPEN);
	CHECK(ev == LEIA_CAG_EVENT_NONE);
	CHECK(leia_cag_before_open(&g, LEIA_CAG_WAITING, MS(9100), &ev, &held) == LEIA_CAG_HOLD);
	CHECK(ev == LEIA_CAG_EVENT_HOLD_BEGAN);
}

static void
test_budget_bounds_the_hold(void)
{
	struct leia_cag g;
	enum leia_cag_event ev;
	int64_t held;
	leia_cag_reset(&g);

	CHECK(leia_cag_before_open(&g, LEIA_CAG_WAITING, MS(100), &ev, &held) == LEIA_CAG_HOLD);
	CHECK(leia_cag_before_open(&g, LEIA_CAG_WAITING, MS(100) + LEIA_CAG_BUDGET_NS - 1, &ev, &held) ==
	      LEIA_CAG_HOLD);
	CHECK(leia_cag_before_open(&g, LEIA_CAG_WAITING, MS(100) + LEIA_CAG_BUDGET_NS, &ev, &held) == LEIA_CAG_OPEN);
	CHECK(ev == LEIA_CAG_EVENT_BUDGET_SPENT);
	CHECK(held == LEIA_CAG_BUDGET_NS);
	CHECK(g.held_checks == 3);
	// The open is refused (the usual case: the consumer's app is not in front).
	CHECK(!leia_cag_after_open(&g, false, LEIA_CAG_WAITING));
	// From here every attempt opens: the retry loop behaves as without the gate.
	for (int i = 1; i < 20; i++) {
		CHECK(leia_cag_before_open(&g, LEIA_CAG_WAITING, MS(100) + LEIA_CAG_BUDGET_NS + MS(250 * i), &ev,
		                           &held) == LEIA_CAG_OPEN);
		CHECK(ev == LEIA_CAG_EVENT_NONE);
		CHECK(!leia_cag_after_open(&g, false, LEIA_CAG_WAITING));
	}
	CHECK(!g.distrust);
	// The answer moved: the gate is whole again, and holds a later WAITING.
	CHECK(leia_cag_before_open(&g, LEIA_CAG_ALLOWED, MS(20000), &ev, &held) == LEIA_CAG_OPEN);
	CHECK(ev == LEIA_CAG_EVENT_NONE);
	CHECK(!leia_cag_after_open(&g, true, LEIA_CAG_ALLOWED));
	CHECK(leia_cag_before_open(&g, LEIA_CAG_WAITING, MS(30000), &ev, &held) == LEIA_CAG_HOLD);
	CHECK(ev == LEIA_CAG_EVENT_HOLD_BEGAN);
}

static void
test_open_through_while_waiting_ends_the_trust(void)
{
	struct leia_cag g;
	enum leia_cag_event ev;
	int64_t held;
	leia_cag_reset(&g);

	CHECK(leia_cag_before_open(&g, LEIA_CAG_WAITING, MS(0) + 5, &ev, &held) == LEIA_CAG_HOLD);
	CHECK(leia_cag_before_open(&g, LEIA_CAG_WAITING, 5 + LEIA_CAG_BUDGET_NS, &ev, &held) == LEIA_CAG_OPEN);
	CHECK(ev == LEIA_CAG_EVENT_BUDGET_SPENT);
	// The camera service let it through although the answer said WAITING.
	CHECK(leia_cag_after_open(&g, true, LEIA_CAG_WAITING));
	CHECK(g.distrust);
	// Reported once, and never held again in this camera's life.
	CHECK(!leia_cag_after_open(&g, true, LEIA_CAG_WAITING));
	for (int i = 0; i < 5; i++) {
		CHECK(leia_cag_before_open(&g, LEIA_CAG_WAITING, MS(60000 + i), &ev, &held) == LEIA_CAG_OPEN);
		CHECK(ev == LEIA_CAG_EVENT_NONE);
	}
}

static void
test_denied_during_a_hold_ends_it(void)
{
	struct leia_cag g;
	enum leia_cag_event ev;
	int64_t held;
	leia_cag_reset(&g);
	CHECK(leia_cag_before_open(&g, LEIA_CAG_WAITING, MS(10), &ev, &held) == LEIA_CAG_HOLD);
	// The user revoked the permission meanwhile: open (and fail) as before.
	CHECK(leia_cag_before_open(&g, LEIA_CAG_DENIED, MS(500), &ev, &held) == LEIA_CAG_OPEN);
	CHECK(ev == LEIA_CAG_EVENT_LIFTED);
	CHECK(held == MS(490));
	CHECK(g.held_checks == 2);
	CHECK(!leia_cag_after_open(&g, false, LEIA_CAG_DENIED));
}

static void
test_stamp_zero_is_a_valid_start(void)
{
	struct leia_cag g;
	enum leia_cag_event ev;
	int64_t held;
	leia_cag_reset(&g);
	CHECK(leia_cag_before_open(&g, LEIA_CAG_WAITING, 0, &ev, &held) == LEIA_CAG_HOLD);
	CHECK(ev == LEIA_CAG_EVENT_HOLD_BEGAN);
	CHECK(leia_cag_before_open(&g, LEIA_CAG_WAITING, MS(50), &ev, &held) == LEIA_CAG_HOLD);
	CHECK(ev == LEIA_CAG_EVENT_NONE); // not a second "began"
}

int
main(void)
{
	test_no_slot_or_allowed_opens_at_once();
	test_waiting_holds_until_allowed();
	test_budget_bounds_the_hold();
	test_open_through_while_waiting_ends_the_trust();
	test_denied_during_a_hold_ends_it();
	test_stamp_zero_is_a_valid_start();
	if (g_fail != 0) {
		fprintf(stderr, "%d check(s) failed\n", g_fail);
		return 1;
	}
	printf("camera access gate: all checks passed\n");
	return 0;
}
