// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The device gyroscope on its own thread, into a rate ring (leia_gyro_ring.h).
 *
 * One ALooper thread with an ASensorEventQueue on the default
 * ASENSOR_TYPE_GYROSCOPE at 200 Hz (5 ms: the most an app gets without the
 * HIGH_SAMPLING_RATE_SENSORS permission), no batching. Events carry the
 * sensor's stamp, which on Android is CLOCK_BOOTTIME: the camera's clock
 * when its ACAMERA_SENSOR_INFO_TIMESTAMP_SOURCE is REALTIME (the caller
 * checks; with an UNKNOWN source the two clocks are not comparable).
 *
 * Queries copy nothing: they run under the ring's lock, which the sensor
 * thread holds only to append one sample (a few hundred ns), so a caller on
 * the camera's thread never waits on more than that.
 *
 * @ingroup drv_leia_android
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct leia_gyro_android;
struct leia_gyro_ring;

/*!
 * The reader, not started. NULL when the device has no gyroscope (logged
 * once per process by the caller: leia_gyro_android_available()).
 */
struct leia_gyro_android *
leia_gyro_android_create(void);

//! True when the device lists a gyroscope (cached after the first call).
bool
leia_gyro_android_available(void);

//! Start the sensor thread (idempotent). False = the sensor could not be enabled.
bool
leia_gyro_android_start(struct leia_gyro_android *g);

//! Stop it and forget the samples (idempotent; joins the thread).
void
leia_gyro_android_stop(struct leia_gyro_android *g);

void
leia_gyro_android_destroy(struct leia_gyro_android *g);

//! leia_gyro_ring_rotation under the ring's lock.
bool
leia_gyro_android_rotation(struct leia_gyro_android *g, int64_t t0, int64_t t1, int64_t slack_ns, double q[4]);

//! leia_gyro_ring_integrate under the ring's lock.
bool
leia_gyro_android_integrate(struct leia_gyro_android *g, int64_t t0, int64_t t1, int64_t slack_ns, double v[3]);

//! leia_gyro_ring_mean_rate under the ring's lock.
bool
leia_gyro_android_mean_rate(struct leia_gyro_android *g, int64_t t0, int64_t t1, int64_t slack_ns, double w[3]);

//! The newest sample's stamp (false = none yet).
bool
leia_gyro_android_newest(struct leia_gyro_android *g, int64_t *out_t);

/*!
 * The ring itself, under its lock, for a computation over several queries
 * (leia_scam_fm_compute): hold it for microseconds only, then
 * leia_gyro_android_unlock. NULL @p g = NULL, no lock taken.
 */
const struct leia_gyro_ring *
leia_gyro_android_lock(struct leia_gyro_android *g);

void
leia_gyro_android_unlock(struct leia_gyro_android *g);

//! Events received and refused (out of order) since the last start.
void
leia_gyro_android_counts(struct leia_gyro_android *g, uint64_t *out_events, uint64_t *out_rejected);

#ifdef __cplusplus
}
#endif
