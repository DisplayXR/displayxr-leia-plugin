// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  A short ring of gyroscope rate samples and the small rotations between two instants.
 *
 * The gyroscope reader (leia_gyro_android.cpp) pushes the device's angular
 * rate, in rad/s about the Android sensor axes (x right, y up, z out of the
 * screen, in the device's natural orientation; right-handed), stamped on the
 * sensor event clock. Between two samples the rate is taken as linear, so the
 * integral of the rate over any span inside the ring is exact for that model.
 *
 * Queries: the rotation vector between t0 and t1 (the integral of the rate,
 * first order, what an image shift is proportional to), the body-frame
 * rotation as a unit quaternion (each sub-interval composed on the right:
 * q(t0 -> t1) maps a direction in the frame at t1 to the same direction in
 * the frame at t0), and the mean rate over a span. A query outside the ring
 * (older than the oldest sample, or newer than the newest by more than the
 * caller's slack) fails: nothing is extrapolated beyond that slack.
 *
 * Not thread-safe: the owner serializes pushes and queries (the reader holds a
 * mutex for both, each a few microseconds).
 *
 * No Android, vendor SDK or runtime dependency: host-tested
 * (tests/test_gyro_ring.c, Linux CI).
 *
 * @ingroup drv_leia_android
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Samples held: 2.56 s at 200 Hz.
#define LEIA_GYRO_RING_CAP 512u

struct leia_gyro_sample
{
	int64_t t_ns;
	float w[3]; //!< rad/s about the device's x, y, z
};

struct leia_gyro_ring
{
	struct leia_gyro_sample s[LEIA_GYRO_RING_CAP];
	uint32_t next; //!< write index
	uint32_t n;    //!< samples held
	uint64_t pushed, rejected;
};

//! Forget every sample.
void
leia_gyro_ring_reset(struct leia_gyro_ring *r);

//! One sample. Returns false (and keeps nothing) when it is not newer than the newest.
bool
leia_gyro_ring_push(struct leia_gyro_ring *r, int64_t t_ns, float wx, float wy, float wz);

//! Oldest / newest sample time; false when the ring is empty.
bool
leia_gyro_ring_span(const struct leia_gyro_ring *r, int64_t *out_oldest_ns, int64_t *out_newest_ns);

/*!
 * True when [@p t0_ns, @p t1_ns] (either order) lies in the ring: no older
 * than its oldest sample, no newer than its newest + @p slack_ns (the rate is
 * held at the newest sample over that slack).
 */
bool
leia_gyro_ring_covers(const struct leia_gyro_ring *r, int64_t t0_ns, int64_t t1_ns, int64_t slack_ns);

/*!
 * The rotation vector from @p t0_ns to @p t1_ns: the integral of the rate
 * (rad, device axes). t1 < t0 gives the negative. False when not covered.
 */
bool
leia_gyro_ring_integrate(const struct leia_gyro_ring *r, int64_t t0_ns, int64_t t1_ns, int64_t slack_ns, double out[3]);

/*!
 * The body-frame rotation from @p t0_ns to @p t1_ns as a unit quaternion
 * (x, y, z, w): a direction d1 fixed in the world, seen in the device frame at
 * t1, is q * d1 * q^-1 in the device frame at t0. t1 < t0 gives the inverse.
 */
bool
leia_gyro_ring_rotation(const struct leia_gyro_ring *r, int64_t t0_ns, int64_t t1_ns, int64_t slack_ns, double out_xyzw[4]);

//! The mean rate over [@p t0_ns, @p t1_ns] (the rate at t0 when they are equal). rad/s, device axes.
bool
leia_gyro_ring_mean_rate(const struct leia_gyro_ring *r, int64_t t0_ns, int64_t t1_ns, int64_t slack_ns, double out[3]);

/*
 * Quaternion helpers (x, y, z, w), shared with the frame-motion code.
 */

//! out = a * b (Hamilton product).
void
leia_quat_mul(const double a[4], const double b[4], double out[4]);

//! The unit quaternion of rotation vector @p v (rad).
void
leia_quat_from_rotvec(const double v[3], double out[4]);

//! @p v rotated by unit quaternion @p q.
void
leia_quat_rotate(const double q[4], const double v[3], double out[3]);

#ifdef __cplusplus
}
#endif
