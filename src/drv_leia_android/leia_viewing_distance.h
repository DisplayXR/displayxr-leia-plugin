// Copyright 2027, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The nominal viewing distance: which value a process uses, and the
 *         record that carries it from one start to the next.
 *
 * The runtime asks for the nominal viewer at xrCreateInstance. The SDK knows
 * the distance only once its core is initialized, which is later, and a value
 * that changes while an app runs moves the picture. So:
 *
 *  - a process uses ONE value from its first question to its end;
 *  - that value is the one the previous process of the same app stored, or
 *    LEIA_VD_FALLBACK_MM on the very first start;
 *  - when the core is up, the worker stores what the device says, for the
 *    next start.
 *
 * It is one number per device: nothing here knows the orientation.
 *
 * No Android, CNSDK or runtime dependency: host-tested
 * (tests/test_viewing_distance.c, Linux CI).
 *
 * @ingroup drv_leia_android
 */

#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Used until a device value is stored: a hand-held device's distance.
#define LEIA_VD_FALLBACK_MM 350.0f

//! What is accepted from the SDK, the record and the debug property.
#define LEIA_VD_MIN_MM 100.0f
#define LEIA_VD_MAX_MM 3000.0f

//! Eye distance the calculated value is asked for.
#define LEIA_VD_EYE_DISTANCE_MM 63.0f

//! The record's name in the app's own files directory.
#define LEIA_VD_RECORD_NAME "dxr_leia_viewing_distance"

//! A finite distance within the accepted range.
bool
leia_vd_valid(float mm);

/*!
 * The device's distance from the SDK's two answers: the explicit one when it is
 * usable, else the calculated one, else 0. Pass 0 for an answer there is not.
 */
float
leia_vd_from_sdk(float explicit_mm, float calculated_mm);

/*!
 * The value for this process: the debug override, else the stored one, else the
 * fallback. Pass 0 for what is absent.
 */
float
leia_vd_choose(float override_mm, float stored_mm);

//! The stored distance in @p path, or 0 (no file, or not a record of ours).
float
leia_vd_load(const char *path);

/*!
 * Store @p mm in @p path (written aside, then renamed). true = the record now
 * holds it; nothing is written when it already does.
 */
bool
leia_vd_store(const char *path, float mm);

#ifdef __cplusplus
}
#endif
