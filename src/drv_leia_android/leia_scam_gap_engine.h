// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The capture-gap estimate at run time: the gyroscope, the band
 *         samples, the estimator on its own worker thread, and its report.
 *
 * The camera's delivery path only copies two small bands when the worker
 * asks for a sample (leia_scam_gap_engine_want_sample, at most hz times a
 * second): the CPU-delivery packer extracts a 2x-downscaled centre band of
 * each eye's Y plane (leia_scam_band_extract, about 2 x 77 KB) and returns.
 * Everything else (the shifts, the gyroscope reads, the fit) runs on the
 * worker, never on a HAL callback or under the pairing lock. GPU delivery
 * has no CPU-readable plane on this path: no samples, so the estimate stays
 * UNKNOWN there (the driver logs it once; no reader usage is added).
 *
 * The input is per-pair: the eyes' Y planes, the shared stamp of the left
 * eye's request, the pairing shift k of the pair (right = left's request +
 * k), the frame period, the shared clock's owner. Nothing assumes a logical
 * camera beyond that: a capture of two sessions with truthful per-eye
 * stamps would pass the left eye's own stamp, k = 0, and the two stamps'
 * difference as dt (leia_scam_gap_engine_sample::dt_ns).
 *
 * @ingroup drv_leia_android
 */

#pragma once

#include "leia_scam_gap_est.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct leia_scam_gap_engine;

struct leia_scam_gap_engine_cfg
{
	bool front;          //!< the lenses face the user
	int32_t theta;       //!< ACAMERA_SENSOR_ORIENTATION
	uint32_t rot;        //!< the driver's clockwise eye turn
	double kappa_given;  //!< band px / rad from intrinsics (fx of the capture / 2); 0 = self-calibrate only
	int64_t mid_ns;      //!< start of exposure -> the band's centre row (exposure / 2 + skew / 2)
	uint32_t hz;         //!< samples per second at most (10 .. 15)
	uint32_t band_h;     //!< band rows (after the 2x reduction)
};

struct leia_scam_gap_engine_sample
{
	const uint8_t *y[2];  //!< left, right Y planes (the capture, before crop and turn)
	int32_t stride[2];
	int32_t w, h;         //!< capture size
	int64_t shared_ns;    //!< the left eye's request's image stamp (BOOTTIME)
	int64_t dt_ns;        //!< right - left capture distance from the pairing: k x period (shared stamps)
	int owner;            //!< the lens whose start the stamps are (0 left, 1 right, -1 unknown)
	int64_t period_ns;
};

/*!
 * The engine, not started. NULL only on allocation failure. Its gyroscope:
 * leia_scam_gap_engine_gyro (NULL when the device lists none).
 */
struct leia_scam_gap_engine *
leia_scam_gap_engine_create(void);

void
leia_scam_gap_engine_destroy(struct leia_scam_gap_engine *g);

/*!
 * Start (idempotent): the gyroscope and the worker. False = no gyroscope or
 * it could not be enabled (the estimate stays UNKNOWN; the caller logs it).
 */
bool
leia_scam_gap_engine_start(struct leia_scam_gap_engine *g, const struct leia_scam_gap_engine_cfg *cfg);

//! Stop both (idempotent; joins the worker).
void
leia_scam_gap_engine_stop(struct leia_scam_gap_engine *g);

//! A new capture session of the same lenses: forget the observations, keep the gain.
void
leia_scam_gap_engine_session(struct leia_scam_gap_engine *g);

//! True when the worker wants the next pair (lock-free; the delivery path's only cost otherwise).
bool
leia_scam_gap_engine_want_sample(const struct leia_scam_gap_engine *g);

//! Copy the bands of one pair (only after want_sample said true): a few hundred microseconds.
void
leia_scam_gap_engine_offer(struct leia_scam_gap_engine *g, const struct leia_scam_gap_engine_sample *s);

/*!
 * The latest report (UNKNOWN before any). @p accept_ns: the acceptance
 * (P / 8) it was judged against is the worker's; this only copies.
 */
void
leia_scam_gap_engine_report(struct leia_scam_gap_engine *g, struct leia_scam_gap_report *out);

//! The engine's gyroscope reader (leia_gyro_android.h), or NULL.
struct leia_gyro_android *
leia_scam_gap_engine_gyro(struct leia_scam_gap_engine *g);

struct leia_scam_gap_engine_stats
{
	uint64_t samples;      //!< pairs sampled
	uint64_t shifts_ok;    //!< of which the R-L shift measured
	uint64_t motion_ok;    //!< left-against-previous shifts used for the gain
	uint64_t obs;          //!< observations added (gyro covered the span)
	uint64_t gyro_late;    //!< samples dropped: the gyroscope never covered their span
	double cost_ms_mean;   //!< worker time per sample
	double band_ms_mean;   //!< delivery-path time per offer (the two band copies)
};

void
leia_scam_gap_engine_get_stats(struct leia_scam_gap_engine *g, struct leia_scam_gap_engine_stats *out);

#ifdef __cplusplus
}
#endif
