// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Recorder of the fed tracking frames (see the header).
 */
#include "leia_stereo_camera_android_rec.h"

#include "util/u_logging.h"

#include <sys/system_properties.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr int kBlock = 4;              // CNSDK's default thumbnail block (debug.cnsdk.cam.stats=1)
constexpr size_t kQueueMaxBytes = 16u << 20; // what may wait for the storage before frames are dropped

int64_t
boot_ns()
{
	struct timespec ts;
	clock_gettime(CLOCK_BOOTTIME, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

std::string
prop(const char *name)
{
	char v[PROP_VALUE_MAX] = {0};
	__system_property_get(name, v);
	return v;
}

std::string
package_name()
{
	std::string s;
	if (FILE *f = fopen("/proc/self/cmdline", "r")) {
		char b[256] = {0};
		const size_t n = fread(b, 1, sizeof(b) - 1, f);
		fclose(f);
		s.assign(b, strnlen(b, n));
	}
	const size_t colon = s.find(':');
	return colon == std::string::npos ? s : s.substr(0, colon);
}

std::string
process_name()
{
	std::string s;
	if (FILE *f = fopen("/proc/self/cmdline", "r")) {
		char b[256] = {0};
		const size_t n = fread(b, 1, sizeof(b) - 1, f);
		fclose(f);
		s.assign(b, strnlen(b, n));
	}
	return s;
}

//! debug.cnsdk.record -> the camera trace's path, empty when no file is asked for.
std::string
cam_path_of(const std::string &record)
{
	if (record.empty() || record[0] != '/') {
		return {}; // "logcat" and the like: no file to sit beside
	}
	std::string p = record;
	const size_t at = p.find("%P");
	if (at != std::string::npos) {
		p.replace(at, 2, package_name());
	}
	const size_t n = p.size();
	if (n > 4 && p.compare(n - 4, 4, ".csv") == 0) {
		p.resize(n - 4);
	}
	return p + ".cam.csv";
}

struct blob
{
	bool img;
	std::vector<uint8_t> data;
};

} // namespace

struct leia_scam_rec
{
	std::string record_prop; //!< debug.cnsdk.record as it was when this started
	std::string path;
	FILE *csv{nullptr}, *img{nullptr};
	int32_t w{0}, h{0}, cols{0}, rows{0};

	std::mutex mu;
	std::condition_variable cv;
	std::deque<blob> q;
	size_t q_bytes{0};
	bool quit{false};
	std::thread writer;

	// Counters, under mu.
	uint64_t seq_f{0}, seq_a{0}, seq_e{0}, seq_x{0}, seq_n{0}, seq_img{0};
	uint64_t rows_total{0}, dropped_rows{0}, dropped_img{0};
	int64_t next_n_ns{0};

	std::atomic<int64_t> next_alive_check_ns{0};
	std::atomic<bool> alive{true};
};

namespace {

//! Under r->mu.
void
push_locked(leia_scam_rec *r, bool img, std::vector<uint8_t> &&d)
{
	r->q_bytes += d.size();
	r->q.push_back(blob{img, std::move(d)});
	r->cv.notify_one();
}

//! Under r->mu. A row that does not fit is counted, never waited for.
void
row_locked(leia_scam_rec *r, const char *fmt, ...)
{
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	const int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (r->q_bytes > kQueueMaxBytes) {
		r->dropped_rows++;
		return;
	}
	const size_t len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1;
	std::vector<uint8_t> d(line, line + len);
	d.push_back('\n');
	r->rows_total++;
	push_locked(r, false, std::move(d));
}

void
header_rows_locked(leia_scam_rec *r, const leia_scam_rec_info *i)
{
	row_locked(r, "H,cam.id,%s,requested=%s", i->lens_id, i->lens_id);
	row_locked(r, "H,cam.stream,width=%d,height=%d,fps=%d,format=YUV_420_888", i->width, i->height, i->fps);
	row_locked(r, "H,cam.source,stereo camera front pair: lens %s captured at %dx%d, its centre 4:3 cut scaled to %dx%d "
	              "and fed to the in-app tracker (%s)",
	           i->lens_id, i->capture_w, i->capture_h, i->width, i->height,
	           i->timed_sink ? "leia_shared_camera_sink_on_image_timed: unshifted sensor stamp + capture timing"
	                         : "leia_shared_camera_sink_on_image: the stamp columns are the SHIFTED stamp the tracker got");
	row_locked(r, "H,cam.stamp,%s,every stamp column of F A E X and the .img records; X frame_number = image stamp - "
	              "physical stamp in ns",
	           i->stamp_physical ? "physical" : "image");
	row_locked(r, "H,cam.stamp_path,E row last column: 0 physical (result there) | 1 held for the result | 2 estimated "
	              "(image stamp - last offset; results late; offset stable) | 3 waited because the offset was moving | "
	              "4 a wait ran out (estimated) | 5 image stamp");
	row_locked(r, "H,cam.timestamp_source,%d", i->timestamp_source);
	if (i->manual_exposure_ns > 0) {
		row_locked(r, "H,cam.manual_exposure,exposure_ns=%lld,iso=%d,request_ok=%d,awb_daylight=%d",
		           (long long)i->manual_exposure_ns, i->manual_iso, i->manual_request_ok ? 1 : 0,
		           i->awb_daylight ? 1 : 0);
	} else {
		row_locked(r, "H,cam.manual_exposure,off");
	}
}

void
writer_main(leia_scam_rec *r)
{
	for (;;) {
		std::deque<blob> take;
		{
			std::unique_lock<std::mutex> lk(r->mu);
			r->cv.wait(lk, [r] { return r->quit || !r->q.empty(); });
			if (r->q.empty() && r->quit) {
				break;
			}
			take.swap(r->q);
			r->q_bytes = 0;
		}
		for (const blob &b : take) {
			FILE *f = b.img ? r->img : r->csv;
			if (f != nullptr) {
				fwrite(b.data.data(), 1, b.data.size(), f);
			}
		}
		fflush(r->csv);
	}
}

} // namespace

extern "C" bool
leia_scam_rec_wanted(void)
{
	const std::string stats = prop("debug.cnsdk.cam.stats");
	return !cam_path_of(prop("debug.cnsdk.record")).empty() && !stats.empty() && stats != "0";
}

extern "C" int64_t
leia_scam_rec_manual_exposure_ns(int32_t *out_iso)
{
	const long us = atol(prop("debug.cnsdk.cam.exposure_us").c_str());
	const std::string iso = prop("debug.cnsdk.cam.iso");
	if (out_iso != nullptr) {
		*out_iso = iso.empty() ? 400 : atoi(iso.c_str());
	}
	return us > 0 ? (int64_t)us * 1000 : 0;
}

extern "C" struct leia_scam_rec *
leia_scam_rec_open(const struct leia_scam_rec_info *info)
{
	if (!leia_scam_rec_wanted() || info == nullptr || info->width <= 0 || info->height <= 0) {
		return nullptr;
	}
	auto *r = new leia_scam_rec();
	r->record_prop = prop("debug.cnsdk.record");
	r->path = cam_path_of(r->record_prop);
	r->w = info->width;
	r->h = info->height;
	r->cols = info->width / kBlock;
	r->rows = info->height / kBlock;
	r->csv = fopen(r->path.c_str(), "w");
	r->img = r->csv != nullptr ? fopen((r->path + ".img").c_str(), "wb") : nullptr;
	if (r->csv == nullptr || r->img == nullptr) {
		U_LOG_W("leia stereo camera (android): fed-frame recording: cannot create %s%s (errno %d); not recording",
		        r->path.c_str(), r->csv != nullptr ? ".img" : "", errno);
		if (r->csv != nullptr) {
			fclose(r->csv);
		}
		delete r;
		return nullptr;
	}
	setvbuf(r->img, nullptr, _IOFBF, 1 << 20);
	{
		// File header of the sidecar (cameraFrameStats.hpp), little-endian.
		uint8_t h[32] = {'C', 'N', 'S', 'D', 'K', 'I', 'M', 'G'};
		const uint32_t ver = 1, hbytes = 32;
		const uint16_t g[6] = {(uint16_t)r->w, (uint16_t)r->h, kBlock, kBlock, (uint16_t)r->cols, (uint16_t)r->rows};
		memcpy(h + 8, &ver, 4);
		memcpy(h + 12, &hbytes, 4);
		memcpy(h + 16, g, sizeof(g));
		fwrite(h, 1, sizeof(h), r->img);
	}
	{
		std::lock_guard<std::mutex> lk(r->mu);
		row_locked(r, "# cnsdk-tracking-record v2 units=cm time=s clock=boottime");
		row_locked(r, "H,format,3");
		row_locked(r, "H,clock,CLOCK_BOOTTIME seconds for every time column");
		row_locked(r, "H,target,%s", r->path.c_str());
		row_locked(r, "H,recorder,displayxr-leia-plugin stereo camera: the frames FED to the in-app tracker (rows F A E X); "
		              "E = the sink call (enter, return), not CNSDK's own engine row");
		row_locked(r, "H,pid,%d", (int)getpid());
		row_locked(r, "H,process,%s", process_name().c_str());
		row_locked(r, "H,prop,debug.cnsdk.record,%s", r->record_prop.c_str());
		row_locked(r, "H,prop,debug.cnsdk.cam.stats,%s", prop("debug.cnsdk.cam.stats").c_str());
		row_locked(r, "H,prop,debug.cnsdk.cam.exposure_us,%s", prop("debug.cnsdk.cam.exposure_us").c_str());
		row_locked(r, "H,prop,debug.cnsdk.cam.iso,%s", prop("debug.cnsdk.cam.iso").c_str());
		header_rows_locked(r, info);
	}
	r->writer = std::thread(writer_main, r);
	U_LOG_W("leia stereo camera (android): recording the fed tracking frames to %s (+ .img, %dx%d thumbnails of the "
	        "%dx%d frame): debug.cnsdk.record and debug.cnsdk.cam.stats are set; manual exposure %s",
	        r->path.c_str(), r->cols, r->rows, r->w, r->h,
	        info->manual_exposure_ns > 0 ? "on (debug.cnsdk.cam.exposure_us / .iso)" : "off");
	return r;
}

extern "C" void
leia_scam_rec_session(struct leia_scam_rec *r, const struct leia_scam_rec_info *info)
{
	if (r == nullptr || info == nullptr) {
		return;
	}
	std::lock_guard<std::mutex> lk(r->mu);
	header_rows_locked(r, info);
}

extern "C" void
leia_scam_rec_frame(struct leia_scam_rec *r,
                    const uint8_t *luma,
                    int64_t sensor_ns,
                    int64_t arrival_boot_ns,
                    int64_t acquired_boot_ns)
{
	if (r == nullptr || luma == nullptr) {
		return;
	}
	// The thumbnail: block means, rounded, row-major (cell (c, r) = image
	// pixels [c*4, c*4+4) x [r*4, r*4+4)).
	const int cols = r->cols, rows = r->rows, n = cols * rows;
	std::vector<uint8_t> rec((size_t)32 + n);
	uint8_t *cells = rec.data() + 32;
	uint64_t sum = 0;
	int max_cell = 0;
	for (int cy = 0; cy < rows; cy++) {
		const uint8_t *p0 = luma + (size_t)(cy * kBlock) * r->w;
		for (int cx = 0; cx < cols; cx++) {
			unsigned s = 0;
			for (int y = 0; y < kBlock; y++) {
				const uint8_t *p = p0 + (size_t)y * r->w + cx * kBlock;
				s += p[0] + p[1] + p[2] + p[3];
			}
			const int m = (int)((s + kBlock * kBlock / 2) / (kBlock * kBlock));
			cells[cy * cols + cx] = (uint8_t)m;
			sum += (uint64_t)m;
			max_cell = m > max_cell ? m : max_cell;
		}
	}
	const double mean = n > 0 ? (double)sum / n : 0.0;
	const double t = (double)sensor_ns * 1e-9;

	std::lock_guard<std::mutex> lk(r->mu);
	row_locked(r, "F,%llu,%.6f,%.6f,%.6f,%lld,%d,%d,0,0,%d,%d,1", (unsigned long long)r->seq_f++, t,
	           (double)arrival_boot_ns * 1e-9, (double)acquired_boot_ns * 1e-9, (long long)sensor_ns, r->w, r->h, r->w,
	           r->h);
	const uint32_t seq = (uint32_t)r->seq_img++;
	const bool queued = r->q_bytes <= kQueueMaxBytes;
	if (!queued) {
		r->dropped_img++;
	} else {
		const uint32_t magic = 0x314D5246u, payload = (uint32_t)n, dropped = (uint32_t)r->dropped_img;
		uint8_t *h = rec.data();
		memcpy(h, &magic, 4);
		memcpy(h + 4, &seq, 4);
		memcpy(h + 8, &sensor_ns, 8);
		memcpy(h + 16, &acquired_boot_ns, 8);
		memcpy(h + 24, &payload, 4);
		memcpy(h + 28, &dropped, 4);
		push_locked(r, true, std::move(rec));
	}
	row_locked(r, "A,%llu,%.6f,%lld,%u,%d,%.2f,%d,%llu", (unsigned long long)r->seq_a++, t, (long long)sensor_ns, seq,
	           queued ? 1 : 0, mean, max_cell, (unsigned long long)r->dropped_img);
	// ~1/s: rows so far and what was dropped.
	const int64_t now = boot_ns();
	if (now >= r->next_n_ns) {
		r->next_n_ns = now + 1000000000LL;
		row_locked(r, "N,%llu,%.6f,%llu,F=%llu|A=%llu|E=%llu|X=%llu", (unsigned long long)r->seq_n++, (double)now * 1e-9,
		           (unsigned long long)r->dropped_rows, (unsigned long long)r->seq_f, (unsigned long long)r->seq_a,
		           (unsigned long long)r->seq_e, (unsigned long long)r->seq_x);
	}
}

extern "C" void
leia_scam_rec_engine(struct leia_scam_rec *r,
                     int64_t sensor_ns,
                     int64_t enter_boot_ns,
                     int64_t done_boot_ns,
                     int32_t stamp_path)
{
	if (r == nullptr) {
		return;
	}
	std::lock_guard<std::mutex> lk(r->mu);
	// status 0 = processed; what the engine found is in CNSDK's own trace of this process.
	// One column after CNSDK's own: how the frame got its stamp (H,cam.stamp_path).
	row_locked(r, "E,%llu,%.6f,%.6f,%.6f,%.6f,%.6f,0,-1,-1,0,-1,%d", (unsigned long long)r->seq_e++,
	           (double)sensor_ns * 1e-9, (double)enter_boot_ns * 1e-9, (double)enter_boot_ns * 1e-9,
	           (double)done_boot_ns * 1e-9, (double)done_boot_ns * 1e-9, stamp_path);
}

extern "C" void
leia_scam_rec_result(struct leia_scam_rec *r,
                     int64_t sensor_ns,
                     int64_t result_boot_ns,
                     int64_t frame_number,
                     int64_t exposure_ns,
                     int64_t frame_duration_ns,
                     int64_t skew_ns,
                     int32_t iso,
                     const int32_t crop[4],
                     int32_t ae_state,
                     int32_t fps_lo,
                     int32_t fps_hi)
{
	if (r == nullptr) {
		return;
	}
	std::lock_guard<std::mutex> lk(r->mu);
	row_locked(r, "X,%llu,%.6f,%.6f,%lld,%lld,%lld,%lld,%lld,%d,%d,%d,%d,%d,%d,%d,%d,-1,-1",
	           (unsigned long long)r->seq_x++, (double)sensor_ns * 1e-9, (double)result_boot_ns * 1e-9,
	           (long long)sensor_ns, (long long)frame_number, (long long)exposure_ns, (long long)frame_duration_ns,
	           (long long)skew_ns, iso, crop[0], crop[1], crop[2], crop[3], ae_state, fps_lo, fps_hi);
}

extern "C" bool
leia_scam_rec_alive(struct leia_scam_rec *r)
{
	if (r == nullptr) {
		return false;
	}
	const int64_t now = boot_ns();
	if (now >= r->next_alive_check_ns.load(std::memory_order_relaxed)) {
		r->next_alive_check_ns.store(now + 500000000LL, std::memory_order_relaxed);
		if (prop("debug.cnsdk.record") != r->record_prop) {
			r->alive.store(false);
		}
	}
	return r->alive.load();
}

extern "C" void
leia_scam_rec_close(struct leia_scam_rec *r, const char *reason)
{
	if (r == nullptr) {
		return;
	}
	uint64_t rows = 0, dropped = 0, frames = 0;
	{
		std::lock_guard<std::mutex> lk(r->mu);
		rows = r->rows_total;
		dropped = r->dropped_rows + r->dropped_img;
		frames = r->seq_a;
		// The footer always goes in, whatever waits.
		char z[160];
		const int n = snprintf(z, sizeof(z), "Z,%.6f,%s,%llu,%llu\n", (double)boot_ns() * 1e-9,
		                       reason != nullptr ? reason : "stop", (unsigned long long)rows,
		                       (unsigned long long)dropped);
		push_locked(r, false, std::vector<uint8_t>(z, z + (n > 0 ? n : 0)));
		r->quit = true;
		r->cv.notify_all();
	}
	if (r->writer.joinable()) {
		r->writer.join();
	}
	fclose(r->csv);
	fclose(r->img);
	U_LOG_W("leia stereo camera (android): fed-frame recording closed (%s): %llu frame(s), %llu row(s), %llu dropped, %s",
	        reason != nullptr ? reason : "stop", (unsigned long long)frames, (unsigned long long)rows,
	        (unsigned long long)dropped, r->path.c_str());
	delete r;
}
