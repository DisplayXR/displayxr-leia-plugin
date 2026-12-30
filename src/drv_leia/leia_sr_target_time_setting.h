// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The TARGET_TIME setting: does an SR weaver hand the SR runtime an
 *         absolute target time (srWeaverSetTargetTime), or keep the path it
 *         had before (Windows: a duration, srWeaverSetLatency; Linux: the SR
 *         weaver's own default horizon)?
 *
 * The default is `auto`: a weaver uses the absolute target when the installed
 * SR runtime answers srWeaverGetPanelTiming for it (the runtime generation
 * that takes the bare scan-out instant as the target and adds the panel's
 * measured camera-to-light time itself), and the duration path otherwise.
 * The probe and the clock gate (leia_sr_v2_common on Windows,
 * leia_sr_linux_sdk.c on Linux) still run after this decision and can still
 * keep a weaver on its old path. Shared by the Windows SR v2 weavers and the
 * Linux SR weaver (drv_leia_linux); each platform reads the host setting
 * through its own leia_plugin_read_setting.
 *
 * Where the value comes from, first match wins:
 *
 *  1. `DXR_LEIA_SR_TARGET_TIME` in the hosting process's environment (the
 *     original knob, kept so existing recipes keep working);
 *  2. the plug-in setting `TARGET_TIME`, read through the host's get_setting:
 *     `DXR_DP_LEIA_SR_TARGET_TIME` in the hosting process's environment, then
 *     the per-user store, then the machine store
 *     (`displayxr-cli dp set leia-sr TARGET_TIME off`). This is the one that
 *     reaches displayxr-service, where the IPC route weaves and where an
 *     environment variable set on the app never arrives;
 *  3. `auto`.
 *
 * Values, case-insensitive, surrounding blanks ignored: `auto`; `on` / `1` /
 * `true` / `yes` force an attempt; `off` / `0` / `false` / `no` force the
 * duration path (the kill switch). The on/off spellings are the runtime's
 * boolean setting words (XRT_COMPONENT_SETTING_TYPE_BOOL). An empty value
 * counts as unset. Any other value is ignored with one WARN and the next
 * source is read, so a typo never silently picks an arm.
 *
 * The rules are plain C with no SR or runtime types, host-tested by
 * tests/test_sr_target_time_setting.c (Linux CI).
 *
 * @ingroup drv_leia
 */

#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

//! The setting's key (`DXR_DP_LEIA_SR_TARGET_TIME`, `Settings\TARGET_TIME`).
#define LEIA_TARGET_TIME_KEY "TARGET_TIME"
//! The original environment variable, read first.
#define LEIA_TARGET_TIME_LEGACY_ENV "DXR_LEIA_SR_TARGET_TIME"
//! The compiled default, as the CLI lists it.
#define LEIA_TARGET_TIME_DEFAULT "auto"
//! One line of help for `displayxr-cli dp options leia-sr` (enum: the words).
#define LEIA_TARGET_TIME_HELP                                                                                          \
	"auto|on|off -- weave for an absolute scan-out time: auto when the LeiaSR runtime reports panel timing, "    \
	"on to force an attempt, off to keep the previous path (Windows: setLatency; Linux: the SR default); read "   \
	"when a weaver is created"

//! The TARGET_TIME values. Numeric values are internal only (never stored).
enum leia_target_time
{
	LEIA_TARGET_TIME_AUTO = 0, //!< absolute target when the SR runtime reports panel timing
	LEIA_TARGET_TIME_ON = 1,   //!< force an attempt (the probe and clock gate still decide)
	LEIA_TARGET_TIME_OFF = 2,  //!< duration path, always
};

//! Where the value in effect came from.
enum leia_target_time_source
{
	LEIA_TARGET_TIME_SRC_DEFAULT = 0,    //!< nothing set (or only ignored values)
	LEIA_TARGET_TIME_SRC_LEGACY_ENV = 1, //!< DXR_LEIA_SR_TARGET_TIME
	LEIA_TARGET_TIME_SRC_SETTING = 2,    //!< the TARGET_TIME setting chain
};

/*!
 * Parse one value. Writes `*out` always (AUTO unless a word matched).
 * Returns false for NULL, empty / blank and unknown values.
 */
bool
leia_target_time_parse(const char *s, enum leia_target_time *out);

/*!
 * True when @p s is NULL or empty after trimming blanks: "not set".
 */
bool
leia_target_time_is_unset(const char *s);

/*!
 * Pick the value in effect from the two sources, in order (see the file
 * comment). @p legacy_env is the raw environment value or NULL;
 * @p setting is what the host's get_setting returned, or NULL when it
 * returned false. An unknown value in a source is skipped: @p out_bad_legacy /
 * @p out_bad_setting (may be NULL) are set so the caller can warn once.
 */
enum leia_target_time
leia_target_time_choose(const char *legacy_env,
                        const char *setting,
                        enum leia_target_time_source *out_source,
                        bool *out_bad_legacy,
                        bool *out_bad_setting);

/*!
 * Should a weaver use the absolute target? ON -> true, OFF -> false,
 * AUTO -> @p runtime_reports_panel_timing.
 */
bool
leia_target_time_resolve(enum leia_target_time mode, bool runtime_reports_panel_timing);

//! "auto" / "on" / "off". Never NULL.
const char *
leia_target_time_name(enum leia_target_time mode);

//! "default" / "DXR_LEIA_SR_TARGET_TIME" / "setting TARGET_TIME". Never NULL.
const char *
leia_target_time_source_name(enum leia_target_time_source src);

/*!
 * Read setting @p key of this plug-in through the host's get_setting
 * (environment `DXR_DP_LEIA_SR_<KEY>`, per-user store, machine store).
 * Returns false, with `buf[0] = 0`, when nothing sets it or the runtime
 * predates the host slot. Defined in leia_plugin.c (Windows arm) and
 * leia_plugin_linux.c (Linux arm).
 */
bool
leia_plugin_read_setting(const char *key, char *buf, unsigned int cap);

#ifdef __cplusplus
}
#endif
