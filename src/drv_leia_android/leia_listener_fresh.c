// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  How long the frame listener's last face may still be served.
 * @ingroup drv_leia_android
 */

#include "leia_listener_fresh.h"

enum leia_listener_fresh
leia_listener_fresh_check(
    int64_t frame_ns, int64_t hit_ns, int64_t now_ns, int64_t frame_stale_ns, int64_t hit_max_age_ns)
{
	if (frame_ns == 0 || now_ns - frame_ns > frame_stale_ns) {
		return LEIA_LISTENER_STALE_FRAME;
	}
	if (hit_max_age_ns > 0 && (hit_ns == 0 || now_ns - hit_ns > hit_max_age_ns)) {
		return LEIA_LISTENER_STALE_HIT;
	}
	return LEIA_LISTENER_FRESH;
}
