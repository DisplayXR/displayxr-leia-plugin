// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Recorder of the tracking frames the stereo camera FEEDS to the
 *         in-app tracker, in the file formats of CNSDK's own camera recorder,
 *         so the mirror latency rig (CNSDK tools/camstat/mirror_latency.py)
 *         can analyse a take whose camera is the front pair.
 *
 * With the front pair open, CNSDK does not own the camera: its trace has the
 * weave and the engine but no camera rows and no thumbnails. This writes them,
 * for every frame handed to the sink:
 *
 *   <take>.cam.csv      rows F (frame arrival), A (thumbnail offered),
 *                       E (the feed call: enter / done) and X (the tracking
 *                       lens's capture result; the E row ends with one more
 *                       column, how the frame got its stamp, H,cam.stamp_path),
 *                       all on ONE stamp per frame, the
 *                       one it was fed with (H,cam.stamp says which: the
 *                       lens's physical capture-result stamp, or the image's),
 *                       plus the H rows the analysis
 *                       reads (cam.timestamp_source, cam.stream,
 *                       cam.manual_exposure), N (rows / dropped, ~1/s) and
 *                       the Z footer. Columns: leia/sdk/trackingRecorder.hpp.
 *   <take>.cam.csv.img  "CNSDKIMG" header + one FRM1 record per frame: 4x4
 *                       block means of the fed luma (640x480 -> 160x120), the
 *                       image as fed, unrotated. Layout:
 *                       leia/headTracking/engine/android/cameraFrameStats.hpp.
 *
 * <take> is debug.cnsdk.record with %P = this process's package and without
 * its ".csv": the file sits beside the trace CNSDK writes in this process,
 * which is where mirror_latency.py looks for a camera recorded apart from the
 * weave. Armed like CNSDK's: debug.cnsdk.record names a file AND
 * debug.cnsdk.cam.stats is set, read when the pair opens; cleared
 * debug.cnsdk.record ends it (polled twice a second), as does the close.
 *
 * Every time column is seconds of CLOCK_BOOTTIME, the clock of the image
 * stamps. Rows and records go through a queue to a writer thread: a producer
 * never waits for the storage, and what did not fit is counted (N, A, FRM1).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct leia_scam_rec;

struct leia_scam_rec_info
{
	const char *lens_id;      //!< the tracking lens
	int32_t width, height;    //!< the fed frame
	int32_t fps;              //!< the session's rate
	int32_t capture_w, capture_h; //!< the lens's capture the frame is cut from
	int32_t timestamp_source; //!< ACAMERA_SENSOR_INFO_TIMESTAMP_SOURCE, -1 = unknown
	int64_t manual_exposure_ns; //!< 0 = auto-exposure
	int32_t manual_iso;
	bool manual_request_ok, awb_daylight;
	bool timed_sink;          //!< the frame goes in with its unshifted stamp and capture timing
	bool stamp_physical;      //!< the stamp columns are the lens's physical capture-result stamp (else the image's)
};

//! Is a recording asked for now (debug.cnsdk.record names a file and debug.cnsdk.cam.stats is set)?
bool
leia_scam_rec_wanted(void);

//! debug.cnsdk.cam.exposure_us / .iso: the manual exposure CNSDK's own camera would use, 0 = none.
int64_t
leia_scam_rec_manual_exposure_ns(int32_t *out_iso);

//! Start a recording when one is wanted; NULL otherwise (or when the file cannot be made).
struct leia_scam_rec *
leia_scam_rec_open(const struct leia_scam_rec_info *info);

//! Header rows again for a new camera session of the same recording (rate or exposure may differ).
void
leia_scam_rec_session(struct leia_scam_rec *r, const struct leia_scam_rec_info *info);

//! One fed frame: F and A rows and its thumbnail. @p luma is tight (width x height).
void
leia_scam_rec_frame(struct leia_scam_rec *r,
                    const uint8_t *luma,
                    int64_t sensor_ns,
                    int64_t arrival_boot_ns,
                    int64_t acquired_boot_ns);

//! The feed call of that frame: E row. @p stamp_path (enum leia_tsp_path, leia_track_stamp_policy.h) goes in
//! one column after the columns CNSDK's recorder writes, so a reader by column index is not disturbed.
void
leia_scam_rec_engine(struct leia_scam_rec *r,
                     int64_t sensor_ns,
                     int64_t enter_boot_ns,
                     int64_t done_boot_ns,
                     int32_t stamp_path);

//! The tracking lens's capture result: X row. A value the HAL did not report is -1.
//! @p sensor_ns is the stamp the frame was fed with (the F / A / E rows and the .img record of
//! the frame carry the same one); @p frame_number carries image stamp - the lens's physical
//! result stamp in ns (no frame number is known here).
void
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
                     int32_t fps_hi);

//! False once debug.cnsdk.record was cleared or changed: close it. Cheap; reads the property twice a second.
bool
leia_scam_rec_alive(struct leia_scam_rec *r);

//! Footer, flush, free. NULL is fine.
void
leia_scam_rec_close(struct leia_scam_rec *r, const char *reason);

#ifdef __cplusplus
}
#endif
