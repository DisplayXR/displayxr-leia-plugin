// Copyright 2026, Leia Inc / DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Unit test for leia_sr_unload_linux.h, run for real: a module that
 *         pins itself stays mapped across dlclose(), and a job that blocks
 *         past its time limit returns control to the caller and still
 *         finishes (and frees its argument) on its own thread later.
 */

#include "leia_sr_unload_linux.h"

#include <dlfcn.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#ifndef TEST_SR_UNLOAD_MODULE
#error "TEST_SR_UNLOAD_MODULE must name the test module's path"
#endif

static int g_failures;

#define CHECK(cond)                                                                                                    \
	do {                                                                                                           \
		if (!(cond)) {                                                                                         \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);                       \
			g_failures++;                                                                                  \
		}                                                                                                      \
	} while (0)

static int64_t
now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void
test_pin(void)
{
	// Control: without a pin, dlclose() unmaps the module.
	void *h = dlopen(TEST_SR_UNLOAD_MODULE, RTLD_NOW);
	CHECK(h != NULL);
	if (h == NULL) {
		fprintf(stderr, "dlopen: %s\n", dlerror());
		return;
	}
	dlclose(h);
	CHECK(dlopen(TEST_SR_UNLOAD_MODULE, RTLD_NOW | RTLD_NOLOAD) == NULL);

	// Pinned: the module survives the dlclose() that balances its load, and
	// its code still runs (an SR callback into it would not fault).
	h = dlopen(TEST_SR_UNLOAD_MODULE, RTLD_NOW);
	CHECK(h != NULL);
	bool (*pin_self)(void) = (bool (*)(void))dlsym(h, "test_module_pin_self");
	int (*answer)(void) = (int (*)(void))dlsym(h, "test_module_answer");
	CHECK(pin_self != NULL && answer != NULL);
	if (pin_self == NULL || answer == NULL) {
		return;
	}
	CHECK(pin_self());
	CHECK(pin_self()); // idempotent
	dlclose(h);
	void *still = dlopen(TEST_SR_UNLOAD_MODULE, RTLD_NOW | RTLD_NOLOAD);
	CHECK(still != NULL);
	CHECK(answer() == 42);

	// An address outside any module cannot be pinned.
	const char *why = NULL;
	int on_stack = 0;
	CHECK(!leia_lnx_module_pin(&on_stack, &why));
	CHECK(why != NULL);
}

struct job_arg
{
	sem_t *gate; //!< NULL: return at once
	atomic_int *finished;
};

static void
job(void *p)
{
	struct job_arg *a = (struct job_arg *)p;
	if (a->gate != NULL) {
		sem_wait(a->gate); // ~ srDestroyInstance blocked on a hung SRService
	}
	atomic_fetch_add(a->finished, 1);
	free(a); // the job owns its argument, as the SR teardown job does
}

static void
test_bounded(void)
{
	// A teardown that finishes in time: DONE, and it has run.
	atomic_int finished = 0;
	struct job_arg *a = malloc(sizeof(*a));
	*a = (struct job_arg){.gate = NULL, .finished = &finished};
	CHECK(leia_lnx_run_bounded(job, a, 2000) == LEIA_LNX_BOUNDED_DONE);
	CHECK(atomic_load(&finished) == 1);

	// A teardown that blocks: the caller gets control back at the limit,
	// not later, and the job is left running.
	sem_t gate;
	sem_init(&gate, 0, 0);
	a = malloc(sizeof(*a));
	*a = (struct job_arg){.gate = &gate, .finished = &finished};
	const int64_t t0 = now_ms();
	CHECK(leia_lnx_run_bounded(job, a, 150) == LEIA_LNX_BOUNDED_TIMED_OUT);
	const int64_t waited = now_ms() - t0;
	CHECK(waited >= 140 && waited < 1500);
	CHECK(atomic_load(&finished) == 1);

	// Once SR lets go, the straggler finishes and frees what it owns (the
	// shared job record is freed by whichever side lets go last; ASan /
	// valgrind runs of this test check that).
	sem_post(&gate);
	const int64_t deadline = now_ms() + 2000;
	while (atomic_load(&finished) != 2 && now_ms() < deadline) {
		struct timespec ts = {0, 1000000};
		nanosleep(&ts, NULL);
	}
	CHECK(atomic_load(&finished) == 2);
	struct timespec settle = {0, 20000000};
	nanosleep(&settle, NULL); // let the detached thread drop its reference
	sem_destroy(&gate);
}

int
main(void)
{
	test_pin();
	test_bounded();
	if (g_failures != 0) {
		fprintf(stderr, "test_sr_unload_linux: %d failure(s)\n", g_failures);
		return 1;
	}
	printf("test_sr_unload_linux: all checks passed\n");
	return 0;
}
