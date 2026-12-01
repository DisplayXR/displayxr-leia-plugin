// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  How long a "nobody is there" answer of the viewer query is reused.
 *
 * The display processor is asked for the viewer's eyes several times per
 * woven frame. With nobody in front of the panel every one of those queries
 * walks the whole chain of core getters and gets nothing. So a query that
 * asked the core, got nothing from any getter and had no other source either
 * starts a short HOLD: until it ends, the next queries do not ask the core.
 *
 * Only that negative answer is held. A query that returned a viewer, or whose
 * core getters returned anything at all, ends the hold: eyes are computed by
 * the core at call time and are never reused from here. A query answered
 * during the hold did not ask the core, so it never extends the hold: the
 * core is asked again at the latest LEIA_NOFACE_HOLD_NS after the query that
 * found nobody.
 *
 * No Android, CNSDK or runtime dependency: host-tested
 * (tests/test_noface_hold.c, Linux CI).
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
 * Length of the hold: about one tracker frame (the tracking camera runs at
 * 60 to 90 fps, so the core has nothing new to say sooner than this). It is
 * also the most a returning viewer is seen late because of the hold.
 */
#define LEIA_NOFACE_HOLD_NS (10LL * 1000 * 1000)

/*!
 * Is the hold on at @p now_ns?
 *
 * @param until_ns  The hold's end as kept by the caller, 0 = no hold.
 * @param now_ns    Monotonic now.
 * @param hold_ns   The hold length @p until_ns was made with. An end further
 *                  away than this is not believed (no hold).
 */
bool
leia_noface_hold_active(int64_t until_ns, int64_t now_ns, int64_t hold_ns);

/*!
 * The hold's end after one viewer query.
 *
 * @param until_ns    The hold's end before the query, 0 = none.
 * @param now_ns      Monotonic time the query was made at.
 * @param asked_core  The query asked the core (false = answered in the hold).
 * @param core_empty  Every core getter the query asked returned nothing.
 * @param answered    The query returned a viewer, from any source.
 * @param hold_ns     Hold length.
 * @return The new end, 0 = no hold.
 */
int64_t
leia_noface_hold_next(
    int64_t until_ns, int64_t now_ns, bool asked_core, bool core_empty, bool answered, int64_t hold_ns);

#ifdef __cplusplus
}
#endif
