// Copyright 2026, Leia Inc / DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Keeping the plug-in's code mapped while SR still holds pointers into
 *         it, and bounding an SR teardown that may never return.
 *
 * Two helpers for leiasr_lnx_release_context() (leia_sr_linux_sdk.c), kept
 * free of SR calls so tests/test_sr_unload_linux.c can exercise them for real.
 *
 * ## Why the module is pinned
 *
 * An SR context registers callbacks (system events, eye pairs, SDK log) whose
 * code lives in this .so, and its SDK threads keep running until the context
 * is destroyed. Whenever a context is left alive instead -- a weaver still
 * uses it, SRService died and srDestroyInstance could block (R-W10), or the
 * teardown below timed out -- a dlclose() by the runtime (it unloads a
 * declined plug-in) would unmap that code, and the next callback would jump
 * into unmapped memory. The generation fence cannot help: it lives in the
 * unmapped code too. So the module takes an extra reference on itself with
 * RTLD_NODELETE, and dlclose() then leaves it mapped (and runs neither its ELF
 * destructor nor its atexit hooks; at exit they run in the usual order).
 *
 * On glibc a dlclose() runs the module's ELF destructor first and its atexit
 * hooks (registered from inside the .so, so bound to its __dso_handle and run
 * by __cxa_finalize) after it; at process exit the order is the reverse.
 *
 * ## Why the teardown is bounded
 *
 * srDestroyInstance joins SDK threads. If SRService hangs while still
 * connected, or its invalidation event has not arrived yet, the join can block
 * forever, and release runs on the service's plug-in scan path, where the
 * runtime allows no unbounded wait (docs/reference/workspace-stability.md in
 * displayxr-runtime). The teardown runs on a detached thread and the caller
 * waits a bounded time; on timeout it forgets the handles and pins the module,
 * so the straggler thread's code stays mapped for as long as it runs.
 */

#pragma once

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Make the module that contains @p addr permanent: an extra reference with
 * RTLD_NODELETE, never dropped, so no dlclose() unmaps it. Returns true on
 * success; on failure *@p why (if non-NULL) names the failing step.
 * Idempotent: pinning twice is harmless (only one reference matters).
 * In leia_sr_unload_linux.c (dladdr needs _GNU_SOURCE, kept to that file).
 */
bool
leia_lnx_module_pin(const void *addr, const char **why);

/*!
 * One bounded job. Shared by the waiting caller and the worker thread; the
 * last of the two to let go frees it, so a timed-out caller can return while
 * the worker is still blocked inside @ref fn.
 */
struct leia_lnx_bounded_job
{
	void (*fn)(void *arg);
	void *arg;
	pthread_mutex_t mtx;
	pthread_cond_t cv;
	bool done;
	atomic_int refs;
};

static inline void
leia_lnx_bounded_job_unref(struct leia_lnx_bounded_job *job)
{
	if (atomic_fetch_sub(&job->refs, 1) == 1) {
		pthread_cond_destroy(&job->cv);
		pthread_mutex_destroy(&job->mtx);
		free(job);
	}
}

static inline void *
leia_lnx_bounded_job_main(void *p)
{
	struct leia_lnx_bounded_job *job = (struct leia_lnx_bounded_job *)p;
	job->fn(job->arg);
	pthread_mutex_lock(&job->mtx);
	job->done = true;
	pthread_cond_signal(&job->cv);
	pthread_mutex_unlock(&job->mtx);
	leia_lnx_bounded_job_unref(job);
	return NULL;
}

//! What leia_lnx_run_bounded() did.
enum leia_lnx_bounded_result
{
	LEIA_LNX_BOUNDED_DONE = 0,      //!< @p fn returned within the time limit
	LEIA_LNX_BOUNDED_TIMED_OUT,     //!< @p fn is still running on a detached thread
	LEIA_LNX_BOUNDED_NO_THREAD,     //!< no thread could be started: @p fn did not run
};

/*!
 * Run @p fn(@p arg) on a detached thread and wait at most @p timeout_ms for
 * it. On TIMED_OUT the thread keeps running and @p arg must stay valid until
 * @p fn returns (pass heap memory @p fn frees itself). On NO_THREAD @p fn has
 * not run; the caller decides whether to run it inline.
 */
static inline enum leia_lnx_bounded_result
leia_lnx_run_bounded(void (*fn)(void *arg), void *arg, uint32_t timeout_ms)
{
	struct leia_lnx_bounded_job *job = (struct leia_lnx_bounded_job *)calloc(1, sizeof(*job));
	if (job == NULL) {
		return LEIA_LNX_BOUNDED_NO_THREAD;
	}
	job->fn = fn;
	job->arg = arg;
	atomic_init(&job->refs, 2);
	pthread_mutex_init(&job->mtx, NULL);
	pthread_condattr_t ca;
	pthread_condattr_init(&ca);
	pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
	pthread_cond_init(&job->cv, &ca);
	pthread_condattr_destroy(&ca);

	pthread_attr_t ta;
	pthread_attr_init(&ta);
	pthread_attr_setdetachstate(&ta, PTHREAD_CREATE_DETACHED);
	pthread_t thread;
	const int rc = pthread_create(&thread, &ta, leia_lnx_bounded_job_main, job);
	pthread_attr_destroy(&ta);
	if (rc != 0) {
		atomic_store(&job->refs, 1);
		leia_lnx_bounded_job_unref(job);
		return LEIA_LNX_BOUNDED_NO_THREAD;
	}

	struct timespec deadline;
	clock_gettime(CLOCK_MONOTONIC, &deadline);
	deadline.tv_sec += timeout_ms / 1000u;
	deadline.tv_nsec += (long)(timeout_ms % 1000u) * 1000000L;
	if (deadline.tv_nsec >= 1000000000L) {
		deadline.tv_sec += 1;
		deadline.tv_nsec -= 1000000000L;
	}
	pthread_mutex_lock(&job->mtx);
	while (!job->done) {
		if (pthread_cond_timedwait(&job->cv, &job->mtx, &deadline) == ETIMEDOUT) {
			break;
		}
	}
	const bool done = job->done;
	pthread_mutex_unlock(&job->mtx);
	leia_lnx_bounded_job_unref(job);
	return done ? LEIA_LNX_BOUNDED_DONE : LEIA_LNX_BOUNDED_TIMED_OUT;
}

#ifdef __cplusplus
}
#endif
