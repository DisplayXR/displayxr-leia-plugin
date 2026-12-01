// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  How long a "nobody is there" answer of the viewer query is reused.
 * @ingroup drv_leia_android
 */

#include "leia_noface_hold.h"

bool
leia_noface_hold_active(int64_t until_ns, int64_t now_ns, int64_t hold_ns)
{
	if (until_ns == 0 || hold_ns <= 0) {
		return false;
	}
	return now_ns < until_ns && until_ns - now_ns <= hold_ns;
}

int64_t
leia_noface_hold_next(
    int64_t until_ns, int64_t now_ns, bool asked_core, bool core_empty, bool answered, int64_t hold_ns)
{
	if (!asked_core) {
		// Answered in the hold: nothing new is known, the hold runs out as set.
		return until_ns;
	}
	if (core_empty && !answered && hold_ns > 0) {
		return now_ns + hold_ns;
	}
	return 0;
}
