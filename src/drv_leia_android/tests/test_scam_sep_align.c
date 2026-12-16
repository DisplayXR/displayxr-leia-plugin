// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Host unit test: the start alignment of the front pair's two lenses
 *         (leia_scam_sep_align_look) on simulated lenses, the following one
 *         delayed through longer frames.
 */

#include "leia_scam_separate.h"

#include <stdio.h>
#include <stdlib.h>

static int fails;
#define CHECK(x, ...)                                                                                                  \
	do {                                                                                                           \
		if (!(x)) {                                                                                            \
			fails++;                                                                                       \
			printf("FAIL %s:%d " #x " ", __FILE__, __LINE__);                                              \
			printf(__VA_ARGS__);                                                                           \
			printf("\n");                                                                                  \
		}                                                                                                      \
	} while (0)

#define P 16664000LL

static int64_t
fold(int64_t g)
{
	g %= P;
	return g > P / 2 ? g - P : g < -P / 2 ? g + P : g;
}

// follow: part of the asked time the camera really adds. drift: ns per second.
static enum leia_scam_sep_align_state
run(int64_t start, double follow, double drift, double secs, int *corrections, int64_t *end)
{
	struct leia_scam_sep_align a = {0};
	double gap = (double)start;
	int64_t busy = 0;
	*corrections = 0;
	for (int64_t t = 1; t < (int64_t)(secs * 1e9); t += 16000000) {
		gap += drift * 0.016;
		if (t < busy) {
			continue;
		}
		const int64_t noise = (rand() % 3 - 1) * 1000;
		const int64_t add = leia_scam_sep_align_look(&a, t, fold((int64_t)gap) + noise, P);
		CHECK(add >= 0 && add <= P / LEIA_SCAM_SEP_ALIGN_FRAMES + 1, "add %lld", (long long)add);
		if (add > 0) {
			(*corrections)++;
			gap += follow * (double)add * LEIA_SCAM_SEP_ALIGN_FRAMES;
			busy = t + 600000000;
		}
	}
	*end = fold((int64_t)gap);
	return a.state;
}

int
main(void)
{
	int n;
	int64_t e;
	for (int64_t g = -P; g <= P; g += 100000) { // every start offset: one correction, aligned
		const enum leia_scam_sep_align_state s = run(g, 1.0, 0, 30, &n, &e);
		CHECK(s == LEIA_SCAM_SEP_ALIGN_DONE, "start %lld state %d", (long long)g, s);
		CHECK(llabs(e) <= LEIA_SCAM_SEP_ALIGN_DONE_NS, "start %lld end %lld", (long long)g, (long long)e);
		CHECK(n == (llabs(fold(g)) > LEIA_SCAM_SEP_ALIGN_DONE_NS + 1000 ? 1 : n) && n <= 1, "start %lld n %d",
		      (long long)g, n);
	}
	// A camera that ignores the asked time: LEIA_SCAM_SEP_ALIGN_TRIES tries, then left alone.
	CHECK(run(6501000, 0.0, 0, 60, &n, &e) == LEIA_SCAM_SEP_ALIGN_FAILED, "ignored");
	CHECK(n == LEIA_SCAM_SEP_ALIGN_TRIES && fold(e - 6501000) == 0, "n %d e %lld", n, (long long)e);
	// One that adds 95 % of it: more than one try, still aligned.
	CHECK(run(1184000, 0.95, 0, 30, &n, &e) == LEIA_SCAM_SEP_ALIGN_DONE, "partial n %d", n);
	CHECK(llabs(e) <= LEIA_SCAM_SEP_ALIGN_DONE_NS && n >= 2, "n %d e %lld", n, (long long)e);
	// A slow drift either way stays bounded, with no correction sooner than the wait.
	for (int sgn = -1; sgn <= 1; sgn += 2) {
		run(3000000, 1.0, sgn * 30000.0, 300, &n, &e);
		CHECK(llabs(e) <= LEIA_SCAM_SEP_ALIGN_REDO_NS + 100000, "drift end %lld", (long long)e);
		CHECK(n <= 31, "drift n %d", n);
	}
	// Nothing is asked while the gap still moves between looks; once two looks agree, it is.
	struct leia_scam_sep_align a = {0};
	int64_t t = 1000000000;
	for (int i = 0; i < 20; i++, t += LEIA_SCAM_SEP_ALIGN_LOOK_NS) {
		CHECK(leia_scam_sep_align_look(&a, t, 2000000 + i * 2 * LEIA_SCAM_SEP_ALIGN_STABLE_NS, P) == 0, "moving %d",
		      i);
	}
	CHECK(a.tries == 0, "moving tries %d", a.tries);
	CHECK(leia_scam_sep_align_look(&a, t, 4000000, P) == 0, "first steady look");
	CHECK(leia_scam_sep_align_look(&a, t + LEIA_SCAM_SEP_ALIGN_LOOK_NS / 2, 4000000, P) == 0, "look too soon");
	CHECK(leia_scam_sep_align_look(&a, t + LEIA_SCAM_SEP_ALIGN_LOOK_NS, 4000000, P) > 0, "steady");
	printf("test_scam_sep_align: %s\n", fails ? "FAILED" : "all checks passed");
	return fails != 0;
}
