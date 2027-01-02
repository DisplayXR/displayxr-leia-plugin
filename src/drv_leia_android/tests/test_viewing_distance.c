// Copyright 2027, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Host test of the nominal viewing distance's choice and record.
 */

#include "leia_viewing_distance.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(x)                                                                                                       \
	do {                                                                                                           \
		if (!(x)) {                                                                                            \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                                             \
			fails++;                                                                                       \
		}                                                                                                      \
	} while (0)

#define PATH "test_viewing_distance.rec"

static void
put(const char *text)
{
	FILE *f = fopen(PATH, "w");
	if (f != NULL) {
		fputs(text, f);
		fclose(f);
	}
}

#define WRITERS 4
#define ROUNDS 2000

// Keeps replacing the record; counts the stores and loads that failed.
static void *
writer(void *arg)
{
	const int id = *(const int *)arg;
	long bad = 0;
	for (int i = 0; i < ROUNDS; i++) {
		bad += !leia_vd_store(PATH, 300.0f + (float)(10 * id + i % 7));
		bad += leia_vd_load(PATH) == 0.0f;
	}
	return (void *)bad;
}

int
main(void)
{
	// Range.
	CHECK(leia_vd_valid(LEIA_VD_MIN_MM) && leia_vd_valid(LEIA_VD_MAX_MM));
	CHECK(!leia_vd_valid(0.0f) && !leia_vd_valid(99.0f) && !leia_vd_valid(3001.0f));
	CHECK(!leia_vd_valid(NAN) && !leia_vd_valid(INFINITY) && !leia_vd_valid(-400.0f));

	// Explicit, else calculated, else nothing.
	CHECK(leia_vd_from_sdk(420.0f, 610.0f) == 420.0f);
	CHECK(leia_vd_from_sdk(0.0f, 610.0f) == 610.0f);
	CHECK(leia_vd_from_sdk(5.0f, 610.0f) == 610.0f);
	CHECK(leia_vd_from_sdk(0.0f, 0.0f) == 0.0f);
	CHECK(leia_vd_from_sdk(NAN, INFINITY) == 0.0f);

	// Override, else stored, else the fallback.
	CHECK(leia_vd_choose(500.0f, 420.0f) == 500.0f);
	CHECK(leia_vd_choose(0.0f, 420.0f) == 420.0f);
	CHECK(leia_vd_choose(0.0f, 0.0f) == LEIA_VD_FALLBACK_MM);
	CHECK(leia_vd_choose(1.0f, NAN) == LEIA_VD_FALLBACK_MM);

	// Record: absent, stored, read back, replaced.
	(void)remove(PATH);
	CHECK(leia_vd_load(PATH) == 0.0f);
	CHECK(leia_vd_load(NULL) == 0.0f && leia_vd_load("") == 0.0f);
	CHECK(leia_vd_store(PATH, 412.34f));
	CHECK(fabsf(leia_vd_load(PATH) - 412.3f) < 0.001f);
	CHECK(leia_vd_store(PATH, 412.34f));
	CHECK(leia_vd_store(PATH, 380.0f));
	CHECK(leia_vd_load(PATH) == 380.0f);

	// A value out of range is refused and leaves the record alone.
	CHECK(!leia_vd_store(PATH, 20.0f));
	CHECK(leia_vd_load(PATH) == 380.0f);
	CHECK(!leia_vd_store(NULL, 380.0f));
	CHECK(!leia_vd_store("no/such/dir/rec", 380.0f));

	// Several writers at once: no store fails, and no reader finds the record
	// missing or cut short.
	pthread_t threads[WRITERS];
	int ids[WRITERS];
	for (int i = 0; i < WRITERS; i++) {
		ids[i] = i;
		CHECK(pthread_create(&threads[i], NULL, writer, &ids[i]) == 0);
	}
	for (int i = 0; i < WRITERS; i++) {
		void *bad_count = NULL;
		CHECK(pthread_join(threads[i], &bad_count) == 0);
		CHECK(bad_count == NULL);
	}

	// Not a record of ours, cut short, or out of range.
	const char *bad[] = {"", "v1", "v1 38", "v2 3800\n", "3800\n", "v1 20\n", "v1 9999999\n", "v1 38x0\n"};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		put(bad[i]);
		CHECK(leia_vd_load(PATH) == 0.0f);
	}
	(void)remove(PATH);

	printf(fails == 0 ? "test_viewing_distance: PASS\n" : "test_viewing_distance: FAIL\n");
	return fails == 0 ? 0 : 1;
}
