// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The capture-gap estimate at run time (worker, samples, report).
 * @ingroup drv_leia_android
 */

#include "leia_scam_gap_engine.h"
#include "leia_gyro_android.h"
#include "leia_scam_eye_shift.h"

#include <android/log.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <time.h>
#include <vector>

#define GAP_LOG_W(...) __android_log_print(ANDROID_LOG_WARN, "DXRSCAM", __VA_ARGS__)

namespace {

int64_t
boot_ns()
{
	timespec ts{};
	clock_gettime(CLOCK_BOOTTIME, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

//! How long the worker waits for the gyroscope to cover a sample's span.
constexpr int64_t kGyroWaitNs = 300LL * 1000 * 1000;
//! A motion observation only between samples this close (the band must still overlap).
constexpr int64_t kMotionMaxNs = 400LL * 1000 * 1000;

} // namespace

struct leia_scam_gap_engine
{
	leia_gyro_android *gyro{nullptr};
	leia_scam_gap_engine_cfg cfg{};
	bool running{false};
	std::mutex life_mu;

	std::thread th;
	std::atomic<bool> quit{false};
	std::atomic<bool> want{false};
	std::atomic<bool> reset_due{false};

	// The sample hand-off (sample_mu): the delivery path writes, the worker swaps.
	std::mutex sample_mu;
	std::condition_variable cv;
	bool ready{false};
	int in_w{0}, in_h{0};
	std::vector<uint8_t> in_l, in_r;
	int64_t in_t{0}, in_dt{0}, in_period{0};
	int in_owner{-1};

	// Worker-only.
	int band_w{0}, band_h{0};
	std::vector<uint8_t> cur_l, cur_r, prev_l, scratch;
	int64_t prev_t{0};
	bool have_prev{false};
	leia_scam_gap_est est{};
	double cfd[3][3]{};
	int axis{0};
	bool kappa_warned{false};

	// The report (rep_mu).
	std::mutex rep_mu;
	leia_scam_gap_report rep{};

	// Stats (rep_mu).
	leia_scam_gap_engine_stats st{};
	double cost_sum{0}, band_sum{0};
	uint64_t band_n{0};
};

extern "C" struct leia_scam_gap_engine *
leia_scam_gap_engine_create(void)
{
	auto *g = new leia_scam_gap_engine();
	g->gyro = leia_gyro_android_create();
	leia_scam_gap_cfg gc;
	leia_scam_gap_cfg_default(&gc);
	leia_scam_gap_est_init(&g->est, &gc);
	return g;
}

extern "C" struct leia_gyro_android *
leia_scam_gap_engine_gyro(struct leia_scam_gap_engine *g)
{
	return g != nullptr ? g->gyro : nullptr;
}

namespace {

void
process(leia_scam_gap_engine *g, int64_t t_shared, int64_t dt, int64_t period, int owner)
{
	const int64_t t0 = boot_ns();
	const int w = g->band_w, h = g->band_h;
	leia_scam_shift_cfg sc;
	leia_scam_shift_cfg_default(&sc);
	// The left eye's capture: the shared stamp is the left lens's start, or
	// the right's (then the left started the gap before... after it: L = R - gap).
	const int64_t guess = leia_scam_gap_est_guess(&g->est);
	const int64_t t_l = t_shared + g->cfg.mid_ns - (owner == 1 ? guess : 0);
	const int64_t span_end = t_l + std::max<int64_t>(guess + dt, 0) + 20LL * 1000 * 1000;
	// Wait (bounded) for the gyroscope to cover the span: sensor events come
	// in a few ms after their stamp.
	const int64_t until = boot_ns() + kGyroWaitNs;
	int64_t newest = 0;
	while (!g->quit.load() && (!leia_gyro_android_newest(g->gyro, &newest) || newest < span_end) && boot_ns() < until) {
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	bool counted_obs = false;
	leia_scam_shift_result r{};
	leia_scam_shift(g->cur_l.data(), g->cur_r.data(), w, h, &sc, g->scratch.data(), &r);
	if (r.ok) {
		const double s = g->axis == 0 ? r.dx : r.dy;
		double wv[3];
		if (leia_gyro_android_mean_rate(g->gyro, t_l, t_l + guess + dt, 0, wv)) {
			leia_scam_gap_obs o = {t_l, s, leia_scam_axes_image_rate(g->cfd, g->axis, wv), dt, r.confidence};
			leia_scam_gap_est_add(&g->est, &o);
			counted_obs = true;
		}
	}
	bool motion = false;
	if (g->have_prev && t_l > g->prev_t && t_l - g->prev_t < kMotionMaxNs) {
		leia_scam_shift_result m{};
		leia_scam_shift(g->prev_l.data(), g->cur_l.data(), w, h, &sc, g->scratch.data(), &m);
		double v[3];
		if (m.ok && leia_gyro_android_integrate(g->gyro, g->prev_t, t_l, 0, v)) {
			leia_scam_gap_est_add_motion(&g->est, leia_scam_axes_image_rate(g->cfd, g->axis, v),
			                             g->axis == 0 ? m.dx : m.dy, m.confidence);
			motion = true;
		}
	}
	g->prev_l.swap(g->cur_l);
	g->prev_t = t_l;
	g->have_prev = true;
	leia_scam_gap_report rep{};
	leia_scam_gap_est_update(&g->est, t_l, period > 0 ? period / 8 : 4LL * 1000 * 1000, &rep);
	if (!g->kappa_warned && rep.kappa_self && g->cfg.kappa_given > 0.0) {
		const double ratio = rep.kappa / g->cfg.kappa_given;
		if (rep.kappa_flipped || ratio < 0.75 || ratio > 1.33) {
			g->kappa_warned = true;
			GAP_LOG_W("leia stereo camera (android): capture-gap estimate: the self-calibrated image gain (%.1f band "
			          "px/rad) %s the intrinsics' (%.1f): %s; the self-calibrated one is used",
			          rep.kappa, rep.kappa_flipped ? "has the OPPOSITE SIGN of" : "is far from",
			          g->cfg.kappa_given,
			          rep.kappa_flipped ? "the gyroscope-to-camera axis mapping is off by a turn (check "
			                              "SENSOR_ORIENTATION / the eye turn)"
			                            : "the intrinsics or the band scale disagree");
		}
	}
	const double cost = (double)(boot_ns() - t0) / 1e6;
	std::lock_guard<std::mutex> lk(g->rep_mu);
	g->rep = rep;
	g->st.samples++;
	g->st.shifts_ok += r.ok ? 1 : 0;
	g->st.motion_ok += motion ? 1 : 0;
	g->st.obs += counted_obs ? 1 : 0;
	g->st.gyro_late += r.ok && !counted_obs ? 1 : 0;
	g->cost_sum += cost;
}

void
worker(leia_scam_gap_engine *g)
{
	const int64_t step = 1000000000LL / std::max<uint32_t>(1, g->cfg.hz);
	g->want.store(true);
	while (!g->quit.load()) {
		int64_t t = 0, dt = 0, period = 0;
		int owner = -1;
		{
			std::unique_lock<std::mutex> lk(g->sample_mu);
			g->cv.wait_for(lk, std::chrono::milliseconds(200), [&] { return g->ready || g->quit.load(); });
			if (g->quit.load()) {
				break;
			}
			if (!g->ready) {
				continue;
			}
			g->ready = false;
			if (g->band_w != g->in_w || g->band_h != g->in_h) {
				g->band_w = g->in_w;
				g->band_h = g->in_h;
				g->have_prev = false; // another capture size: the previous band is not comparable
			}
			g->cur_l.swap(g->in_l);
			g->cur_r.swap(g->in_r);
			t = g->in_t;
			dt = g->in_dt;
			period = g->in_period;
			owner = g->in_owner;
		}
		if (g->reset_due.exchange(false)) {
			leia_scam_gap_est_session(&g->est);
			g->have_prev = false;
			std::lock_guard<std::mutex> lk(g->rep_mu);
			g->rep = leia_scam_gap_report{};
		}
		const int64_t began = boot_ns();
		if ((int)g->prev_l.size() != g->band_w * g->band_h) {
			g->prev_l.assign((size_t)g->band_w * g->band_h, 0);
			g->have_prev = false;
		}
		if (g->scratch.size() < leia_scam_shift_scratch_size(g->band_w, g->band_h)) {
			g->scratch.resize(leia_scam_shift_scratch_size(g->band_w, g->band_h));
		}
		process(g, t, dt, period, owner);
		// Pace: the next sample no sooner than one step after this one began.
		const int64_t rest = step - (boot_ns() - began);
		if (rest > 0) {
			std::unique_lock<std::mutex> lk(g->sample_mu);
			g->cv.wait_for(lk, std::chrono::nanoseconds(rest), [&] { return g->quit.load(); });
		}
		g->want.store(true);
	}
}

} // namespace

extern "C" bool
leia_scam_gap_engine_start(struct leia_scam_gap_engine *g, const struct leia_scam_gap_engine_cfg *cfg)
{
	if (g == nullptr || g->gyro == nullptr) {
		return false;
	}
	std::lock_guard<std::mutex> life(g->life_mu);
	if (g->running) {
		return true;
	}
	if (!leia_gyro_android_start(g->gyro)) {
		return false;
	}
	g->cfg = *cfg;
	if (g->cfg.hz == 0) {
		g->cfg.hz = 12;
	}
	if (g->cfg.band_h == 0) {
		g->cfg.band_h = 120;
	}
	leia_scam_axes_camera_from_device(cfg->front, cfg->theta, g->cfd);
	g->axis = leia_scam_axes_estimator_axis(cfg->rot);
	leia_scam_gap_est_set_kappa(&g->est, cfg->kappa_given);
	leia_scam_gap_est_session(&g->est);
	g->have_prev = false;
	{
		std::lock_guard<std::mutex> lk(g->rep_mu);
		g->rep = leia_scam_gap_report{};
	}
	g->quit.store(false);
	g->th = std::thread(worker, g);
	g->running = true;
	return true;
}

extern "C" void
leia_scam_gap_engine_stop(struct leia_scam_gap_engine *g)
{
	if (g == nullptr) {
		return;
	}
	std::lock_guard<std::mutex> life(g->life_mu);
	if (!g->running) {
		return;
	}
	g->want.store(false);
	{
		std::lock_guard<std::mutex> lk(g->sample_mu);
		g->quit.store(true);
		g->ready = false;
	}
	g->cv.notify_all();
	g->th.join();
	g->running = false;
	leia_gyro_android_stop(g->gyro);
	std::lock_guard<std::mutex> lk(g->rep_mu);
	g->rep = leia_scam_gap_report{};
}

extern "C" void
leia_scam_gap_engine_destroy(struct leia_scam_gap_engine *g)
{
	if (g == nullptr) {
		return;
	}
	leia_scam_gap_engine_stop(g);
	leia_gyro_android_destroy(g->gyro);
	delete g;
}

extern "C" void
leia_scam_gap_engine_session(struct leia_scam_gap_engine *g)
{
	if (g != nullptr) {
		g->reset_due.store(true);
	}
}

extern "C" bool
leia_scam_gap_engine_want_sample(const struct leia_scam_gap_engine *g)
{
	return g != nullptr && g->want.load(std::memory_order_relaxed);
}

extern "C" void
leia_scam_gap_engine_offer(struct leia_scam_gap_engine *g, const struct leia_scam_gap_engine_sample *s)
{
	if (g == nullptr || !g->want.exchange(false)) {
		return;
	}
	const int64_t t0 = boot_ns();
	int x0 = 0, y0 = 0, bw = 0, bh = 0;
	if (!leia_scam_band_geometry(s->w, s->h, (int)g->cfg.band_h, &x0, &y0, &bw, &bh)) {
		g->want.store(true);
		return;
	}
	{
		std::lock_guard<std::mutex> lk(g->sample_mu);
		if (g->quit.load()) {
			return;
		}
		const size_t n = (size_t)bw * bh;
		g->in_w = bw;
		g->in_h = bh;
		g->in_l.resize(n);
		g->in_r.resize(n);
		leia_scam_band_extract(s->y[0], s->stride[0], x0, y0, bw, bh, g->in_l.data());
		leia_scam_band_extract(s->y[1], s->stride[1], x0, y0, bw, bh, g->in_r.data());
		g->in_t = s->shared_ns;
		g->in_dt = s->dt_ns;
		g->in_period = s->period_ns;
		g->in_owner = s->owner;
		g->ready = true;
	}
	g->cv.notify_one();
	std::lock_guard<std::mutex> lk(g->rep_mu);
	g->band_sum += (double)(boot_ns() - t0) / 1e6;
	g->band_n++;
}

extern "C" void
leia_scam_gap_engine_report(struct leia_scam_gap_engine *g, struct leia_scam_gap_report *out)
{
	if (g == nullptr) {
		*out = leia_scam_gap_report{};
		return;
	}
	std::lock_guard<std::mutex> lk(g->rep_mu);
	*out = g->rep;
}

extern "C" void
leia_scam_gap_engine_get_stats(struct leia_scam_gap_engine *g, struct leia_scam_gap_engine_stats *out)
{
	std::lock_guard<std::mutex> lk(g->rep_mu);
	*out = g->st;
	out->cost_ms_mean = g->st.samples > 0 ? g->cost_sum / (double)g->st.samples : 0.0;
	out->band_ms_mean = g->band_n > 0 ? g->band_sum / (double)g->band_n : 0.0;
}
