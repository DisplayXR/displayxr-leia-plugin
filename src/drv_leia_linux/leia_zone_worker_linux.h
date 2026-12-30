// Copyright 2026, Leia Inc / DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The zone-mask read collector thread of the Linux display processor.
 *
 * A published mask's content is read asynchronously (a compute pass submitted
 * inside publish_local_zone_mask). Its result must become the instance's lens
 * vote within a few milliseconds even when NO later call reaches the display
 * processor: on the window-object route an all-zero mask is published once and
 * then nothing is woven, so neither another publish nor process_atlas comes
 * (DS1, #706 probe: the lens stayed 3D until something was woven again). So a
 * worker thread per instance waits on the read's fence and collects it.
 *
 * Generic over the actual work (callbacks), so the timing is unit-testable
 * without Vulkan (tests/test_lens_owner_linux.c). The caller's lock (the DP's
 * zone lock) guards the state the callbacks read; the worker holds it except
 * while it waits:
 *
 *  - has_work(ctx)       lock held: a read is in flight
 *  - prepare(ctx)        lock held: snapshot what wait() waits on
 *  - wait(ctx, ns)       lock NOT held: wait until a read finished or ns passed
 *  - collect(ctx)        lock held: collect finished reads, cast their results
 *  - owed(ctx, &at_ns)   lock held: a failed cast to retry at monotonic at_ns
 *  - tick(ctx)           lock NOT held: periodic work (hold expiry)
 *
 * The worker is then the ONLY collector, so nobody resets a fence it waits on.
 * Never blocks a frame: the frame path only signals it.
 */

#pragma once

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

//! How long one wait() lasts at most before the worker ticks and looks again.
#define LEIA_ZONE_WORKER_WAIT_NS 20000000ull

struct leia_zone_worker
{
	pthread_t thread;
	pthread_cond_t cv;  //!< signalled on a new read, an owed cast and stop
	pthread_mutex_t *lock; //!< the caller's lock (not owned)
	bool running;
	bool stop;
	void *ctx;
	bool (*has_work)(void *ctx);
	void (*prepare)(void *ctx);
	void (*wait)(void *ctx, uint64_t timeout_ns);
	void (*collect)(void *ctx);
	bool (*owed)(void *ctx, uint64_t *out_at_ns);
	void (*tick)(void *ctx);
};

static inline uint64_t
leia_zone_worker_now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static inline void *
leia_zone_worker_main(void *arg)
{
	struct leia_zone_worker *w = (struct leia_zone_worker *)arg;
	pthread_mutex_lock(w->lock);
	while (!w->stop) {
		uint64_t at = 0;
		if (w->has_work(w->ctx)) {
			w->prepare(w->ctx);
			pthread_mutex_unlock(w->lock);
			w->wait(w->ctx, LEIA_ZONE_WORKER_WAIT_NS);
			if (w->tick != NULL) {
				w->tick(w->ctx);
			}
			pthread_mutex_lock(w->lock);
			w->collect(w->ctx);
		} else if (w->owed != NULL && w->owed(w->ctx, &at)) {
			const uint64_t now = leia_zone_worker_now_ns();
			if (now < at) {
				// cv runs on CLOCK_MONOTONIC (leia_zone_worker_start).
				struct timespec ts;
				ts.tv_sec = (time_t)(at / 1000000000ull);
				ts.tv_nsec = (long)(at % 1000000000ull);
				(void)pthread_cond_timedwait(&w->cv, w->lock, &ts);
			}
			w->collect(w->ctx); // retries the owed cast once due
		} else {
			pthread_cond_wait(&w->cv, w->lock);
		}
	}
	pthread_mutex_unlock(w->lock);
	return NULL;
}

//! Start the worker (callbacks and ctx filled in, @p lock the caller's).
static inline bool
leia_zone_worker_start(struct leia_zone_worker *w, pthread_mutex_t *lock)
{
	pthread_condattr_t ca;
	if (pthread_condattr_init(&ca) != 0) {
		return false;
	}
	(void)pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
	const bool cv_ok = pthread_cond_init(&w->cv, &ca) == 0;
	pthread_condattr_destroy(&ca);
	if (!cv_ok) {
		return false;
	}
	w->lock = lock;
	w->stop = false;
	if (pthread_create(&w->thread, NULL, leia_zone_worker_main, w) != 0) {
		pthread_cond_destroy(&w->cv);
		return false;
	}
	w->running = true;
	return true;
}

//! Wake the worker (a read was submitted, or a cast is owed). Lock held.
static inline void
leia_zone_worker_notify(struct leia_zone_worker *w)
{
	if (w->running) {
		pthread_cond_signal(&w->cv);
	}
}

//! Stop and join the worker. Lock NOT held. A wait() in progress ends within
//! its timeout.
static inline void
leia_zone_worker_stop(struct leia_zone_worker *w)
{
	if (!w->running) {
		return;
	}
	pthread_mutex_lock(w->lock);
	w->stop = true;
	pthread_cond_signal(&w->cv);
	pthread_mutex_unlock(w->lock);
	pthread_join(w->thread, NULL);
	pthread_cond_destroy(&w->cv);
	w->running = false;
}

#ifdef __cplusplus
}
#endif
