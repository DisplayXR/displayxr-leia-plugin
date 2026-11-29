// Copyright 2026, Leia Inc / DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The display-config service, read directly (not through a CNSDK core).
 *
 * The stereo camera's calibration comes from the display config's
 * "stereoCalibrations". A CNSDK core reads the config once, when it
 * initialises, and the plug-in used to see it only through that snapshot; at
 * the first listing of the camera no core of the process may have read it yet
 * (measured on the tablet: 1.4 s later). This reads it itself, the way the
 * CNSDK core does: bind com.leialoft.display.config's ConfigServiceReadWrite
 * and call readDisplayConfig, bounded. It also registers a receiver for the
 * calibration app's com.leiainc.calibrationapp.DISPLAY_CONFIG_CHANGED.
 *
 * Both need Java (a ServiceConnection, a BroadcastReceiver), carried as a dex
 * built from java/com/leia/displayxr/scam/DisplayConfigBridge.java and loaded
 * with InMemoryDexClassLoader. A build without it (no javac / Android SDK at
 * build time) makes both calls fail with a reason.
 */

#pragma once

#include <cstdint>
#include <string>

/*!
 * The served display config JSON, binding the service for at most
 * @p timeout_ms. false = @p why says why (no JNI context, the service is not
 * installed / visible, no connection in time, the transaction failed, built
 * without the bridge). Blocking; never call it on the main thread or with a
 * lock other threads need while it runs.
 */
bool
leia_dcfg_read(int64_t timeout_ms, std::string &json, std::string &why);

/*!
 * Register (once per process) the DISPLAY_CONFIG_CHANGED receiver; @p on_change
 * runs on the receiver's own thread with the broadcast's "what" extra ("reset",
 * "overwrite", or "" when absent). false = @p why.
 */
bool
leia_dcfg_watch(void (*on_change)(const char *what), std::string &why);
