// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  How long the frame listener's last face may still be served.
 *
 * The head-tracking frame listener latches the last detected face (its point,
 * eye points and head roll), and the viewer query falls back to that latch
 * when the core's own getters return nothing: the face point fallback of
 * leia_cnsdk_get_primary_face and the "listener_eyepoints" / "listener_roll"
 * tiers of the eye pair.
 *
 * Two clocks bound the latch:
 *  - the CALLBACK clock: when the listener was last called at all, hit or miss.
 *    It catches a listener that stopped (service hiccup, client eviction).
 *    LEIA_LISTENER_FRAME_STALE_NS.
 *  - the DETECTION clock: when the listener last delivered a face. It catches
 *    a listener that keeps being called but sees nobody.
 *    LEIA_LISTENER_HIT_MAX_AGE_NS.
 *
 * Before the detection clock existed, a face that left was only dropped by the
 * listener's miss counter (90 consecutive misses, meant as about 1 s at the
 * camera rate). Measured on a portrait-natural Android phone, 90 misses took
 * 26-28 s after the face left (the listener was called about 3 times a second
 * with nobody in view), and for that long the last face's eye pair was served,
 * unchanged and reported as tracked.
 *
 * No Android, CNSDK or runtime dependency: host-tested
 * (tests/test_listener_fresh.c, Linux CI).
 *
 * @ingroup drv_leia_android
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Longest silence of the listener callback itself. With a stream running the
 * listener is called several times a second even with nobody in view, so this
 * only fires when the callback has stopped.
 */
#define LEIA_LISTENER_FRAME_STALE_NS (500LL * 1000 * 1000)

/*!
 * Longest time the last detected face is served after the detection that
 * produced it. The listener delivers faces at the tracking camera's rate
 * (22 to 30 frames a second measured on a portrait-natural Android phone), so
 * this is 7 to 9 tracking frames: a detector dropout of a few frames (a steep
 * angle, a blink of motion blur) is bridged, a viewer who left is let go.
 * Longer than the 100 ms holdover of the core's eye pair on purpose: that one
 * is polled per rendered frame (about 120 times a second), and at the
 * listener's rate 100 ms is only 2 or 3 frames.
 */
#define LEIA_LISTENER_HIT_MAX_AGE_NS (300LL * 1000 * 1000)

/*! Why the latch may or may not be served. */
enum leia_listener_fresh
{
	LEIA_LISTENER_FRESH = 0,       //!< serve it
	LEIA_LISTENER_STALE_FRAME = 1, //!< the callback has stopped (or never ran)
	LEIA_LISTENER_STALE_HIT = 2,   //!< the callback runs but has seen nobody for too long
};

/*!
 * May the listener's latched face be served at @p now_ns?
 *
 * @param frame_ns       Monotonic time of the last callback, hit or miss. 0 = never.
 * @param hit_ns         Monotonic time of the last callback that delivered a face. 0 = never.
 * @param now_ns         Monotonic now.
 * @param frame_stale_ns Callback silence limit (LEIA_LISTENER_FRAME_STALE_NS).
 * @param hit_max_age_ns Detection age limit (LEIA_LISTENER_HIT_MAX_AGE_NS);
 *                       <= 0 switches the detection clock off (the behaviour
 *                       before it existed: only the callback clock and the
 *                       listener's own miss counter expire the latch).
 *
 * A stamp a little after @p now_ns (the listener thread stamped it between the
 * caller's clock read and its load) is a negative age: fresh.
 */
enum leia_listener_fresh
leia_listener_fresh_check(
    int64_t frame_ns, int64_t hit_ns, int64_t now_ns, int64_t frame_stale_ns, int64_t hit_max_age_ns);

#ifdef __cplusplus
}
#endif
