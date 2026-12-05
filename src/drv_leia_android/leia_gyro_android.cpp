// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The device gyroscope on its own thread, into a rate ring.
 * @ingroup drv_leia_android
 */

#include "leia_gyro_android.h"
#include "leia_gyro_ring.h"

#include <android/looper.h>
#include <android/sensor.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

namespace {

//! 200 Hz: the most an app gets without HIGH_SAMPLING_RATE_SENSORS.
constexpr int32_t kPeriodUs = 5000;
constexpr int kIdent = 1;

/*!
 * The sensor manager for this process. ASensorManager_getInstanceForPackage
 * wants the calling package's name (its app-op checks use it): this process's
 * name is that package for an app process (/proc/self/cmdline, up to a ':'
 * for a named sub-process). Without one, the deprecated unnamed instance.
 */
ASensorManager *
sensor_manager()
{
	char name[256] = {};
	FILE *f = fopen("/proc/self/cmdline", "rb");
	if (f != nullptr) {
		const size_t n = fread(name, 1, sizeof(name) - 1, f);
		fclose(f);
		name[n < sizeof(name) ? n : sizeof(name) - 1] = '\0';
		char *colon = strchr(name, ':');
		if (colon != nullptr) {
			*colon = '\0';
		}
	}
	if (name[0] != '\0' && strchr(name, '/') == nullptr) {
		ASensorManager *m = ASensorManager_getInstanceForPackage(name);
		if (m != nullptr) {
			return m;
		}
	}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
	return ASensorManager_getInstance();
#pragma clang diagnostic pop
}

} // namespace

struct leia_gyro_android
{
	std::mutex mu; //!< the ring
	leia_gyro_ring ring{};
	uint64_t events{0};
	std::thread th;
	std::atomic<bool> quit{false};
	std::atomic<ALooper *> looper{nullptr};
	bool running{false};
	std::mutex life_mu; //!< start / stop
};

extern "C" bool
leia_gyro_android_available(void)
{
	static std::once_flag once;
	static bool have = false;
	std::call_once(once, [] {
		ASensorManager *m = sensor_manager();
		have = m != nullptr && ASensorManager_getDefaultSensor(m, ASENSOR_TYPE_GYROSCOPE) != nullptr;
	});
	return have;
}

extern "C" struct leia_gyro_android *
leia_gyro_android_create(void)
{
	if (!leia_gyro_android_available()) {
		return nullptr;
	}
	return new leia_gyro_android();
}

namespace {

void
run(leia_gyro_android *g, std::atomic<int> *started)
{
	ALooper *looper = ALooper_prepare(0);
	ASensorManager *m = sensor_manager();
	const ASensor *s = m != nullptr ? ASensorManager_getDefaultSensor(m, ASENSOR_TYPE_GYROSCOPE) : nullptr;
	ASensorEventQueue *q = s != nullptr ? ASensorManager_createEventQueue(m, looper, kIdent, nullptr, nullptr) : nullptr;
	if (q == nullptr || ASensorEventQueue_registerSensor(q, s, kPeriodUs, 0) != 0) {
		if (q != nullptr) {
			ASensorManager_destroyEventQueue(m, q);
		}
		started->store(-1);
		return;
	}
	ALooper_acquire(looper);
	g->looper.store(looper);
	started->store(1);
	ASensorEvent ev[16];
	while (!g->quit.load()) {
		ALooper_pollOnce(200, nullptr, nullptr, nullptr);
		ssize_t n;
		while ((n = ASensorEventQueue_getEvents(q, ev, 16)) > 0) {
			std::lock_guard<std::mutex> lk(g->mu);
			for (ssize_t i = 0; i < n; i++) {
				if (ev[i].type != ASENSOR_TYPE_GYROSCOPE) {
					continue;
				}
				g->events++;
				leia_gyro_ring_push(&g->ring, ev[i].timestamp, ev[i].gyro.x, ev[i].gyro.y, ev[i].gyro.z);
			}
		}
	}
	ASensorEventQueue_disableSensor(q, s);
	ASensorManager_destroyEventQueue(m, q);
	g->looper.store(nullptr);
	ALooper_release(looper);
}

} // namespace

extern "C" bool
leia_gyro_android_start(struct leia_gyro_android *g)
{
	if (g == nullptr) {
		return false;
	}
	std::lock_guard<std::mutex> life(g->life_mu);
	if (g->running) {
		return true;
	}
	{
		std::lock_guard<std::mutex> lk(g->mu);
		leia_gyro_ring_reset(&g->ring);
		g->events = 0;
	}
	g->quit.store(false);
	std::atomic<int> started{0};
	g->th = std::thread(run, g, &started);
	while (started.load() == 0) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	if (started.load() < 0) {
		g->th.join();
		return false;
	}
	g->running = true;
	return true;
}

extern "C" void
leia_gyro_android_stop(struct leia_gyro_android *g)
{
	if (g == nullptr) {
		return;
	}
	std::lock_guard<std::mutex> life(g->life_mu);
	if (!g->running) {
		return;
	}
	g->quit.store(true);
	ALooper *l = g->looper.load();
	if (l != nullptr) {
		ALooper_wake(l);
	}
	g->th.join();
	g->running = false;
	std::lock_guard<std::mutex> lk(g->mu);
	leia_gyro_ring_reset(&g->ring);
}

extern "C" void
leia_gyro_android_destroy(struct leia_gyro_android *g)
{
	if (g == nullptr) {
		return;
	}
	leia_gyro_android_stop(g);
	delete g;
}

extern "C" bool
leia_gyro_android_rotation(struct leia_gyro_android *g, int64_t t0, int64_t t1, int64_t slack_ns, double q[4])
{
	std::lock_guard<std::mutex> lk(g->mu);
	return leia_gyro_ring_rotation(&g->ring, t0, t1, slack_ns, q);
}

extern "C" bool
leia_gyro_android_integrate(struct leia_gyro_android *g, int64_t t0, int64_t t1, int64_t slack_ns, double v[3])
{
	std::lock_guard<std::mutex> lk(g->mu);
	return leia_gyro_ring_integrate(&g->ring, t0, t1, slack_ns, v);
}

extern "C" bool
leia_gyro_android_mean_rate(struct leia_gyro_android *g, int64_t t0, int64_t t1, int64_t slack_ns, double w[3])
{
	std::lock_guard<std::mutex> lk(g->mu);
	return leia_gyro_ring_mean_rate(&g->ring, t0, t1, slack_ns, w);
}

extern "C" bool
leia_gyro_android_newest(struct leia_gyro_android *g, int64_t *out_t)
{
	std::lock_guard<std::mutex> lk(g->mu);
	int64_t lo = 0;
	return leia_gyro_ring_span(&g->ring, &lo, out_t);
}

extern "C" void
leia_gyro_android_counts(struct leia_gyro_android *g, uint64_t *out_events, uint64_t *out_rejected)
{
	std::lock_guard<std::mutex> lk(g->mu);
	*out_events = g->events;
	*out_rejected = g->ring.rejected;
}

extern "C" const struct leia_gyro_ring *
leia_gyro_android_lock(struct leia_gyro_android *g)
{
	if (g == nullptr) {
		return nullptr;
	}
	g->mu.lock();
	return &g->ring;
}

extern "C" void
leia_gyro_android_unlock(struct leia_gyro_android *g)
{
	if (g != nullptr) {
		g->mu.unlock();
	}
}
