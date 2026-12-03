// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  NeurD-backed 2D->3D conversion ("lift") for the Leia D3D11 DP.
 *
 * Design notes (full write-up: docs/lift-neurd.md):
 *
 *  - Dynamic load only. NeurD.dll is located the way NeurD's own loader does it
 *    (PATH -> NEURD_PATH -> HKLM\SOFTWARE\LeiaInc\NeurD default value) but it
 *    is not a link dependency: a machine without NeurD loads this plug-in
 *    exactly as before and lift reports unavailable. Absence is re-probed
 *    (slow timer driven by the caps poll + every stream request), so NeurD
 *    installed after the service started is adopted without a restart.
 *
 *  - One NeurD instance per process (NeurD's rule). Loaded + initialised on a
 *    detached background thread, never on a caller's thread: NeurD_init runs a
 *    licence activation that needs the network on first use. A network failure
 *    is reported as ACTIVATING and retried on later calls, rate-limited.
 *    NeurD is never de-initialised once up: DP instances come and go on focus
 *    changes, and re-init re-runs licensing + model load. The ref-count only
 *    decides when to shrink NeurD's memory pool.
 *
 *  - Device bridge (the LeiaMeet DxStereoConverter pattern). NeurD runs on ITS
 *    OWN D3D11 device (NeurD_get_dx_device, 0.4.3+), possibly on a different adapter
 *    than the runtime's service device on hybrid boxes. NeurD's DX input must
 *    be a raw RGBA8 ID3D11Buffer with D3D11_RESOURCE_MISC_SHARED, and NeurD
 *    hands its output back on the input buffer's device. Buffers do not share
 *    reliably across devices, textures do — so all buffers live on NeurD's
 *    device, and the crossing is done with legacy-shared TEXTURES created on
 *    NeurD's device and opened on ours:
 *
 *        ours:  input tex --CopySubresourceRegion--> in_bridge (opened)
 *        CPU:   event-query drain on our context
 *        NeurD: in_bridge SRV --pack CS--> raw input buffer ; drain
 *        NeurD: convert_stream_dx[_interactive] (blocking)
 *        NeurD: output buffer --unpack CS--> out_bridge UAV ; drain
 *        ours:  out_bridge (opened) is returned to the runtime
 *
 *    Every hop is CPU-drained with an event query: NeurD's DirectML work runs
 *    on its own queue, unordered against any D3D11 context.
 *
 *    NeurD 0.3.11-0.4.2 has the stream API but no get_dx_device. There the
 *    plug-in creates the "NeurD device" itself (default adapter, like the SDK's
 *    own example) and owns it; NeurD 0.3.x's CUDA DX path runs its D3D11-CUDA
 *    interop on whatever device the input buffer lives on and hands back an
 *    RGBA8 texture on that same device, so the bridge is unchanged.
 *
 *  - NeurD properties are process-global, so the (set props -> convert) pair
 *    must be atomic across streams: one process-wide mutex serialises every
 *    NeurD call and every use of NeurD's immediate context.
 *
 *  - Never throws, never blocks the caller on activation; errors return false
 *    with a WARN once per site.
 */

#include "leia_lift_neurd.h"
// The REAL NeurD header, fetched at build time from the private LeiaInc/media_sdk
// repo at the pinned NEURD_SDK_REF (never committed here; see docs/lift-neurd.md).
// Only its types, PFN typedefs and header-inline table wrappers are used — the
// wrappers dispatch through the table NeurD_load returns and version-check each
// entry — so there is no import lib and no link dependency on NeurD, and any
// NeurD signature drift is a compile error in this file.
#include <NeurD.h>

#include "leia_lift_depth.h"
#include "leia_lift_viewpoint.h"
#include "util/u_logging.h"

#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h> // ID3D11Multithread
#include <d3dcompiler.h>
#include <dxgi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <new>
#include <thread>
#include <vector>

//! Table entry @p name is present in the LOADED runtime (version test first, so
//! an older, physically shorter table is never read past its end). The
//! NEURD_<name>_INTRODUCED_IN constants come from the real header.
#define LEIA_NEURD_HAS(nd, name) ((nd) != nullptr && (nd)->version >= NEURD_##name##_INTRODUCED_IN && (nd)->name != nullptr)

namespace {

/*
 *
 * Constants + small helpers.
 *
 */

// Viewpoint units: NeurD's default stereo pattern places the two views at
// x = -0.5 / +0.5, i.e. ONE unit of x == one eye baseline. The mapping and its
// constants (63 mm legacy baseline, ±3 clamp) live in leia_lift_viewpoint.{h,c}.
//! YGain knob default: vertical look-around 1:1 with horizontal.
constexpr float kDefaultYGain = 1.0f;
//! ZGain knob default: conservative — NeurD's z is an unspecified depth offset.
constexpr float kDefaultZGain = 0.5f;
//! NEURD_PROP_GAIN_MULTIPLIER at strength 1 (DepthGain knob). Panel-calibrated 2026-09-26.
constexpr float kDefaultDepthGain = 2.0f;
//! NEURD_PROP_DILATE_RADIO (Dilate knob). NeurD's own default is 3; the foreground grew visibly
//! past its silhouette on the panel (David, 2026-09-26: "the disparity map dilation is a bit too
//! much, reduce a bit").
constexpr int32_t kDefaultDilate = 2;
//! Oldest NeurD lift accepts by default (MinVersion knob). A product decision, deliberately NOT
//! NEURD_VERSION: 0.4.6 is the oldest hardware-tested NeurD, and older ones fail converts with the
//! default backend instead of reporting unavailable, so callers would not fall back to their own
//! path. 0.4.10 is not required: its API is 0.4.9's, and 0.4.9 features are gated per call.
constexpr uint64_t kDefaultMinNeurDVersion = NEURD_MAKE_VERSION(0, 4, 6);
//! First NeurD whose own auto-convergence (NEURD_PROP_AUTO_CONVERGENCE) is the stereographer
//! screen-plane rule — a port of the runtime's u_lift_autoconv.c, measured on an async GPU-averaged
//! disparity grid (media_sdk #571 / #573 / #574). 0.4.6 - 0.4.9 ran the saliency-masked mean
//! disparity instead. Both report the CONVERGENCE they rendered with in the same units
//! (c = -(d - 128) * 0.1 / 128, clamped to the AUTO_CONVERGENCE_MIN/MAX_LIMIT props, default
//! +-0.1), so the off-axis anchor h0 = 0.5 - 5c is unchanged; only the logs name the rule.
constexpr uint64_t kNeurDStereographerAutoConvVersion = NEURD_MAKE_VERSION(0, 4, 10);
//! First NeurD with its OWN auto-convergence at all (0.4.6 - 0.4.9: saliency-masked mean disparity;
//! 0.4.10+: the stereographer rule above). From here the conversion provider declares
//! XRT_CONV_CAP_AUTO_CONVERGENCE and owns AUTO: which rule runs is the installed NeurD's, i.e. the
//! user's choice, not the runtime's (David, 2026-11-08).
constexpr uint64_t kNeurDOwnAutoConvVersion = NEURD_MAKE_VERSION(0, 4, 6);
//! ReliefDepthM default: relief thickness of RELATIVE depth on the off-axis
//! path, metres. Matches the panel-calibrated legacy look (DepthGain 2: ~1 % of
//! the width of disparity at the ends of the range, i.e. ~±3.5 cm of depth in
//! front of / behind a 32 cm rect seen from 0.6 m).
constexpr float kDefaultReliefM = 0.08f;
//! MetricReliefMaxM default: cap on the METRIC relief, metres (a metric scene
//! scaled onto the rect is metres deep; the panel's comfortable depth is not).
constexpr float kDefaultMetricReliefMaxM = 0.3f;
//! NeurD's MAX_STREAMS.
constexpr uint32_t kMaxStreams = 32;
//! N views go side by side in ONE row (runtime contract), so the output is
//! N x inference-width wide; 8 x 2560 (1440p) still fits D3D11's 16384 limit.
constexpr uint32_t kMaxViews = 8;
constexpr uint32_t kMaxTexDim = D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION;
//! Retry period for a licence activation that failed on the network.
constexpr uint64_t kActivationRetryMs = 15000;
//! While NeurD is absent, or was refused for a file-rooted reason (too old, unloadable),
//! re-run discovery at most this often from the caps poll (the runtime polls caps ~1 Hz
//! while lift is not READY). A stream-create request re-probes immediately. The probe is
//! cheap (SearchPath + one registry read + file attributes) and loads nothing.
constexpr uint64_t kReprobeMs = 30000;
//! Upper bound for any CPU drain of a GPU queue (device-lost guard).
constexpr uint64_t kDrainTimeoutMs = 2000;
//! Latency priors (reported until a measurement exists).
constexpr uint64_t kPriorLatencyDirectMlNs = 22000000ull;
constexpr uint64_t kPriorLatencyCudaNs = 14000000ull;
constexpr uint64_t kPriorLatencyOtherNs = 40000000ull;

#define LIFT_WARN_ONCE(...)                                                                                    \
	do {                                                                                                   \
		static std::atomic<bool> warned_{false};                                                       \
		if (!warned_.exchange(true)) {                                                                 \
			U_LOG_W(__VA_ARGS__);                                                                  \
		}                                                                                              \
	} while (0)

template <typename T>
void
safe_release(T *&p)
{
	if (p != nullptr) {
		p->Release();
		p = nullptr;
	}
}

inline float
clampf(float v, float lo, float hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

const char *
status_str(enum NeurD_status s)
{
	switch (s) {
	case NEURD_SUCCESS: return "SUCCESS";
	case NEURD_IN_PROGRESS: return "IN_PROGRESS";
	case NEURD_GENERIC_ERROR: return "GENERIC_ERROR";
	case NEURD_INVALID_ARG: return "INVALID_ARG";
	case NEURD_INVALID_LICENSE: return "INVALID_LICENSE";
	case NEURD_UNAVAILABLE_OUTDATED_RUNTIME: return "UNAVAILABLE_OUTDATED_RUNTIME";
	case NEURD_NOT_INITIALIZED: return "NOT_INITIALIZED";
	case NEURD_LICENSE_NETWORK_ERROR: return "LICENSE_NETWORK_ERROR";
	case NEURD_INVALID_MODEL: return "INVALID_MODEL";
	case NEURD_FILESYSTEM_ERROR: return "FILESYSTEM_ERROR";
	case NEURD_NETWORK_ERROR: return "NETWORK_ERROR";
	case NEURD_ABORTED: return "ABORTED";
	default: return "UNKNOWN";
	}
}

const char *
backend_str(enum NeurD_backend b)
{
	switch (b) {
	case NEURD_BACKEND_CUDA: return "cuda";
	case NEURD_BACKEND_DIRECTML: return "directml";
	case NEURD_BACKEND_OPENVINO: return "openvino";
	default: return "unknown";
	}
}

//! Which rule NeurD's own auto-convergence runs in the LOADED NeurD (logs only).
const char *
autoconv_rule_str(uint64_t neurd_version)
{
	if (neurd_version >= kNeurDStereographerAutoConvVersion) {
		return "stereographer screen-plane rule";
	}
	if (neurd_version >= kNeurDOwnAutoConvVersion) {
		return "saliency mean disparity (NeurD < 0.4.10)";
	}
	return "pre-0.4.6";
}

/*
 *
 * Knobs (read once per DP handle, at leia_lift_neurd_create). Each comes from
 * the environment, else HKLM\SOFTWARE\DisplayXR\Leia\Lift (REG_SZ, same
 * grammar), else its default. The registry exists because a respawned service
 * (tray relaunch, HKLM Run at logon, crash restart) starts with the logon env
 * and would otherwise lose env-only knobs silently.
 *
 */

enum backend_choice
{
	BACKEND_AUTO = -1,
	BACKEND_CUDA = NEURD_BACKEND_CUDA,
	BACKEND_DIRECTML = NEURD_BACKEND_DIRECTML,
	BACKEND_OPENVINO = NEURD_BACKEND_OPENVINO,
};

enum knob_src
{
	KSRC_DEFAULT = 0,
	KSRC_ENV,
	KSRC_REG,
	KSRC_SETTING, //!< the conversion provider's host->get_setting
};

const char *
knob_src_str(knob_src s)
{
	switch (s) {
	case KSRC_ENV: return "env";
	case KSRC_REG: return "reg";
	case KSRC_SETTING: return "setting";
	default: return "default";
	}
}

/*
 * Conversion-provider hosting (leia_lift_neurd_set_setting_reader /
 * _set_manual_activation). Written once, before the first create, by the
 * conversion provider DLL; the display DLL never sets them (each DLL compiles
 * its own copy of this module, so the two never share these statics).
 */
leia_lift_neurd_setting_fn g_setting_reader = nullptr;
bool g_manual = false;

//! One setting through the provider's reader; false = not set.
bool
setting_lookup(const char *key, char *out, size_t cap)
{
	if (cap == 0) {
		return false;
	}
	out[0] = '\0';
	if (g_setting_reader == nullptr) {
		return false;
	}
	if (!g_setting_reader(key, out, (uint32_t)cap)) {
		out[0] = '\0';
		return false;
	}
	out[cap - 1] = '\0';
	return out[0] != '\0';
}

struct knobs
{
	bool enabled;             //!< DXR_LEIA_LIFT (default on; env only)
	int backend;              //!< DXR_LEIA_LIFT_BACKEND / Backend (default directml)
	int32_t autoscaling;      //!< DXR_LEIA_LIFT_SCALE / Scale (default 720p)
	bool scale_forced;        //!< Scale was set: overrides the stream's input_scale
	float view_gain;          //!< DXR_LEIA_LIFT_VIEW_GAIN / ViewGain (default 1.0)
	float conv_gain;          //!< DXR_LEIA_LIFT_CONV_GAIN / ConvGain (default 0.4): relative convergence -> NeurD units
	uint64_t interactive_min; //!< DXR_LEIA_LIFT_INTERACTIVE_MIN / InteractiveMin; 0 = unset (header's INTRODUCED_IN)
	uint64_t min_version;     //!< DXR_LEIA_LIFT_MIN_VERSION / MinVersion (default 0.4.6): older NeurD is refused
	int32_t video_model;      //!< DXR_LEIA_LIFT_VIDEO_MODEL / VideoModel: fast (default) | metric (NeurD >= 0.4.6)
	float depth_gain;         //!< DXR_LEIA_LIFT_DEPTH_GAIN / DepthGain (default 2.0): NeurD gain at strength 1
	int32_t dilate;           //!< DXR_LEIA_LIFT_DILATE / Dilate (default 2): NEURD_PROP_DILATE_RADIO, px
	float y_gain;             //!< DXR_LEIA_LIFT_Y_GAIN / YGain (default 1.0): extra vertical look-around scale
	float z_gain;             //!< DXR_LEIA_LIFT_Z_GAIN / ZGain (default 0.5): viewer distance -> NeurD z
	bool offaxis;             //!< DXR_LEIA_LIFT_OFFAXIS / OffAxis (default on): metric
	                          //!< off-axis camera when NeurD has it
	float relief_m;           //!< DXR_LEIA_LIFT_RELIEF_DEPTH_M / ReliefDepthM
	                          //!< (default 0.08): relative relief, metres
	float metric_relief_max_m; //!< DXR_LEIA_LIFT_METRIC_RELIEF_MAX_M /
	                           //!< MetricReliefMaxM (default 0.3), metres
	knob_src src_backend, src_scale, src_view_gain, src_conv_gain, src_interactive_min, src_min_version,
	    src_video_model, src_depth_gain, src_dilate, src_y_gain, src_z_gain, src_offaxis, src_relief,
	    src_metric_relief;
};

bool
env_ieq(const char *a, const char *b)
{
	return _stricmp(a, b) == 0;
}

const wchar_t *const kLiftRegKey = L"SOFTWARE\\DisplayXR\\Leia\\Lift";

/*!
 * Provider hosting reads only the provider's own settings (discovery spec
 * §2.4), so a knob a user set the display-plug-in way -- DXR_LEIA_LIFT_* or
 * HKLM\SOFTWARE\DisplayXR\Leia\Lift -- has no effect. That used to be
 * silent: the knob simply stayed at its default. Say so once per knob, with
 * the `conv set` line that does take effect.
 */
void
warn_if_legacy_knob_ignored(const char *env_name, const wchar_t *reg_name, const char *key)
{
	char val[128] = {};
	const char *where = nullptr;
	const char *e = std::getenv(env_name);
	if (e != nullptr && e[0] != '\0') {
		snprintf(val, sizeof(val), "%s", e);
		where = env_name;
	} else {
		wchar_t w[128] = {};
		DWORD cb = sizeof(w);
		const DWORD flags = RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY;
		const LSTATUS r = RegGetValueW(HKEY_LOCAL_MACHINE, kLiftRegKey, reg_name, flags, nullptr, w, &cb);
		if (r == ERROR_SUCCESS && w[0] != L'\0' &&
		    WideCharToMultiByte(CP_UTF8, 0, w, -1, val, (int)sizeof(val), nullptr, nullptr) > 0) {
			where = "HKLM\\SOFTWARE\\DisplayXR\\Leia\\Lift";
		}
	}
	if (where == nullptr) {
		return;
	}
	static std::mutex mtx;
	static std::vector<std::string> warned;
	{
		std::lock_guard<std::mutex> lock(mtx);
		if (std::find(warned.begin(), warned.end(), std::string(key)) != warned.end()) {
			return;
		}
		warned.emplace_back(key);
	}
	U_LOG_W("Leia lift: knob %s=%s from %s is IGNORED by the leia-conversion provider, which reads only its own "
	        "settings; to apply it: displayxr-cli conv set leia-conversion %s %s",
	        key, val, where, key, val);
}

/*!
 * One knob's raw string: env @p env_name if set and non-empty, else REG_SZ
 * @p reg_name under @p reg (may be NULL), else absent. @p out is UTF-8.
 */
knob_src
knob_lookup(HKEY reg, const char *env_name, const wchar_t *reg_name, char *out, size_t cap)
{
	out[0] = '\0';
	if (g_setting_reader != nullptr) {
		// Provider hosting: the host's settings ONLY (its environment's
		// DXR_CONV_<ID>_<KEY> + the registration's Settings\<KEY>) — never this
		// process's own environment or the display plug-in's knob key
		// (discovery spec §2.4 "Configuration").
		char key[64] = {};
		for (size_t i = 0; i + 1 < sizeof(key) && reg_name[i] != L'\0'; i++) {
			key[i] = (char)(reg_name[i] < 0x80 ? reg_name[i] : '?');
		}
		if (setting_lookup(key, out, cap)) {
			return KSRC_SETTING;
		}
		warn_if_legacy_knob_ignored(env_name, reg_name, key);
		return KSRC_DEFAULT;
	}
	const char *e = std::getenv(env_name);
	if (e != nullptr && e[0] != '\0') {
		snprintf(out, cap, "%s", e);
		return KSRC_ENV;
	}
	if (reg == nullptr) {
		return KSRC_DEFAULT;
	}
	wchar_t w[128] = {};
	DWORD cb = sizeof(w); // bytes, incl. the terminator RegGetValueW guarantees
	LSTATUS r = RegGetValueW(reg, nullptr, reg_name, RRF_RT_REG_SZ, nullptr, w, &cb);
	if (r == ERROR_FILE_NOT_FOUND) {
		return KSRC_DEFAULT;
	}
	if (r != ERROR_SUCCESS) {
		U_LOG_W("Leia lift: HKLM\\SOFTWARE\\DisplayXR\\Leia\\Lift\\%ls unreadable (error %ld, REG_SZ <= 127 chars "
		        "expected) — ignored",
		        reg_name, (long)r);
		return KSRC_DEFAULT;
	}
	if (w[0] == L'\0') {
		return KSRC_DEFAULT;
	}
	int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, nullptr, nullptr);
	if (n <= 0) {
		out[0] = '\0';
		return KSRC_DEFAULT;
	}
	return KSRC_REG;
}

// ---- One grammar per knob, shared by both sources. Each returns false on a
// value it does not recognise (caller WARNs and keeps the default).

bool
parse_backend(const char *v, int *out)
{
	if (env_ieq(v, "auto")) {
		*out = BACKEND_AUTO;
	} else if (env_ieq(v, "cuda")) {
		*out = BACKEND_CUDA;
	} else if (env_ieq(v, "directml") || env_ieq(v, "dml")) {
		*out = BACKEND_DIRECTML;
	} else if (env_ieq(v, "openvino")) {
		*out = BACKEND_OPENVINO;
	} else {
		return false;
	}
	return true;
}

bool
parse_scale(const char *v, int32_t *out)
{
	if (env_ieq(v, "none") || env_ieq(v, "native") || env_ieq(v, "0")) {
		*out = NEURD_INPUT_AUTOSCALING_NONE;
	} else if (env_ieq(v, "720") || env_ieq(v, "720p")) {
		*out = NEURD_INPUT_AUTOSCALING_720P;
	} else if (env_ieq(v, "1080") || env_ieq(v, "1080p")) {
		*out = NEURD_INPUT_AUTOSCALING_1080P;
	} else if (env_ieq(v, "1440") || env_ieq(v, "1440p")) {
		*out = NEURD_INPUT_AUTOSCALING_1440P;
	} else {
		return false;
	}
	return true;
}

bool
parse_float_in(const char *v, float lo, float hi, float *out)
{
	char *end = nullptr;
	float f = std::strtof(v, &end);
	if (end == v || *end != '\0' || !std::isfinite(f) || f < lo || f > hi) {
		return false;
	}
	*out = f;
	return true;
}

//! Strict "MAJ.MIN.PAT" (no sscanf: MSVC C4996). Parts wider than
//! NEURD_MAKE_VERSION's fields are rejected rather than silently masked.
bool
parse_version(const char *v, uint64_t *out)
{
	unsigned long part[3] = {0, 0, 0};
	const char *c = v;
	bool ok = true;
	for (int i = 0; i < 3 && ok; i++) {
		char *end = nullptr;
		part[i] = std::strtoul(c, &end, 10);
		ok = end != c && *end == (i < 2 ? '.' : '\0');
		c = end + (i < 2 ? 1 : 0);
	}
	if (!ok || part[0] > 0xffffUL || part[1] > 0xffffUL) {
		return false;
	}
	*out = NEURD_MAKE_VERSION(part[0], part[1], part[2]);
	return true;
}

//! parse_version, clamped to >= 0.4.4.
bool
parse_interactive_min(const char *v, uint64_t *out)
{
	uint64_t ver = 0;
	if (!parse_version(v, &ver)) {
		return false;
	}
	const uint64_t floor_v = NEURD_MAKE_VERSION(0, 4, 4);
	*out = (ver < floor_v) ? floor_v : ver;
	return true;
}

const char *
scale_str(int32_t a)
{
	switch (a) {
	case NEURD_INPUT_AUTOSCALING_NONE: return "none";
	case NEURD_INPUT_AUTOSCALING_720P: return "720";
	case NEURD_INPUT_AUTOSCALING_1080P: return "1080";
	case NEURD_INPUT_AUTOSCALING_1440P: return "1440";
	default: return "?";
	}
}

const char *
backend_choice_str(int b)
{
	return b == BACKEND_AUTO ? "auto" : backend_str((enum NeurD_backend)b);
}

struct knobs
read_knobs()
{
	struct knobs k = {};
	k.enabled = true;
	k.backend = BACKEND_DIRECTML;
	k.autoscaling = NEURD_INPUT_AUTOSCALING_720P;
	k.view_gain = 1.0f;
	k.conv_gain = 0.4f;
	k.interactive_min = 0;
	k.min_version = kDefaultMinNeurDVersion;
	k.video_model = NEURD_MODEL_VIDEO_RELATIVE_FAST;
	k.depth_gain = kDefaultDepthGain;
	k.dilate = kDefaultDilate;
	k.y_gain = kDefaultYGain;
	k.z_gain = kDefaultZGain;
	k.offaxis = true;
	k.relief_m = kDefaultReliefM;
	k.metric_relief_max_m = kDefaultMetricReliefMaxM;

	char en[32];
	const char *e = nullptr;
	if (g_setting_reader != nullptr) {
		e = setting_lookup("Enable", en, sizeof(en)) ? en : nullptr;
	} else {
		e = std::getenv("DXR_LEIA_LIFT");
	}
	if (e != nullptr && (e[0] == '0' || env_ieq(e, "off") || env_ieq(e, "false"))) {
		k.enabled = false;
	}

	// Explicit 64-bit view: the service is 64-bit, but a WOW64 host must not
	// be redirected to Wow6432Node. Not opened at all under a setting reader.
	HKEY reg = nullptr;
	if (g_setting_reader != nullptr ||
	    RegOpenKeyExW(HKEY_LOCAL_MACHINE, kLiftRegKey, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &reg) != ERROR_SUCCESS) {
		reg = nullptr;
	}

	char v[256];
	knob_src src;

	src = knob_lookup(reg, "DXR_LEIA_LIFT_BACKEND", L"Backend", v, sizeof(v));
	if (src != KSRC_DEFAULT) {
		if (parse_backend(v, &k.backend)) {
			k.src_backend = src;
		} else {
			U_LOG_W("Leia lift: backend '%s' (%s) not recognised (auto|directml|cuda|openvino) — using directml", v,
			        knob_src_str(src));
		}
	}

	src = knob_lookup(reg, "DXR_LEIA_LIFT_SCALE", L"Scale", v, sizeof(v));
	if (src != KSRC_DEFAULT) {
		k.scale_forced = true; // as before: a set-but-unrecognised value still forces 720
		if (parse_scale(v, &k.autoscaling)) {
			k.src_scale = src;
		} else {
			U_LOG_W("Leia lift: scale '%s' (%s) not recognised (720|1080|1440|none) — using 720", v,
			        knob_src_str(src));
		}
	}

	src = knob_lookup(reg, "DXR_LEIA_LIFT_VIEW_GAIN", L"ViewGain", v, sizeof(v));
	if (src != KSRC_DEFAULT) {
		if (parse_float_in(v, 0.0f, 10.0f, &k.view_gain)) {
			k.src_view_gain = src;
		} else {
			U_LOG_W("Leia lift: view gain '%s' (%s) not a number in [0,10] — using 1.0", v, knob_src_str(src));
		}
	}

	src = knob_lookup(reg, "DXR_LEIA_LIFT_Y_GAIN", L"YGain", v, sizeof(v));
	if (src != KSRC_DEFAULT) {
		if (parse_float_in(v, 0.0f, 10.0f, &k.y_gain)) {
			k.src_y_gain = src;
		} else {
			U_LOG_W("Leia lift: y gain '%s' (%s) not a number in [0,10] — using %.1f", v, knob_src_str(src),
			        (double)kDefaultYGain);
		}
	}

	src = knob_lookup(reg, "DXR_LEIA_LIFT_Z_GAIN", L"ZGain", v, sizeof(v));
	if (src != KSRC_DEFAULT) {
		if (parse_float_in(v, -2.0f, 2.0f, &k.z_gain)) {
			k.src_z_gain = src;
		} else {
			U_LOG_W("Leia lift: z gain '%s' (%s) not a number in [-2,2] — using %.1f", v, knob_src_str(src),
			        (double)kDefaultZGain);
		}
	}

	src = knob_lookup(reg, "DXR_LEIA_LIFT_CONV_GAIN", L"ConvGain", v, sizeof(v));
	if (src != KSRC_DEFAULT) {
		if (parse_float_in(v, -2.0f, 2.0f, &k.conv_gain)) {
			k.src_conv_gain = src;
		} else {
			U_LOG_W("Leia lift: conv gain '%s' (%s) not a number in [-2,2] — using 0.4", v, knob_src_str(src));
		}
	}

	src = knob_lookup(reg, "DXR_LEIA_LIFT_INTERACTIVE_MIN", L"InteractiveMin", v, sizeof(v));
	if (src != KSRC_DEFAULT) {
		if (parse_interactive_min(v, &k.interactive_min)) {
			k.src_interactive_min = src;
		} else {
			U_LOG_W("Leia lift: interactive min '%s' (%s) not a version (e.g. 0.4.4) — ignored", v,
			        knob_src_str(src));
		}
	}

	// No clamp: a floor below 0.3.11 just defers to the stream-API check at activation.
	src = knob_lookup(reg, "DXR_LEIA_LIFT_MIN_VERSION", L"MinVersion", v, sizeof(v));
	if (src != KSRC_DEFAULT) {
		if (parse_version(v, &k.min_version)) {
			k.src_min_version = src;
		} else {
			U_LOG_W("Leia lift: min version '%s' (%s) not a version (e.g. 0.4.6) — using %u.%u.%u", v,
			        knob_src_str(src), (unsigned)NEURD_GET_VERSION_MAJOR(kDefaultMinNeurDVersion),
			        (unsigned)NEURD_GET_VERSION_MINOR(kDefaultMinNeurDVersion),
			        (unsigned)NEURD_GET_VERSION_PATCH(kDefaultMinNeurDVersion));
		}
	}

	// The video streams' depth model (NeurD_init_with_options, 0.4.6+): 'fast' = the relative
	// real-time model, 'metric' = NEURD_MODEL_VIDEO_METRIC_QUALITY (metric depth, closer to what the
	// web path's MoGe gives). Photo streams always use the relative photo model (the only one the
	// photo slot accepts).
	src = knob_lookup(reg, "DXR_LEIA_LIFT_DEPTH_GAIN", L"DepthGain", v, sizeof(v));
	if (src != KSRC_DEFAULT) {
		if (parse_float_in(v, 0.0f, 10.0f, &k.depth_gain)) {
			k.src_depth_gain = src;
		} else {
			U_LOG_W("Leia lift: depth gain '%s' (%s) not a number in [0,10] — using %.1f", v, knob_src_str(src),
			        (double)kDefaultDepthGain);
		}
	}

	src = knob_lookup(reg, "DXR_LEIA_LIFT_DILATE", L"Dilate", v, sizeof(v));
	if (src != KSRC_DEFAULT) {
		float d = 0.0f;
		if (parse_float_in(v, 0.0f, 16.0f, &d)) {
			k.dilate = (int32_t)(d + 0.5f);
			k.src_dilate = src;
		} else {
			U_LOG_W("Leia lift: dilate '%s' (%s) not a number in [0,16] — using %d", v, knob_src_str(src),
			        (int)kDefaultDilate);
		}
	}

	src = knob_lookup(reg, "DXR_LEIA_LIFT_OFFAXIS", L"OffAxis", v, sizeof(v));
	if (src != KSRC_DEFAULT) {
		if (env_ieq(v, "1") || env_ieq(v, "on") || env_ieq(v, "true")) {
			k.offaxis = true;
			k.src_offaxis = src;
		} else if (env_ieq(v, "0") || env_ieq(v, "off") || env_ieq(v, "false")) {
			k.offaxis = false;
			k.src_offaxis = src;
		} else {
			U_LOG_W("Leia lift: off-axis '%s' (%s) not recognised (0|1) — using 1", v, knob_src_str(src));
		}
	}

	src = knob_lookup(reg, "DXR_LEIA_LIFT_RELIEF_DEPTH_M", L"ReliefDepthM", v, sizeof(v));
	if (src != KSRC_DEFAULT) {
		if (parse_float_in(v, 0.001f, 5.0f, &k.relief_m)) {
			k.src_relief = src;
		} else {
			U_LOG_W("Leia lift: relief depth '%s' (%s) not a number in [0.001,5] m — using %.2f", v,
			        knob_src_str(src), (double)kDefaultReliefM);
		}
	}

	src = knob_lookup(reg, "DXR_LEIA_LIFT_METRIC_RELIEF_MAX_M", L"MetricReliefMaxM", v, sizeof(v));
	if (src != KSRC_DEFAULT) {
		if (parse_float_in(v, 0.001f, 50.0f, &k.metric_relief_max_m)) {
			k.src_metric_relief = src;
		} else {
			U_LOG_W("Leia lift: metric relief max '%s' (%s) not a number in [0.001,50] m — using %.2f", v,
			        knob_src_str(src), (double)kDefaultMetricReliefMaxM);
		}
	}

	src = knob_lookup(reg, "DXR_LEIA_LIFT_VIDEO_MODEL", L"VideoModel", v, sizeof(v));
	if (src != KSRC_DEFAULT) {
		if (env_ieq(v, "metric")) {
			k.video_model = NEURD_MODEL_VIDEO_METRIC_QUALITY;
			k.src_video_model = src;
		} else if (env_ieq(v, "fast")) {
			k.video_model = NEURD_MODEL_VIDEO_RELATIVE_FAST;
			k.src_video_model = src;
		} else {
			U_LOG_W("Leia lift: video model '%s' (%s) not recognised (fast|metric) — using fast", v,
			        knob_src_str(src));
		}
	}

	if (reg != nullptr) {
		RegCloseKey(reg);
	}
	return k;
}

/*
 *
 * Compute shaders for the bridge (compiled at runtime on NeurD's device).
 *
 */

// Bridge texture (typed RGBA8/BGRA8 UNORM view — the view's format swizzles, so
// .rgba is always R,G,B,A) -> tightly packed RGBA8 raw buffer.
const char *kPackCs = R"(
cbuffer P : register(b0) { uint W; uint H; uint StrideBytes; uint Pad; };
Texture2D<float4> Src : register(t0);
RWByteAddressBuffer Dst : register(u0);
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= W || id.y >= H) return;
	uint4 u = (uint4)round(saturate(Src.Load(int3(id.xy, 0))) * 255.0);
	Dst.Store(id.y * StrideBytes + id.x * 4, u.r | (u.g << 8) | (u.b << 16) | (u.a << 24));
}
)";

// NeurD's RGBA8 raw output buffer -> bridge output texture.
const char *kUnpackCs = R"(
cbuffer P : register(b0) { uint W; uint H; uint StrideBytes; uint Pad; };
RWByteAddressBuffer Src : register(u0);
RWTexture2D<unorm float4> Dst : register(u1);
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= W || id.y >= H) return;
	uint v = Src.Load(id.y * StrideBytes + id.x * 4);
	Dst[id.xy] = float4(v & 0xFF, (v >> 8) & 0xFF, (v >> 16) & 0xFF, (v >> 24) & 0xFF) / 255.0;
}
)";

// NeurD's RGBA8 depth buffer -> single-channel R8 bridge (DEPTH contract: one
// channel). NeurD writes the normalised disparity replicated into RGB; R is kept.
// Polarity: NeurD is disparity-like (near = HIGH); the lift spec's RELATIVE is
// larger = FARTHER, so the value is flipped here. Dst is an R8_UNORM UAV, so
// 1 - v stays in [0,1].
const char *kUnpackR8Cs = R"(
cbuffer P : register(b0) { uint W; uint H; uint StrideBytes; uint Pad; };
RWByteAddressBuffer Src : register(u0);
RWTexture2D<unorm float> Dst : register(u1);
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= W || id.y >= H) return;
	Dst[id.xy] = 1.0 - (float)(Src.Load(id.y * StrideBytes + id.x * 4) & 0xFF) / 255.0;
}
)";

/*
 *
 * Process-wide NeurD instance.
 *
 */

enum gstate : uint32_t
{
	G_UNPROBED = 0, //!< Nothing looked at yet.
	G_ABSENT,       //!< No NeurD.dll found. Re-probed (kReprobeMs / on stream create): NeurD
	                //!< installed after the service started is picked up without a restart.
	G_LOADING,      //!< Background worker is loading / initialising.
	G_RETRY_WAIT,   //!< Licence activation hit the network; retry after next_retry_ms.
	G_READY,        //!< Up; converts allowed. Never left: NeurD is never unloaded.
	G_FAILED,       //!< Failure. fail_recheckable: file-rooted (too old / unloadable) —
	                //!< retried when NeurD.dll changes (path, size or mtime). Otherwise
	                //!< (bad licence, no DX device, init error) permanent for the process.
};

struct global
{
	std::mutex mtx; //!< Serialises every NeurD call + NeurD-context use + the fields below.

	std::atomic<uint32_t> state{G_UNPROBED};
	std::atomic<bool> worker_running{false};
	std::atomic<uint64_t> next_retry_ms{0};
	std::atomic<uint64_t> next_reprobe_ms{0}; //!< ABSENT / recheckable FAILED: next discovery re-run.
	std::atomic<bool> k0_set{false};          //!< k0 / requested_backend captured (first worker start).

	//! Discovery + the file-rooted failure stamp. Guarded by probe_mtx (never held
	//! across a load or any NeurD call).
	std::mutex probe_mtx;
	char cand_path[MAX_PATH] = {};   //!< NeurD.dll the next/last worker loads (full path).
	const char *cand_where = "?";    //!< Which discovery step found it.
	bool fail_recheckable = false;   //!< FAILED for a reason a new NeurD.dll can fix.
	char fail_path[MAX_PATH] = {};   //!< ...and the file it was about, as it was then:
	uint64_t fail_size = 0;
	uint64_t fail_mtime = 0;
	HMODULE failed_lib = nullptr;    //!< A refused NeurD that stayed mapped (no FreeLibrary).
	std::atomic<uint64_t> latency_ns{0}; //!< EMA of full convert wall time; 0 = none yet.
	//! The breakdown behind latency_ns, same 7/8 EMA, 0 = none yet. Written only
	//! on a successful convert and only when DXR_LEIA_LIFT_STAGE_LOG is set.
	//! head = lock + input validation + bridge setup, in = step 1 (copy to the
	//! input bridge + drain), pack = step 2 (pack CS + drain), prep = steps 3-4b
	//! (props, viewpoints, camera), conv = step 5 (the NeurD call), out = steps
	//! 5a-6 (depth, layout, unpack CS + drain).
	std::atomic<uint64_t> stage_head_ns{0};
	std::atomic<uint64_t> stage_in_ns{0};
	std::atomic<uint64_t> stage_pack_ns{0};
	std::atomic<uint64_t> stage_prep_ns{0};
	std::atomic<uint64_t> stage_conv_ns{0};
	std::atomic<uint64_t> stage_out_ns{0};
	std::atomic<uint64_t> stage_n{0}; //!< converts counted into the EMAs above
	std::atomic<uint32_t> streams_live{0};

	int requested_backend = BACKEND_DIRECTML; //!< First acquirer's choice (NeurD's forced backend is sticky).
	int32_t default_autoscaling = NEURD_INPUT_AUTOSCALING_720P;
	struct knobs k0 = {}; //!< First acquirer's knobs (logged + interactive_min at activation).

	HMODULE lib = nullptr;
	struct NeurD const *nd = nullptr;
	enum NeurD_backend backend = NEURD_BACKEND_DIRECTML;
	char backend_name[32] = {};
	// Module info (runtime XRT_DP_LIFT_HAS_MODULE_INFO): why the last activation
	// failed, and NeurD's own licence line. Written by the worker / the log
	// callback, read by get_caps; info_mtx only (never held across a NeurD call).
	std::mutex info_mtx;
	uint32_t fail_kind = LEIA_LIFT_MODULE_UNKNOWN;
	char fail_detail[96] = {};
	char licence[64] = {};

	ID3D11Device *nd_dev = nullptr; //!< NeurD-owned (never Released) unless nd_dev_owned.
	bool nd_dev_owned = false;      //!< nd_dev is the plug-in's own device (NeurD < 0.4.3): Release it.
	ID3D11DeviceContext *nd_ctx = nullptr;
	ID3D11Query *nd_done = nullptr;
	ID3D11ComputeShader *cs_pack = nullptr;
	ID3D11ComputeShader *cs_unpack = nullptr;
	ID3D11ComputeShader *cs_unpack_r8 = nullptr;
	ID3D11Buffer *cb = nullptr;
	LUID nd_luid = {};

	int refcount = 0;
	uint64_t next_stream_id = 1;
	//! Written under g.mtx; atomic because caps reads it lock-free.
	std::atomic<bool> interactive_unavailable{false};
	//! DXR_LEIA_LIFT_INTERACTIVE_MIN admitted a NeurD older than the header's
	//! INTRODUCED_IN: call the table slot directly (the inline wrapper would
	//! re-check 0.4.5 and return OUTDATED_RUNTIME). Set at activation.
	bool interactive_direct_slot = false;

	//! NeurD >= 0.4.9 entry points (media_sdk #561), resolved at
	//! activation. Written once before the store that publishes G_READY
	//! (caps reads them lock-free after it).
	bool stream_props = false; //!< NeurD_set/get_stream_prop_1f/1i:
	                           //!< per-stream convert props
	bool float_depth = false;  //!< NeurD_convert_stream_dx_ex want_depth (DirectML only)
	bool offaxis = false;      //!< NeurD_convert_stream_dx_ex OFFAXIS camera

	//! Last-applied global NeurD properties (avoid a worker round-trip per prop per frame).
	bool props_valid = false;
	int32_t p_out_type = -1, p_tiles_w = -1, p_tiles_h = -1, p_inpaint = -1, p_autoscale = -1, p_autoconv = -1;
	float p_conv = -1.0f, p_gain = -1.0f;
	int32_t p_dilate = -1;
};

global g;

uint64_t
now_ms()
{
	return GetTickCount64();
}

/*
 * DLL location — mirrors NeurD's own loader order. Presence probe is separate
 * from the load so caps can say "activating" without pulling NeurD (and its
 * CUDA/DirectML/OpenVINO dependency tree) into the process on the caller's
 * thread.
 */
bool
registry_neurd_path(char *out, size_t cap)
{
	HKEY key = nullptr;
	if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\LeiaInc\\NeurD", 0, KEY_READ, &key) != ERROR_SUCCESS) {
		return false;
	}
	char dir[MAX_PATH] = {};
	DWORD sz = sizeof(dir);
	LSTATUS r = RegGetValueA(key, nullptr, nullptr, RRF_RT_REG_SZ, nullptr, dir, &sz);
	RegCloseKey(key);
	if (r != ERROR_SUCCESS || dir[0] == '\0') {
		return false;
	}
	size_t n = strlen(dir);
	const char *sep = (dir[n - 1] == '\\' || dir[n - 1] == '/') ? "" : "\\";
	int w = snprintf(out, cap, "%s%sNeurD.dll", dir, sep);
	return w > 0 && (size_t)w < cap;
}

bool
file_exists(const char *path)
{
	DWORD a = GetFileAttributesA(path);
	return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

/*!
 * Resolve NeurD.dll to a full path in NeurD's loader order (PATH -> NEURD_PATH ->
 * HKLM\SOFTWARE\LeiaInc\NeurD). Loads nothing. Re-run on every re-probe: the
 * registry step is what finds a NeurD installed AFTER this (long-lived) process
 * started — its PATH is a snapshot from process start.
 */
bool
neurd_resolve(char *out, size_t cap, const char **out_where)
{
	char buf[MAX_PATH];
	// Provider hosting: an explicit NeurDPath setting pins the module — it is
	// the only place looked at (a vendor, or a test, names the exact file).
	if (setting_lookup("NeurDPath", buf, sizeof(buf))) {
		*out_where = "NeurDPath setting";
		if (!file_exists(buf)) {
			return false;
		}
		snprintf(out, cap, "%s", buf);
		return true;
	}
	DWORD n = SearchPathA(nullptr, "NeurD.dll", nullptr, MAX_PATH, buf, nullptr);
	if (n != 0 && n < MAX_PATH && file_exists(buf)) {
		snprintf(out, cap, "%s", buf);
		*out_where = "PATH";
		return true;
	}
	const char *np = std::getenv("NEURD_PATH");
	if (np != nullptr && np[0] != '\0' && file_exists(np)) {
		snprintf(out, cap, "%s", np);
		*out_where = "NEURD_PATH";
		return true;
	}
	if (registry_neurd_path(buf, sizeof(buf)) && file_exists(buf)) {
		snprintf(out, cap, "%s", buf);
		*out_where = "HKLM\\SOFTWARE\\LeiaInc\\NeurD";
		return true;
	}
	return false;
}

//! Size + last-write time of @p path (the "did NeurD.dll change" stamp).
bool
file_stamp(const char *path, uint64_t *out_size, uint64_t *out_mtime)
{
	WIN32_FILE_ATTRIBUTE_DATA d = {};
	if (!GetFileAttributesExA(path, GetFileExInfoStandard, &d)) {
		return false;
	}
	*out_size = ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow;
	*out_mtime = ((uint64_t)d.ftLastWriteTime.dwHighDateTime << 32) | d.ftLastWriteTime.dwLowDateTime;
	return true;
}

/*!
 * NeurD version from the DLL's VERSIONINFO resource (NeurD.dll carries one, e.g.
 * FileVersion 0.4.6), read WITHOUT loading the DLL — so a too-old NeurD is refused
 * before it is ever mapped, and its installer can replace the file while this
 * process keeps running. (version.lib is already linked for the SR version
 * tripwires.) False = no usable resource (then the version is checked after the
 * load, as before).
 */
bool
file_neurd_version(const char *path, uint64_t *out)
{
	DWORD handle = 0;
	DWORD sz = GetFileVersionInfoSizeA(path, &handle);
	if (sz == 0) {
		return false;
	}
	std::vector<uint8_t> blob(sz);
	if (!GetFileVersionInfoA(path, 0, sz, blob.data())) {
		return false;
	}
	VS_FIXEDFILEINFO *ffi = nullptr;
	UINT len = 0;
	if (!VerQueryValueA(blob.data(), "\\", reinterpret_cast<void **>(&ffi), &len) || ffi == nullptr ||
	    len < sizeof(*ffi) || ffi->dwSignature != 0xFEEF04BD) {
		return false;
	}
	const uint32_t maj = HIWORD(ffi->dwFileVersionMS), min = LOWORD(ffi->dwFileVersionMS),
	               pat = HIWORD(ffi->dwFileVersionLS);
	if (maj == 0 && min == 0 && pat == 0) {
		return false; // unset resource: no information
	}
	*out = NEURD_MAKE_VERSION(maj, min, pat);
	return true;
}

//! VERSIONINFO ProductName of @p path (first translation), "" when none. No load.
void
file_product_name(const char *path, char *out, size_t cap)
{
	out[0] = '\0';
	DWORD handle = 0;
	DWORD sz = GetFileVersionInfoSizeA(path, &handle);
	if (sz == 0) {
		return;
	}
	std::vector<uint8_t> blob(sz);
	if (!GetFileVersionInfoA(path, 0, sz, blob.data())) {
		return;
	}
	struct lang_cp
	{
		WORD lang, cp;
	} *tr = nullptr;
	UINT len = 0;
	if (!VerQueryValueA(blob.data(), "\\VarFileInfo\\Translation", reinterpret_cast<void **>(&tr), &len) ||
	    tr == nullptr || len < sizeof(*tr)) {
		return;
	}
	char q[64];
	snprintf(q, sizeof(q), "\\StringFileInfo\\%04x%04x\\ProductName", (unsigned)tr[0].lang, (unsigned)tr[0].cp);
	char *v = nullptr;
	if (VerQueryValueA(blob.data(), q, reinterpret_cast<void **>(&v), &len) && v != nullptr && len > 0) {
		snprintf(out, cap, "%s", v);
	}
}

/*!
 * Record a FAILED whose cause lives in the NeurD.dll file (too old, unloadable),
 * so kick() can retry once that file changes. @p mapped = the refused module was
 * left mapped (no FreeLibrary).
 */
void
mark_file_failure(const char *path, HMODULE mapped)
{
	std::lock_guard<std::mutex> lock(g.probe_mtx);
	g.fail_recheckable = true;
	snprintf(g.fail_path, sizeof(g.fail_path), "%s", path);
	if (!file_stamp(path, &g.fail_size, &g.fail_mtime)) {
		g.fail_size = g.fail_mtime = 0;
	}
	if (mapped != nullptr) {
		g.failed_lib = mapped;
	}
	g.next_reprobe_ms.store(now_ms() + kReprobeMs);
}

//! Record why activation failed, for the dashboard (call right before
//! storing G_FAILED).
void
note_failure(uint32_t kind, const char *fmt, ...)
{
	std::lock_guard<std::mutex> lock(g.info_mtx);
	g.fail_kind = kind;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(g.fail_detail, sizeof(g.fail_detail), fmt, ap);
	va_end(ap);
}

void
neurd_log_cb(const char *msg, int size)
{
	if (msg == nullptr || size <= 0) {
		return;
	}
	// Not NUL-terminated (NeurD contract). Trim a trailing newline.
	while (size > 0 && (msg[size - 1] == '\n' || msg[size - 1] == '\r')) {
		size--;
	}
	// NeurD says which licence it runs under ("License: Leia internal use only"
	// for the internal build): keep it for the dashboard, verbatim.
	{
		const std::string line(msg, (size_t)size);
		const size_t at = line.find("License:");
		if (at != std::string::npos) {
			std::lock_guard<std::mutex> lock(g.info_mtx);
			snprintf(g.licence, sizeof(g.licence), "%s", line.c_str() + at);
		}
	}
	// Until the module is READY these are one-off activation/init lines (licence, model paths,
	// adapter) and the only place NeurD says WHY an init failed — surface them at the default
	// log level. Once READY they can be per-stream chatter, so drop back to INFO.
	if (g.state.load() != G_READY) {
		U_LOG_W("NeurD: %.*s", size, msg);
	} else {
		U_LOG_I("NeurD: %.*s", size, msg);
	}
}

bool
enable_mt_protection(ID3D11DeviceContext *ctx, const char *who)
{
	ID3D11Multithread *mt = nullptr;
	if (FAILED(ctx->QueryInterface(__uuidof(ID3D11Multithread), (void **)&mt)) || mt == nullptr) {
		U_LOG_W("Leia lift: %s context has no ID3D11Multithread — concurrent use is unsafe", who);
		return false;
	}
	if (!mt->GetMultithreadProtected()) {
		mt->SetMultithreadProtected(TRUE);
		U_LOG_W("Leia lift: enabled ID3D11Multithread protection on the %s immediate context", who);
	}
	mt->Release();
	return true;
}

bool
device_luid(ID3D11Device *dev, LUID *out)
{
	IDXGIDevice *dxgi = nullptr;
	if (FAILED(dev->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi)) || dxgi == nullptr) {
		return false;
	}
	IDXGIAdapter *ad = nullptr;
	bool ok = false;
	if (SUCCEEDED(dxgi->GetAdapter(&ad)) && ad != nullptr) {
		DXGI_ADAPTER_DESC d = {};
		if (SUCCEEDED(ad->GetDesc(&d))) {
			*out = d.AdapterLuid;
			ok = true;
		}
		ad->Release();
	}
	dxgi->Release();
	return ok;
}

ID3D11ComputeShader *
compile_cs(ID3D11Device *dev, const char *src, const char *name)
{
	ID3DBlob *blob = nullptr;
	ID3DBlob *err = nullptr;
	HRESULT hr = D3DCompile(src, strlen(src), name, nullptr, nullptr, "main", "cs_5_0", 0, 0, &blob, &err);
	if (FAILED(hr)) {
		U_LOG_E("Leia lift: %s compile failed: %s", name,
		        err != nullptr ? (const char *)err->GetBufferPointer() : "(no log)");
		safe_release(err);
		return nullptr;
	}
	safe_release(err);
	ID3D11ComputeShader *cs = nullptr;
	hr = dev->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &cs);
	blob->Release();
	if (FAILED(hr)) {
		U_LOG_E("Leia lift: CreateComputeShader(%s) failed: 0x%08x", name, (unsigned)hr);
		return nullptr;
	}
	return cs;
}

/*!
 * NeurD_convert_stream_dx_interactive, honouring DXR_LEIA_LIFT_INTERACTIVE_MIN:
 * the header's inline wrapper re-checks version >= INTRODUCED_IN (0.4.5), so
 * when the override admitted an older-reporting runtime the table slot is
 * called directly (same arguments minus @p nd). Called with g.mtx held.
 */
enum NeurD_status
nd_convert_stream_dx_interactive(struct NeurD const *nd, struct NeurD_stream *stream, struct NeurD_image const *input,
                                 const float *viewpoints_xyz, int size, enum NeurD_pixel_format output_pix_fmt,
                                 struct NeurD_image *output)
{
	if (g.interactive_direct_slot && nd->convert_stream_dx_interactive != nullptr) {
		return nd->convert_stream_dx_interactive(stream, input, viewpoints_xyz, size, output_pix_fmt, output);
	}
	return NeurD_convert_stream_dx_interactive(nd, stream, input, viewpoints_xyz, size, output_pix_fmt, output);
}

//! Drop g.nd_dev: Released only when the plug-in created it. Called with g.mtx held.
void
release_nd_dev_locked()
{
	if (g.nd_dev_owned) {
		safe_release(g.nd_dev);
	}
	g.nd_dev = nullptr;
	g.nd_dev_owned = false;
}

//! Build the NeurD-device side of the bridge. Called with g.mtx held.
bool
setup_nd_device_locked()
{
	if (LEIA_NEURD_HAS(g.nd, get_dx_device)) {
		g.nd_dev = static_cast<ID3D11Device *>(NeurD_get_dx_device(g.nd));
		g.nd_dev_owned = false;
		if (g.nd_dev == nullptr) {
			U_LOG_W("Leia lift: NeurD backend '%s' exposes no D3D11 device — the D3D11 lift path needs the "
			        "DirectML backend (DXR_LEIA_LIFT_BACKEND=directml). Lift unavailable.",
			        g.backend_name);
			return false;
		}
	} else {
		// NeurD < 0.4.3: no get_dx_device. NeurD takes the device from the
		// input buffer (GetDevice) and returns its output on that device, so
		// the plug-in supplies the device — default adapter, as NeurD's own
		// example does.
		ID3D11Device *dev = nullptr;
		ID3D11DeviceContext *ctx = nullptr;
		HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
		                               nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
		if (FAILED(hr) || dev == nullptr || ctx == nullptr) {
			U_LOG_W("Leia lift: NeurD < 0.4.3 and D3D11CreateDevice for the plug-in's bridge device failed "
			        "(0x%08x) — lift unavailable",
			        (unsigned)hr);
			safe_release(ctx);
			safe_release(dev);
			return false;
		}
		// GetImmediateContext below takes its own reference.
		ctx->Release();
		g.nd_dev = dev;
		g.nd_dev_owned = true;
		LUID l = {};
		const bool have_luid = device_luid(dev, &l);
		U_LOG_W("Leia lift: NeurD < 0.4.3: no get_dx_device — using the plug-in's own D3D11 device on the "
		        "default adapter (LUID %08lx:%08lx)%s",
		        have_luid ? (unsigned long)l.HighPart : 0UL, have_luid ? (unsigned long)l.LowPart : 0UL,
		        g.backend == NEURD_BACKEND_CUDA ? ""
		                                        : " — NeurD 0.3.x's DX path needs the CUDA backend "
		                                          "(DXR_LEIA_LIFT_BACKEND=cuda); converts may fail");
	}
	g.nd_dev->GetImmediateContext(&g.nd_ctx);
	enable_mt_protection(g.nd_ctx, "NeurD");

	D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
	g.cs_pack = compile_cs(g.nd_dev, kPackCs, "leia_lift_pack");
	g.cs_unpack = compile_cs(g.nd_dev, kUnpackCs, "leia_lift_unpack");
	g.cs_unpack_r8 = compile_cs(g.nd_dev, kUnpackR8Cs, "leia_lift_unpack_r8");
	D3D11_BUFFER_DESC bd = {};
	bd.ByteWidth = 16;
	bd.Usage = D3D11_USAGE_DYNAMIC;
	bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	if (g.cs_pack == nullptr || g.cs_unpack == nullptr || g.cs_unpack_r8 == nullptr || FAILED(g.nd_dev->CreateQuery(&qd, &g.nd_done)) ||
	    FAILED(g.nd_dev->CreateBuffer(&bd, nullptr, &g.cb))) {
		U_LOG_W("Leia lift: bridge setup on NeurD's device failed — lift unavailable");
		safe_release(g.cs_pack);
		safe_release(g.cs_unpack);
		safe_release(g.cs_unpack_r8);
		safe_release(g.nd_done);
		safe_release(g.cb);
		safe_release(g.nd_ctx);
		release_nd_dev_locked();
		return false;
	}
	if (device_luid(g.nd_dev, &g.nd_luid)) {
		U_LOG_W("Leia lift: NeurD D3D11 device on adapter LUID %08lx:%08lx (FL 0x%x)",
		        (unsigned long)g.nd_luid.HighPart, (unsigned long)g.nd_luid.LowPart,
		        (unsigned)g.nd_dev->GetFeatureLevel());
	}
	return true;
}

/*!
 * Background worker: load (once) + init (retryable). Runs detached; publishes
 * the outcome through g.state.
 */
void
activation_worker()
{
	uint32_t next = G_FAILED;
	{
		std::lock_guard<std::mutex> lock(g.probe_mtx);
		g.fail_recheckable = false; // set again only by mark_file_failure
	}
	{
		// Load happens once per process. NOT under g.mtx for the slow part —
		// but nothing else touches g.lib / g.nd until state says READY.
		if (g.nd == nullptr) {
			char path[MAX_PATH];
			const char *where = "?";
			{
				std::lock_guard<std::mutex> lock(g.probe_mtx);
				snprintf(path, sizeof(path), "%s", g.cand_path);
				where = g.cand_where;
			}
			// Refuse a too-old NeurD from its version resource, before it is
			// mapped: nothing stays loaded, so its installer can replace the
			// file under the running service and the re-check (kick) adopts it.
			uint64_t file_ver = 0;
			if (file_neurd_version(path, &file_ver) && file_ver < g.k0.min_version) {
				U_LOG_W("Leia lift: NeurD.dll at %s (%s) is version %u.%u.%u, older than the minimum %u.%u.%u "
				        "(%s) — not loaded, lift unavailable; callers fall back to their own conversion path. "
				        "Re-checked when the file changes. Install NeurD >= %u.%u.%u, or set MinVersion "
				        "(HKLM\\SOFTWARE\\DisplayXR\\Leia\\Lift) / DXR_LEIA_LIFT_MIN_VERSION to override",
				        path, where, NEURD_GET_VERSION_MAJOR(file_ver), NEURD_GET_VERSION_MINOR(file_ver),
				        NEURD_GET_VERSION_PATCH(file_ver), NEURD_GET_VERSION_MAJOR(g.k0.min_version),
				        NEURD_GET_VERSION_MINOR(g.k0.min_version), NEURD_GET_VERSION_PATCH(g.k0.min_version),
				        knob_src_str(g.k0.src_min_version), NEURD_GET_VERSION_MAJOR(g.k0.min_version),
				        NEURD_GET_VERSION_MINOR(g.k0.min_version), NEURD_GET_VERSION_PATCH(g.k0.min_version));
				mark_file_failure(path, nullptr);
				note_failure(LEIA_LIFT_MODULE_TOO_OLD, "NeurD %u.%u.%u is older than the minimum %u.%u.%u",
				             NEURD_GET_VERSION_MAJOR(file_ver), NEURD_GET_VERSION_MINOR(file_ver),
				             NEURD_GET_VERSION_PATCH(file_ver), NEURD_GET_VERSION_MAJOR(g.k0.min_version),
				             NEURD_GET_VERSION_MINOR(g.k0.min_version), NEURD_GET_VERSION_PATCH(g.k0.min_version));
				g.state.store(G_FAILED);
				g.worker_running.store(false);
				return;
			}
			HMODULE lib = LoadLibraryExA(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			if (lib == nullptr) {
				const unsigned long err = (unsigned long)GetLastError();
				U_LOG_W("Leia lift: NeurD.dll found at %s (%s) but LoadLibrary failed (err %lu) — lift "
				        "unavailable; re-checked when the file changes",
				        path, where, err);
				mark_file_failure(path, nullptr);
				note_failure(LEIA_LIFT_MODULE_LOAD_FAILED, "NeurD.dll found but failed to load (error %lu)", err);
				g.state.store(G_FAILED);
				g.worker_running.store(false);
				return;
			}
			HMODULE prev_failed = nullptr;
			{
				std::lock_guard<std::mutex> lock(g.probe_mtx);
				prev_failed = g.failed_lib;
			}
			if (lib == prev_failed) {
				// The loader handed back the module refused earlier (same path; it
				// stayed mapped, see below): the new file cannot be seen from this
				// process. Drop the extra reference and wait for the next change.
				FreeLibrary(lib);
				U_LOG_W("Leia lift: NeurD.dll at %s changed, but the version refused earlier is still mapped in "
				        "this process — restart the process to use the new NeurD",
				        path);
				mark_file_failure(path, nullptr);
				note_failure(LEIA_LIFT_MODULE_LOAD_FAILED,
				             "NeurD was updated; restart the DisplayXR service to use the new one");
				g.state.store(G_FAILED);
				g.worker_running.store(false);
				return;
			}
			auto load = reinterpret_cast<PFN_NeurD_load>(reinterpret_cast<void *>(GetProcAddress(lib, "NeurD_load")));
			struct NeurD_load_request req = {NEURD_VERSION};
			struct NeurD const *nd = load != nullptr ? load(&req) : nullptr;
			if (nd == nullptr) {
				U_LOG_W("Leia lift: NeurD.dll (%s) has no usable NeurD_load — lift unavailable", where);
				// Deliberately no FreeLibrary: NeurD may have spun threads.
				mark_file_failure(path, lib);
				note_failure(LEIA_LIFT_MODULE_LOAD_FAILED, "NeurD.dll has no usable NeurD_load");
				g.state.store(G_FAILED);
				g.worker_running.store(false);
				return;
			}
			U_LOG_W("Leia lift: loaded NeurD %u.%u.%u from %s (plug-in built against %u.%u.%u)",
			        NEURD_GET_VERSION_MAJOR(nd->version), NEURD_GET_VERSION_MINOR(nd->version),
			        NEURD_GET_VERSION_PATCH(nd->version), where,
			        NEURD_GET_VERSION_MAJOR(NEURD_VERSION),
			        NEURD_GET_VERSION_MINOR(NEURD_VERSION),
			        NEURD_GET_VERSION_PATCH(NEURD_VERSION));
			// Before backend / init / licensing: an unsupported NeurD never initialises.
			// Self-sufficient WARN — the knobs line below prints only after a good init.
			if (nd->version < g.k0.min_version) {
				U_LOG_W("Leia lift: NeurD %u.%u.%u is older than the minimum %u.%u.%u (%s) — lift unavailable; "
				        "callers fall back to their own conversion path. Install NeurD >= %u.%u.%u, or set "
				        "MinVersion (HKLM\\SOFTWARE\\DisplayXR\\Leia\\Lift) / DXR_LEIA_LIFT_MIN_VERSION to override",
				        NEURD_GET_VERSION_MAJOR(nd->version), NEURD_GET_VERSION_MINOR(nd->version),
				        NEURD_GET_VERSION_PATCH(nd->version), NEURD_GET_VERSION_MAJOR(g.k0.min_version),
				        NEURD_GET_VERSION_MINOR(g.k0.min_version), NEURD_GET_VERSION_PATCH(g.k0.min_version),
				        knob_src_str(g.k0.src_min_version), NEURD_GET_VERSION_MAJOR(g.k0.min_version),
				        NEURD_GET_VERSION_MINOR(g.k0.min_version), NEURD_GET_VERSION_PATCH(g.k0.min_version));
				// Deliberately no FreeLibrary: NeurD may have spun threads. (A NeurD
				// with a version resource is refused before the load, above.)
				mark_file_failure(path, lib);
				note_failure(LEIA_LIFT_MODULE_TOO_OLD, "NeurD %u.%u.%u is older than the minimum %u.%u.%u",
				             NEURD_GET_VERSION_MAJOR(nd->version), NEURD_GET_VERSION_MINOR(nd->version),
				             NEURD_GET_VERSION_PATCH(nd->version), NEURD_GET_VERSION_MAJOR(g.k0.min_version),
				             NEURD_GET_VERSION_MINOR(g.k0.min_version), NEURD_GET_VERSION_PATCH(g.k0.min_version));
				g.state.store(G_FAILED);
				g.worker_running.store(false);
				return;
			}
			if (NEURD_GET_VERSION_MAJOR(nd->version) != 0 ||
			    !LEIA_NEURD_HAS(nd, convert_stream_dx) || !LEIA_NEURD_HAS(nd, create_stream) ||
			    !LEIA_NEURD_HAS(nd, set_prop_1i) || !LEIA_NEURD_HAS(nd, set_prop_1f)) {
				U_LOG_W("Leia lift: NeurD runtime too old/new for the D3D11 stream path (need 0.3.11+, "
				        "major 0) — lift unavailable");
				mark_file_failure(path, lib);
				note_failure(LEIA_LIFT_MODULE_TOO_OLD, "NeurD %u.%u.%u lacks the D3D11 stream API (needs 0.3.11+)",
				             NEURD_GET_VERSION_MAJOR(nd->version), NEURD_GET_VERSION_MINOR(nd->version),
				             NEURD_GET_VERSION_PATCH(nd->version));
				g.state.store(G_FAILED);
				g.worker_running.store(false);
				return;
			}
			g.lib = lib;
			g.nd = nd;
			if (LEIA_NEURD_HAS(nd, set_logger_callback)) {
				NeurD_set_logger_callback(nd, neurd_log_cb);
			}
		}

		struct NeurD const *nd = g.nd;

		// Properties that must precede init (NeurD reads some at init time):
		// the defaults this plug-in wants for every stream.
		NeurD_set_prop_1i(nd, NEURD_PROP_OUTPUT_TYPE, NEURD_OUTPUT_IMAGE_TYPE_SBS);
		NeurD_set_prop_1i(nd, NEURD_PROP_INPUT_AUTOSCALING, g.default_autoscaling);
		NeurD_set_prop_1i(nd, NEURD_PROP_INPAINT_TYPE, NEURD_INPAINT_TYPE_V1_STRETCH);

		// Backend must be forced immediately before init. NeurD keeps a forced
		// backend across deinit, so this is effectively set once per process.
		if (g.requested_backend != BACKEND_AUTO && LEIA_NEURD_HAS(nd, set_backend)) {
			enum NeurD_status bs = NeurD_set_backend(nd, (enum NeurD_backend)g.requested_backend);
			if (bs != NEURD_SUCCESS) {
				U_LOG_W("Leia lift: NeurD_set_backend(%s) -> %s", backend_str((enum NeurD_backend)g.requested_backend),
				        status_str(bs));
			}
		}

		enum NeurD_status st;
		if (LEIA_NEURD_HAS(nd, init_with_options)) {
			struct NeurD_init_options opts = {};
			opts.struct_size = sizeof(opts);
			opts.photo_model_id = NEURD_MODEL_PHOTO_RELATIVE_QUALITY;
			opts.video_model_id = g.k0.video_model;
			st = NeurD_init_with_options(nd, 1 /* multithreaded: we call from the runtime's lift thread */, &opts);
		} else if (LEIA_NEURD_HAS(nd, init)) {
			st = NeurD_init(nd, 1);
		} else {
			st = NEURD_UNAVAILABLE_OUTDATED_RUNTIME;
		}

		if (st == NEURD_LICENSE_NETWORK_ERROR || st == NEURD_NETWORK_ERROR) {
			g.next_retry_ms.store(now_ms() + kActivationRetryMs);
			U_LOG_W("Leia lift: NeurD licence activation needs the network (%s) — reporting ACTIVATING, "
			        "retrying in %llus",
			        status_str(st), (unsigned long long)(kActivationRetryMs / 1000));
			g.state.store(G_RETRY_WAIT);
			g.worker_running.store(false);
			return;
		}
		if (st != NEURD_SUCCESS) {
			U_LOG_W("Leia lift: NeurD init failed: %s — lift unavailable", status_str(st));
			if (st == NEURD_INVALID_LICENSE) {
				note_failure(LEIA_LIFT_MODULE_UNLICENSED, "NeurD licence refused (INVALID_LICENSE)");
			} else {
				note_failure(LEIA_LIFT_MODULE_LOAD_FAILED, "NeurD init failed: %s", status_str(st));
			}
			g.state.store(G_FAILED);
			g.worker_running.store(false);
			return;
		}

		enum NeurD_backend be = (g.requested_backend == BACKEND_AUTO)
		                                 ? NEURD_BACKEND_DIRECTML
		                                 : (enum NeurD_backend)g.requested_backend;
		if (LEIA_NEURD_HAS(nd, get_backend)) {
			NeurD_get_backend(nd, &be);
		}

		std::lock_guard<std::mutex> lock(g.mtx);
		g.backend = be;
		snprintf(g.backend_name, sizeof(g.backend_name), "neurd-%s", backend_str(be));
		const struct knobs &k0 = g.k0;
		uint64_t interactive_min = NEURD_convert_stream_dx_interactive_INTRODUCED_IN;
		if (k0.interactive_min != 0) {
			interactive_min = k0.interactive_min;
		}
		U_LOG_W("Leia lift: knobs backend=%s(%s) interactive_min=%u.%u.%u(%s) min_version=%u.%u.%u(%s) scale=%s(%s) "
		        "view_gain=%.2f(%s) y_gain=%.2f(%s) z_gain=%.2f(%s) conv_gain=%.2f(%s) video_model=%s(%s) "
		        "depth_gain=%.2f(%s) dilate=%d(%s) [env > HKLM\\SOFTWARE\\DisplayXR\\Leia\\Lift > default; "
		        "per-convert knobs re-read per stream]",
		        backend_choice_str(k0.backend), knob_src_str(k0.src_backend),
		        (unsigned)NEURD_GET_VERSION_MAJOR(interactive_min), (unsigned)NEURD_GET_VERSION_MINOR(interactive_min),
		        (unsigned)NEURD_GET_VERSION_PATCH(interactive_min), knob_src_str(k0.src_interactive_min),
		        (unsigned)NEURD_GET_VERSION_MAJOR(k0.min_version), (unsigned)NEURD_GET_VERSION_MINOR(k0.min_version),
		        (unsigned)NEURD_GET_VERSION_PATCH(k0.min_version), knob_src_str(k0.src_min_version),
		        k0.scale_forced ? scale_str(k0.autoscaling) : "per-stream", knob_src_str(k0.src_scale),
		        (double)k0.view_gain, knob_src_str(k0.src_view_gain), (double)k0.y_gain, knob_src_str(k0.src_y_gain),
		        (double)k0.z_gain, knob_src_str(k0.src_z_gain), (double)k0.conv_gain, knob_src_str(k0.src_conv_gain),
		        k0.video_model == NEURD_MODEL_VIDEO_METRIC_QUALITY ? "metric" : "fast",
		        knob_src_str(k0.src_video_model), (double)k0.depth_gain, knob_src_str(k0.src_depth_gain), (int)k0.dilate,
		        knob_src_str(k0.src_dilate));
		if (k0.interactive_min != 0) {
			U_LOG_W("Leia lift: DXR_LEIA_LIFT_INTERACTIVE_MIN=%u.%u.%u (%s) — assuming interactive convert on NeurD "
			        "%u.%u.%u (only for the internal-interactive dev package; a stock 0.4.4 will crash here)",
			        (unsigned)NEURD_GET_VERSION_MAJOR(interactive_min),
			        (unsigned)NEURD_GET_VERSION_MINOR(interactive_min),
			        (unsigned)NEURD_GET_VERSION_PATCH(interactive_min), knob_src_str(k0.src_interactive_min),
			        (unsigned)NEURD_GET_VERSION_MAJOR(nd->version), (unsigned)NEURD_GET_VERSION_MINOR(nd->version),
			        (unsigned)NEURD_GET_VERSION_PATCH(nd->version));
		}
		g.interactive_unavailable = !(nd->version >= interactive_min && nd->convert_stream_dx_interactive != nullptr);
		g.interactive_direct_slot = !g.interactive_unavailable.load() &&
		                            nd->version < NEURD_convert_stream_dx_interactive_INTRODUCED_IN;
		g.props_valid = false;
#ifdef DXR_LEIA_NEURD_HAS_STREAM_PROPS
		g.stream_props = LEIA_NEURD_HAS(nd, set_stream_prop_1f) && LEIA_NEURD_HAS(nd, set_stream_prop_1i) &&
		                 LEIA_NEURD_HAS(nd, get_stream_prop_1f);
#endif
#ifdef DXR_LEIA_NEURD_HAS_CONVERT_EX
		// One call returns the views and (want_depth) the float depth of
		// the same inference; NeurD implements the depth on DirectML only
		// (TensorRT / OpenVINO return UNAVAILABLE_OUTDATED_RUNTIME, views
		// still delivered).
		g.offaxis = LEIA_NEURD_HAS(nd, convert_stream_dx_ex);
		g.float_depth = g.offaxis && be == NEURD_BACKEND_DIRECTML;
#endif
		next = setup_nd_device_locked() ? (uint32_t)G_READY : (uint32_t)G_FAILED;
		if (next == G_FAILED) {
			note_failure(LEIA_LIFT_MODULE_LOAD_FAILED, "NeurD's D3D11 device could not be set up");
		}
		if (next == G_READY) {
			U_LOG_W(
			    "Leia lift: NeurD READY — backend %s, interactive viewpoints %s, per-stream props %s, "
			    "float depth %s, off-axis camera %s, NeurD auto-convergence %s",
			    g.backend_name, g.interactive_unavailable ? "UNAVAILABLE (NeurD < 0.4.5)" : "available",
			    g.stream_props ? "yes" : "no (NeurD < 0.4.9: global props)",
			    g.float_depth ? (k0.video_model == NEURD_MODEL_VIDEO_METRIC_QUALITY ? "METRIC" : "relative")
			                  : "no (NeurD < 0.4.9 or not DirectML)",
			    g.offaxis ? (k0.offaxis ? "available" : "available, OFF (OffAxis=0)")
			              : "no (NeurD < 0.4.9)",
			    autoconv_rule_str(nd->version));
		}
	}
	g.state.store(next);
	g.worker_running.store(false);
}

/*!
 * Decide whether a recheckable FAILED should be retried: NeurD.dll now resolves to
 * a different file, or the same file's size/mtime changed. Logs the transition.
 * Returns false (and stays FAILED, silently) when nothing changed.
 */
bool
failed_file_changed(const char *path, bool found)
{
	std::lock_guard<std::mutex> lock(g.probe_mtx);
	if (!g.fail_recheckable) {
		return false;
	}
	if (!found) {
		return false; // gone entirely: stays FAILED until a NeurD.dll reappears (then differs)
	}
	uint64_t size = 0, mtime = 0;
	const bool stamped = file_stamp(path, &size, &mtime);
	const bool same_path = _stricmp(path, g.fail_path) == 0;
	if (same_path && stamped && size == g.fail_size && mtime == g.fail_mtime) {
		return false;
	}
	U_LOG_W("Leia lift: NeurD.dll changed since it was refused (%s%s) — retrying", same_path ? "" : "now ",
	        same_path ? "size/mtime differ" : path);
	return true;
}

/*!
 * Advance the process state machine without blocking: probe presence on first
 * touch, re-probe while ABSENT / file-rooted FAILED (rate-limited to kReprobeMs
 * unless @p force_reprobe), and (re)start the activation worker when due.
 * WARN once per state transition, never per call.
 */
void
kick(const struct knobs &k, bool force_reprobe, bool inline_run = false)
{
	if (g_manual && !inline_run) {
		return; // provider hosting: only leia_lift_neurd_activate() advances the state
	}
	uint32_t s = g.state.load();
	char path[MAX_PATH] = {};
	const char *where = "?";
	if (s == G_UNPROBED || s == G_ABSENT || s == G_FAILED) {
		if (s != G_UNPROBED) {
			if (s == G_FAILED) {
				std::lock_guard<std::mutex> lock(g.probe_mtx);
				if (!g.fail_recheckable) {
					return; // licence / device / init failure: permanent for the process
				}
			}
			const uint64_t now = now_ms();
			if (!force_reprobe && now < g.next_reprobe_ms.load()) {
				return;
			}
			g.next_reprobe_ms.store(now + kReprobeMs);
		}
		// Racing callers are fine: the probe is idempotent and only one wins the
		// worker_running exchange below.
		const bool found = neurd_resolve(path, sizeof(path), &where);
		if (s == G_FAILED) {
			if (!failed_file_changed(path, found)) {
				return;
			}
		} else if (!found) {
			uint32_t expect = G_UNPROBED;
			if (s == G_UNPROBED && g.state.compare_exchange_strong(expect, G_ABSENT)) {
				g.next_reprobe_ms.store(now_ms() + kReprobeMs);
				U_LOG_W("Leia lift: NeurD.dll not found (PATH / NEURD_PATH / HKLM\\SOFTWARE\\LeiaInc\\NeurD) — "
				        "2D->3D lift unavailable; plug-in otherwise unaffected. Re-checked every %llus and on "
				        "each lift stream request",
				        (unsigned long long)(kReprobeMs / 1000));
			}
			return;
		} else if (s == G_ABSENT) {
			U_LOG_W("Leia lift: NeurD.dll appeared at %s (%s) — loading", path, where);
		}
	} else if (s == G_RETRY_WAIT) {
		if (!inline_run && now_ms() < g.next_retry_ms.load()) {
			return; // (inline: the caller owns the retry policy)
		}
	} else {
		return; // LOADING / READY: nothing to do.
	}

	bool expect_idle = false;
	if (!g.worker_running.compare_exchange_strong(expect_idle, true)) {
		return;
	}
	if (g.state.load() != s) {
		g.worker_running.store(false); // another caller moved the state first
		return;
	}
	if (path[0] != '\0') {
		std::lock_guard<std::mutex> lock(g.probe_mtx);
		snprintf(g.cand_path, sizeof(g.cand_path), "%s", path);
		g.cand_where = where;
	}
	if (!g.k0_set.load()) {
		// First activation in the process: its knobs decide (NeurD's forced
		// backend is sticky). Kept across re-probes after ABSENT / FAILED.
		g.requested_backend = k.backend;
		g.default_autoscaling = k.autoscaling;
		g.k0 = k;
		g.k0_set.store(true);
	}
	g.state.store(G_LOADING);
	if (inline_run) {
		activation_worker(); // provider hosting: on the caller's (runtime-owned) thread
		return;
	}
	try {
		std::thread(activation_worker).detach();
	} catch (...) {
		U_LOG_W("Leia lift: could not start the NeurD activation thread");
		g.state.store(s);
		g.worker_running.store(false);
	}
}

uint32_t
public_state(uint32_t s)
{
	switch (s) {
	case G_READY: return LEIA_LIFT_STATE_READY;
	case G_UNPROBED:
	case G_LOADING:
	case G_RETRY_WAIT: return LEIA_LIFT_STATE_ACTIVATING;
	default: return LEIA_LIFT_STATE_UNAVAILABLE;
	}
}

/*
 *
 * Per-stream bridge.
 *
 */

struct lift_stream
{
	uint64_t id;
	uint32_t mode;
	uint32_t content_hint;
	float input_scale;
	//! Knob snapshot taken at stream create (env > HKLM > default, re-read
	//! then). The per-convert knobs — ViewGain, YGain, ZGain, ConvGain,
	//! DepthGain, Dilate, Scale — come from here, so a registry edit applies to
	//! the next stream without a service restart. Process-level knobs (enable,
	//! backend, versions, video model) stay with the DP / first activation.
	struct knobs k;
	//! Last logged viewpoint contract (policy bit | axis_mode << 1); ~0 = none yet.
	uint32_t vp_logged;
	struct NeurD_stream *ns; //!< Created lazily on first convert (NeurD must be READY).

	ID3D11Device *dev; //!< Caller's device (AddRef'd) the bridges are opened on.
	ID3D11Query *our_done;

	// Input bridge.
	uint32_t in_w, in_h;
	DXGI_FORMAT in_family; //!< R8G8B8A8_TYPELESS or B8G8R8A8_TYPELESS.
	ID3D11Texture2D *in_nd;
	ID3D11Texture2D *in_ours;
	ID3D11ShaderResourceView *in_srv;
	ID3D11Buffer *in_buf;
	ID3D11UnorderedAccessView *in_uav;

	// Output bridge.
	uint32_t out_w, out_h;
	DXGI_FORMAT out_fmt; //!< R8G8B8A8_UNORM, or R8_UNORM for DEPTH
	ID3D11Texture2D *out_nd;
	ID3D11Texture2D *out_ours;
	ID3D11UnorderedAccessView *out_uav;
	ID3D11Resource *out_src_key; //!< NeurD output resource the raw UAV below was made for.
	ID3D11UnorderedAccessView *out_src_uav;

	// ---- NeurD >= 0.4.9 (media_sdk #559 / #560).
	bool aux_depth; //!< The runtime asked for the depth of each conversion
	                //!< (LEIA_LIFT_AUX_DEPTH).
	bool retain;    //!< Convert with NeurD_convert_stream_dx_ex want_depth (aux
	                //!< depth, or the metric off-axis scale).
	//! Per-stream NeurD props (NeurD_set_stream_prop_*): last values
	//! applied to ns; sp_valid false = re-apply all. Used instead of the
	//! global props when g.stream_props, so streams stay independent.
	bool sp_valid;
	int32_t sp_inpaint, sp_autoconv, sp_dilate;
	float sp_gain, sp_conv;
	bool sp_conv_set; //!< CONVERGENCE overridden on ns (so its
	                  //!< auto-convergence result stays its own).
	bool sp_off;      //!< A per-stream setter failed: this stream uses the
	                  //!< global props from then on.
	//! h at zero disparity of the module's own auto-convergence after the
	//! last convert (leia_lift_nd_legacy_zero_h of NeurD's effective
	//! convergence); <= 0 = unknown.
	float auto_zero_h;
	//! Metric model scale from the last depth info (raw = S / depth_m); 0 =
	//! unknown / relative.
	float metric_scale;
	//! Last logged camera path (0 legacy, 1 off-axis) | policy bits; ~0 =
	//! none yet.
	uint32_t cam_logged;
	//! Last logged convergence source: 0 NeurD's own auto-convergence, 1
	//! caller-set (the runtime's auto-convergence policy, or the app); -1 =
	//! none yet.
	int32_t conv_src_logged;
	//! Convergence-source changes seen on this stream (the first few WARN, then INFO).
	uint32_t conv_src_changes;
	//! Last logged viewpoint source (0 default pattern, 1 tracked, 2 explicit); -1 = none yet.
	int32_t vp_src_logged;

	// Depth bridge (R32_FLOAT, NeurD's device -> caller's).
	uint32_t depth_w, depth_h;
	ID3D11Texture2D *depth_nd;
	ID3D11Texture2D *depth_ours;
	bool depth_valid; //!< depth_out describes the LAST convert's depth.
	struct leia_lift_neurd_depth depth_out;
};

void
release_in_bridge(lift_stream *s)
{
	safe_release(s->in_uav);
	safe_release(s->in_buf);
	safe_release(s->in_srv);
	safe_release(s->in_ours);
	safe_release(s->in_nd);
	s->in_w = s->in_h = 0;
}

void
release_depth_bridge(lift_stream *s)
{
	safe_release(s->depth_ours);
	safe_release(s->depth_nd);
	s->depth_w = s->depth_h = 0;
	s->depth_valid = false;
}

void
release_out_bridge(lift_stream *s)
{
	safe_release(s->out_src_uav);
	s->out_src_key = nullptr; // not owned
	safe_release(s->out_uav);
	safe_release(s->out_ours);
	safe_release(s->out_nd);
	s->out_w = s->out_h = 0;
	s->out_fmt = DXGI_FORMAT_UNKNOWN;
}

//! Called with g.mtx held.
void
release_stream_locked(lift_stream *s)
{
	release_in_bridge(s);
	release_out_bridge(s);
	release_depth_bridge(s);
	safe_release(s->our_done);
	safe_release(s->dev);
	if (s->ns != nullptr && g.state.load() == G_READY && LEIA_NEURD_HAS(g.nd, destroy_stream)) {
		NeurD_destroy_stream(g.nd, s->ns);
	}
	s->ns = nullptr;
}

/*!
 * Shared texture on NeurD's device, opened on the caller's device. Legacy
 * (non-NT) handle — the one NeurD itself and LeiaMeet rely on; not owned, no
 * CloseHandle.
 */
bool
make_shared_tex(ID3D11Device *ours, uint32_t w, uint32_t h, DXGI_FORMAT fmt, UINT bind, ID3D11Texture2D **out_nd,
                ID3D11Texture2D **out_ours)
{
	D3D11_TEXTURE2D_DESC td = {};
	td.Width = w;
	td.Height = h;
	td.MipLevels = 1;
	td.ArraySize = 1;
	td.Format = fmt;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = bind;
	td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
	if (FAILED(g.nd_dev->CreateTexture2D(&td, nullptr, out_nd))) {
		return false;
	}
	IDXGIResource *dr = nullptr;
	HANDLE hshared = nullptr;
	bool ok = SUCCEEDED((*out_nd)->QueryInterface(__uuidof(IDXGIResource), (void **)&dr)) && dr != nullptr &&
	          SUCCEEDED(dr->GetSharedHandle(&hshared)) && hshared != nullptr &&
	          SUCCEEDED(ours->OpenSharedResource(hshared, __uuidof(ID3D11Texture2D), (void **)out_ours));
	safe_release(dr);
	if (!ok) {
		safe_release(*out_nd);
		return false;
	}
	return true;
}

bool
ensure_in_bridge(lift_stream *s, uint32_t w, uint32_t h, DXGI_FORMAT family)
{
	if (s->in_nd != nullptr && s->in_w == w && s->in_h == h && s->in_family == family) {
		return true;
	}
	release_in_bridge(s);
	if (!make_shared_tex(s->dev, w, h, family, D3D11_BIND_SHADER_RESOURCE, &s->in_nd, &s->in_ours)) {
		LIFT_WARN_ONCE("Leia lift: input bridge texture %ux%u create/open failed", w, h);
		return false;
	}
	D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
	sd.Format = (family == DXGI_FORMAT_B8G8R8A8_TYPELESS) ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
	sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	sd.Texture2D.MipLevels = 1;

	// Raw input buffer NeurD accepts: flat RGBA8, stride w*4, SHARED.
	D3D11_BUFFER_DESC bd = {};
	bd.ByteWidth = w * h * 4;
	bd.Usage = D3D11_USAGE_DEFAULT;
	bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
	bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_SHARED;
	D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
	ud.Format = DXGI_FORMAT_R32_TYPELESS;
	ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	ud.Buffer.NumElements = w * h;
	ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;

	if (FAILED(g.nd_dev->CreateShaderResourceView(s->in_nd, &sd, &s->in_srv)) ||
	    FAILED(g.nd_dev->CreateBuffer(&bd, nullptr, &s->in_buf)) ||
	    FAILED(g.nd_dev->CreateUnorderedAccessView(s->in_buf, &ud, &s->in_uav))) {
		LIFT_WARN_ONCE("Leia lift: input bridge views/buffer %ux%u failed", w, h);
		release_in_bridge(s);
		return false;
	}
	s->in_w = w;
	s->in_h = h;
	s->in_family = family;
	return true;
}

bool
ensure_out_bridge(lift_stream *s, uint32_t w, uint32_t h, DXGI_FORMAT fmt)
{
	if (s->out_nd != nullptr && s->out_w == w && s->out_h == h && s->out_fmt == fmt) {
		return true;
	}
	release_out_bridge(s);
	if (w > kMaxTexDim || h > kMaxTexDim) {
		LIFT_WARN_ONCE("Leia lift: output %ux%u exceeds the D3D11 texture limit (%u) — lower view_count or "
		               "DXR_LEIA_LIFT_SCALE",
		               w, h, kMaxTexDim);
		return false;
	}
	if (!make_shared_tex(s->dev, w, h, fmt,
	                     D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &s->out_nd, &s->out_ours) ||
	    FAILED(g.nd_dev->CreateUnorderedAccessView(s->out_nd, nullptr, &s->out_uav))) {
		LIFT_WARN_ONCE("Leia lift: output bridge texture %ux%u failed", w, h);
		release_out_bridge(s);
		return false;
	}
	s->out_w = w;
	s->out_h = h;
	s->out_fmt = fmt;
	return true;
}

//! Spin until @p q (an EVENT query already End()ed on @p ctx) signals.
bool
drain(ID3D11DeviceContext *ctx, ID3D11Query *q, const char *who)
{
	ctx->End(q);
	ctx->Flush();
	const uint64_t t0 = now_ms();
	HRESULT hr;
	while ((hr = ctx->GetData(q, nullptr, 0, 0)) == S_FALSE) {
		if (now_ms() - t0 > kDrainTimeoutMs) {
			U_LOG_W("Leia lift: %s queue drain timed out (%llu ms) — device hung/lost?", who,
			        (unsigned long long)kDrainTimeoutMs);
			return false;
		}
		std::this_thread::yield();
	}
	if (hr != S_OK) {
		U_LOG_W("Leia lift: %s queue drain failed 0x%08x — device lost?", who, (unsigned)hr);
		return false;
	}
	return true;
}

/*!
 * Dev aid: DXR_LEIA_LIFT_STAGE_LOG=<n> in the host's environment logs the
 * per-stage EMA of leia_lift_neurd_convert every @p n converts — the breakdown
 * behind est_latency_ms, which is the only in-situ number otherwise. Unset, 0
 * or unparsable = off (not even the timestamps are kept). Read once.
 *
 * The provider is hosted, so this is the host process's environment: set it
 * machine-wide and restart the DisplayXR service, the way DXR_LEIA_CONV_LOG
 * works. It is deliberately NOT a knob — knob_lookup ignores env under hosting.
 */
uint64_t
stage_log_every()
{
	static const uint64_t n = []() -> uint64_t {
		const char *e = std::getenv("DXR_LEIA_LIFT_STAGE_LOG");
		if (e == nullptr || *e == '\0') {
			return 0;
		}
		char *end = nullptr;
		const unsigned long long v = std::strtoull(e, &end, 10);
		return (end != e && v > 0 && v <= 100000ull) ? (uint64_t)v : 0;
	}();
	return n;
}

bool
set_cb(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
	D3D11_MAPPED_SUBRESOURCE m = {};
	if (FAILED(g.nd_ctx->Map(g.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
		return false;
	}
	uint32_t *p = static_cast<uint32_t *>(m.pData);
	p[0] = a;
	p[1] = b;
	p[2] = c;
	p[3] = d;
	g.nd_ctx->Unmap(g.cb, 0);
	return true;
}

void
unbind_cs()
{
	ID3D11UnorderedAccessView *nu[2] = {nullptr, nullptr};
	ID3D11ShaderResourceView *ns = nullptr;
	g.nd_ctx->CSSetUnorderedAccessViews(0, 2, nu, nullptr);
	g.nd_ctx->CSSetShaderResources(0, 1, &ns);
	g.nd_ctx->CSSetShader(nullptr, nullptr, 0);
}

inline UINT
groups16(uint32_t n)
{
	return (n + 15) / 16;
}

//! Copy/unpack NeurD's output into the stream's output bridge (NeurD device).
bool
stage_output(lift_stream *s, const struct NeurD_image &out)
{
	auto *res = static_cast<ID3D11Resource *>(out.data);
	if (res == nullptr || out.width <= 0 || out.height <= 0) {
		return false;
	}
	const uint32_t w = (uint32_t)out.width;
	const uint32_t h = (uint32_t)out.height;

	ID3D11Texture2D *tex = nullptr;
	if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void **)&tex)) && tex != nullptr) {
		// NOTE: DEPTH on this path is NOT polarity-flipped (still NeurD's
		// near = high) — only kUnpackR8Cs flips. Only NeurD 0.3.x's CUDA DX
		// path returns a texture.
		// A texture result is copied as-is (RGBA8 even for DEPTH; out_format
		// says so). NeurD's stream path returns buffers; this is defensive.
		if (!ensure_out_bridge(s, w, h, DXGI_FORMAT_R8G8B8A8_UNORM)) {
			tex->Release();
			return false;
		}
		// Region copy: NeurD's internal texture may exceed the reported size.
		D3D11_BOX box = {0, 0, 0, w, h, 1};
		g.nd_ctx->CopySubresourceRegion(s->out_nd, 0, 0, 0, 0, tex, 0, &box);
		tex->Release();
		return true;
	}

	ID3D11Buffer *buf = nullptr;
	if (FAILED(res->QueryInterface(__uuidof(ID3D11Buffer), (void **)&buf)) || buf == nullptr) {
		LIFT_WARN_ONCE("Leia lift: NeurD output is neither a texture nor a buffer");
		return false;
	}
	const bool depth = (s->mode == LEIA_LIFT_MODE_DEPTH);
	if (!ensure_out_bridge(s, w, h, depth ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM)) {
		buf->Release();
		return false;
	}
	D3D11_BUFFER_DESC bd = {};
	buf->GetDesc(&bd);
	uint32_t stride = (out.stride >= (int32_t)(w * 4)) ? (uint32_t)out.stride : w * 4;
	if ((uint64_t)stride * h > bd.ByteWidth) {
		buf->Release();
		LIFT_WARN_ONCE("Leia lift: NeurD output buffer too small (%u < %llu bytes)", bd.ByteWidth,
		               (unsigned long long)stride * h);
		return false;
	}
	if (s->out_src_key != res || s->out_src_uav == nullptr) {
		safe_release(s->out_src_uav);
		D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
		ud.Format = DXGI_FORMAT_R32_TYPELESS;
		ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		ud.Buffer.NumElements = bd.ByteWidth / 4;
		ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
		if (FAILED(g.nd_dev->CreateUnorderedAccessView(buf, &ud, &s->out_src_uav))) {
			buf->Release();
			LIFT_WARN_ONCE("Leia lift: raw UAV over NeurD's output buffer failed");
			return false;
		}
		s->out_src_key = res;
	}
	buf->Release();

	if (!set_cb(w, h, stride, 0)) {
		return false;
	}
	ID3D11UnorderedAccessView *uavs[2] = {s->out_src_uav, s->out_uav};
	g.nd_ctx->CSSetShader(depth ? g.cs_unpack_r8 : g.cs_unpack, nullptr, 0);
	g.nd_ctx->CSSetConstantBuffers(0, 1, &g.cb);
	g.nd_ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
	g.nd_ctx->Dispatch(groups16(w), groups16(h), 1);
	unbind_cs();
	return true;
}

//! Apply one global NeurD property only if it changed. Called with g.mtx held.
bool
prop_i(enum NeurD_prop p, int32_t v, int32_t &cache)
{
	if (g.props_valid && cache == v) {
		return true;
	}
	enum NeurD_status st = NeurD_set_prop_1i(g.nd, p, v);
	if (st != NEURD_SUCCESS) {
		U_LOG_W("Leia lift: NeurD_set_prop_1i(%d, %d) -> %s", (int)p, (int)v, status_str(st));
		cache = -1;
		return false;
	}
	cache = v;
	return true;
}

bool
prop_f(enum NeurD_prop p, float v, float &cache)
{
	if (g.props_valid && cache == v) {
		return true;
	}
	enum NeurD_status st = NeurD_set_prop_1f(g.nd, p, v);
	if (st != NEURD_SUCCESS) {
		U_LOG_W("Leia lift: NeurD_set_prop_1f(%d, %f) -> %s", (int)p, (double)v, status_str(st));
		cache = -1.0f;
		return false;
	}
	cache = v;
	return true;
}

#ifdef DXR_LEIA_NEURD_HAS_STREAM_PROPS
//! Per-stream counterparts of prop_i / prop_f (NeurD >= 0.4.9). Called with
//! g.mtx held.
bool
sprop_i(lift_stream *s, enum NeurD_prop p, int32_t v, int32_t &cache)
{
	if (s->sp_valid && cache == v) {
		return true;
	}
	enum NeurD_status st = NeurD_set_stream_prop_1i(g.nd, s->ns, p, v);
	if (st != NEURD_SUCCESS) {
		U_LOG_W("Leia lift: stream %llu NeurD_set_stream_prop_1i(%d, %d) -> %s", (unsigned long long)s->id,
		        (int)p, (int)v, status_str(st));
		cache = -1;
		return false;
	}
	cache = v;
	return true;
}

bool
sprop_f(lift_stream *s, enum NeurD_prop p, float v, float &cache)
{
	if (s->sp_valid && cache == v) {
		return true;
	}
	enum NeurD_status st = NeurD_set_stream_prop_1f(g.nd, s->ns, p, v);
	if (st != NEURD_SUCCESS) {
		U_LOG_W("Leia lift: stream %llu NeurD_set_stream_prop_1f(%d, %f) -> %s", (unsigned long long)s->id,
		        (int)p, (double)v, status_str(st));
		cache = -1.0f;
		return false;
	}
	cache = v;
	return true;
}
#endif // DXR_LEIA_NEURD_HAS_STREAM_PROPS

#ifdef DXR_LEIA_NEURD_HAS_CONVERT_EX
//! R32F bridge texture for the stream's depth (NeurD device -> caller's).
//! Called with g.mtx held.
bool
ensure_depth_bridge(lift_stream *s, uint32_t w, uint32_t h)
{
	if (s->depth_nd != nullptr && s->depth_w == w && s->depth_h == h) {
		return true;
	}
	release_depth_bridge(s);
	if (w == 0 || h == 0 || w > kMaxTexDim || h > kMaxTexDim ||
	    !make_shared_tex(s->dev, w, h, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, &s->depth_nd,
	                     &s->depth_ours)) {
		LIFT_WARN_ONCE("Leia lift: depth bridge texture %ux%u (R32_FLOAT) create/open failed — no aux depth", w,
		               h);
		release_depth_bridge(s);
		return false;
	}
	s->depth_w = w;
	s->depth_h = h;
	return true;
}

/*!
 * After a successful want_depth convert: read NeurD's depth info (scale + its
 * auto-convergence) and, when the runtime asked for aux depth, stage the R32F
 * map @p tex_v (returned by the SAME NeurD_convert_stream_dx_ex call as the
 * views) into the depth bridge on NeurD's context (drained with the output by
 * the caller). @p zero_h_offaxis = h at zero disparity of an off-axis convert
 * (its screen fixed it), or < 0 for the legacy renderer (derived from the
 * convergence NeurD reports it used). @p oa = that off-axis convert's screen,
 * NULL for the legacy renderer (no relief mapping then). @p auto_conv = this
 * convert ran NeurD's own auto-convergence (caller AUTO); otherwise its value
 * is not read back. Called with g.mtx held.
 */
void
capture_depth_locked(lift_stream *s,
                     bool auto_conv,
                     uint32_t w,
                     uint32_t h,
                     float zero_h_offaxis,
                     const struct NeurD_screen_desc *oa,
                     void *tex_v,
                     const struct NeurD_depth_info &info)
{
	s->metric_scale = (info.units == NEURD_DEPTH_UNITS_METRIC_METERS) ? info.inverse_depth_scale : 0.0f;
	// NeurD's own auto-convergence is only an anchor when it ran: with a
	// caller-set convergence (the runtime's policy) it is off, and a stale
	// value must not survive into a later AUTO convert.
	s->auto_zero_h = auto_conv ? leia_lift_nd_legacy_zero_h(info.convergence) : 0.0f;
	if (!s->aux_depth) {
		return; // retained only for the metric off-axis scale
	}

	struct leia_lift_nd_depth_info in = {};
	in.units = (info.units == NEURD_DEPTH_UNITS_METRIC_METERS) ? LEIA_LIFT_DEPTH_UNITS_METRIC
	                                                           : LEIA_LIFT_DEPTH_UNITS_RELATIVE;
	in.width = info.width;
	in.height = info.height;
	in.source_width = info.source_width;
	in.source_height = info.source_height;
	in.focal_px_x = info.focal_px_x;
	in.focal_px_y = info.focal_px_y;
	in.principal_px_x = info.principal_px_x;
	in.principal_px_y = info.principal_px_y;
	in.near_m = info.near_m;
	in.far_m = info.far_m;
	in.inverse_depth_scale = info.inverse_depth_scale;
	const float zero_h = zero_h_offaxis >= 0.0f ? zero_h_offaxis : leia_lift_nd_legacy_zero_h(info.convergence);
	struct leia_lift_depth_meta m = {};
	leia_lift_depth_meta_from_info(&in, zero_h, &m);

	auto *src = static_cast<ID3D11Texture2D *>(tex_v);
	D3D11_TEXTURE2D_DESC td = {};
	src->GetDesc(&td);
	if (td.Format != DXGI_FORMAT_R32_FLOAT) {
		LIFT_WARN_ONCE("Leia lift: NeurD depth texture is DXGI format %u, expected R32_FLOAT — no aux depth",
		               (unsigned)td.Format);
		return;
	}
	const uint32_t dw = (info.width > 0 && (uint32_t)info.width <= td.Width) ? (uint32_t)info.width : td.Width;
	const uint32_t dh = (info.height > 0 && (uint32_t)info.height <= td.Height) ? (uint32_t)info.height : td.Height;
	if (!ensure_depth_bridge(s, dw, dh)) {
		return;
	}
	D3D11_BOX box = {0, 0, 0, dw, dh, 1};
	g.nd_ctx->CopySubresourceRegion(s->depth_nd, 0, 0, 0, 0, src, 0, &box);

	struct leia_lift_neurd_depth &o = s->depth_out;
	o = {};
	o.resource = static_cast<ID3D11Resource *>(s->depth_ours);
	o.format = (uint32_t)DXGI_FORMAT_R32_FLOAT;
	o.width = dw;
	o.height = dh;
	o.units = m.units;
	o.encoding = m.encoding;
	o.value_scale = m.value_scale;
	o.value_offset = m.value_offset;
	o.source_width = w;
	o.source_height = h;
	o.focal_x_px = m.focal_x_px;
	o.focal_y_px = m.focal_y_px;
	o.principal_x_px = m.principal_x_px;
	o.principal_y_px = m.principal_y_px;
	o.near_depth = m.near_depth;
	o.far_depth = m.far_depth;
	o.convergence_depth = m.convergence_depth;
	o.same_inference = 1; // _ex: the depth the views of THIS convert were synthesised from
	o.vendor_frame_id = info.frame_id;
	// ADR-046 Amendment 1: where the views put each texel — the off-axis
	// renderer's screen, exactly; the legacy renderer has no display mapping.
	if (oa != nullptr && leia_lift_oa_relief(m.units, info.inverse_depth_scale, oa->convergence_depth_m,
	                                         oa->depth_scale_m, &o.relief_scale, &o.relief_offset)) {
		o.relief_valid = 1;
	}
	s->depth_valid = true; // published once the caller's drain succeeds (cleared
	                       // again on failure)
}
#endif // DXR_LEIA_NEURD_HAS_CONVERT_EX

//! One WARN per camera-path change of a stream (lifecycle, never per frame).
void
log_camera(const lift_stream *s,
           const struct leia_lift_neurd_params &dp,
           bool use_oa,
           bool runtime_vp,
           const struct leia_lift_oa_screen &sc)
{
	if (use_oa) {
		const bool rig = dp.has_app_rig && (dp.viewpoint_source == LEIA_LIFT_VIEWPOINTS_DISPLAY_RIG ||
		                                    dp.viewpoint_source == LEIA_LIFT_VIEWPOINTS_CAMERA_RIG);
		U_LOG_W(
		    "Leia lift: stream %llu camera = OFF-AXIS (screen %.0fx%.0f mm, relief %.0f mm %s, screen %.0f mm "
		    "behind the nearest relief plane, nominal eye %.0f mm; viewpoints %s%s)",
		    (unsigned long long)s->id, (double)(sc.screen_width_m * 1000.0f),
		    (double)(sc.screen_height_m * 1000.0f), (double)(sc.depth_scale_m * 1000.0f),
		    s->metric_scale > 0.0f ? "metric (MetricReliefMaxM cap)" : "relative (ReliefDepthM)",
		    (double)(sc.convergence_depth_m * 1000.0f), (double)(sc.nominal_eye_z_m * 1000.0f),
		    rig ? "= the app's rig, as given" : "tracked/explicit x ViewGain/YGain",
		    runtime_vp ? "" : " — none passed: default pair at the nominal distance");
		return;
	}
	U_LOG_W("Leia lift: stream %llu camera = LEGACY dimensionless (%s)", (unsigned long long)s->id,
	        !s->k.offaxis ? "OffAxis=0"
	        : !g.offaxis  ? "NeurD has no off-axis convert (< 0.4.9)"
	                      : "the runtime passed no rect-relative viewpoint policy / rect size");
}

int32_t
autoscale_for(const lift_stream *s, const struct knobs &k, uint32_t in_h)
{
	// An explicit DXR_LEIA_LIFT_SCALE is a developer override and wins; else
	// the stream's input_scale (1 = native) picks the bucket; else the default.
	if (k.scale_forced || !(s->input_scale > 0.0f) || s->input_scale > 1.0f) {
		return k.autoscaling;
	}
	// Smallest NeurD bucket that still covers the requested inference height.
	float target = s->input_scale * (float)in_h;
	if (target <= 720.0f) {
		return NEURD_INPUT_AUTOSCALING_720P;
	}
	if (target <= 1080.0f) {
		return NEURD_INPUT_AUTOSCALING_1080P;
	}
	if (target <= 1440.0f) {
		return NEURD_INPUT_AUTOSCALING_1440P;
	}
	return NEURD_INPUT_AUTOSCALING_NONE;
}

} // namespace

/*
 *
 * Per-DP handle.
 *
 */

struct leia_lift_neurd
{
	struct knobs k;
	bool acquired; //!< Holds a ref on the process instance.
	std::vector<lift_stream *> streams;
};

extern "C" void
leia_lift_neurd_map_viewpoint(const float in_m[3], float gain, float out_n[3])
{
	// The legacy contract (leia_lift_vp_map with no policy): x only, 63 mm, ±3.
	const struct leia_lift_vp_gains gains = {gain, kDefaultYGain, kDefaultZGain};
	leia_lift_vp_map(nullptr, &gains, in_m, out_n);
}

extern "C" struct leia_lift_neurd *
leia_lift_neurd_create(void)
{
	auto *l = new (std::nothrow) leia_lift_neurd();
	if (l == nullptr) {
		return nullptr;
	}
	l->k = read_knobs();
	l->acquired = false;
	if (!l->k.enabled) {
		LIFT_WARN_ONCE("Leia lift: disabled by DXR_LEIA_LIFT=0");
	}
	return l;
}

extern "C" void
leia_lift_neurd_destroy(struct leia_lift_neurd **plift)
{
	if (plift == nullptr || *plift == nullptr) {
		return;
	}
	struct leia_lift_neurd *l = *plift;
	*plift = nullptr;
	{
		std::lock_guard<std::mutex> lock(g.mtx);
		for (lift_stream *s : l->streams) {
			release_stream_locked(s);
			delete s;
			g.streams_live.fetch_sub(1);
		}
		l->streams.clear();
		if (l->acquired) {
			l->acquired = false;
			if (--g.refcount == 0 && g.state.load() == G_READY && LEIA_NEURD_HAS(g.nd, shrink_memory_pool)) {
				// Last user gone: give NeurD's pools back but stay initialised
				// (re-init = licence + model load; DPs are recreated on focus change).
				NeurD_shrink_memory_pool(g.nd);
				g.props_valid = false;
			}
		}
	}
	delete l;
}

//! NeurD's installed version string (HKLM\SOFTWARE\LeiaInc\NeurD "Version",
//! written by its installer, e.g. "0.4.9-v0.4.9-QA+190.20bf39e"); "" if none.
static void
neurd_registry_version(char *buf, size_t size)
{
	buf[0] = '\0';
	DWORD cb = (DWORD)size;
	if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\LeiaInc\\NeurD", "Version", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY,
	                 nullptr, buf, &cb) != ERROR_SUCCESS) {
		buf[0] = '\0';
	}
}

//! Which NeurD, and why it is (not) usable, from the activation state.
static void
fill_module_info(uint32_t s, struct leia_lift_neurd_caps *out)
{
	neurd_registry_version(out->module_version, sizeof(out->module_version));
	std::lock_guard<std::mutex> lock(g.info_mtx);
	switch (s) {
	case G_READY:
		out->module_status = LEIA_LIFT_MODULE_READY;
		if (out->module_version[0] == '\0' && g.nd != nullptr) {
			snprintf(out->module_version, sizeof(out->module_version), "%u.%u.%u",
			         NEURD_GET_VERSION_MAJOR(g.nd->version), NEURD_GET_VERSION_MINOR(g.nd->version),
			         NEURD_GET_VERSION_PATCH(g.nd->version));
		}
		snprintf(out->module_detail, sizeof(out->module_detail), "%s", g.licence[0] != '\0' ? g.licence : "loaded");
		break;
	case G_UNPROBED:
	case G_LOADING:
		out->module_status = LEIA_LIFT_MODULE_ACTIVATING;
		snprintf(out->module_detail, sizeof(out->module_detail), "loading NeurD");
		break;
	case G_RETRY_WAIT:
		out->module_status = LEIA_LIFT_MODULE_ACTIVATING;
		snprintf(out->module_detail, sizeof(out->module_detail),
		         "licence activation needs the network; retrying");
		break;
	case G_ABSENT:
		out->module_status = LEIA_LIFT_MODULE_ABSENT;
		snprintf(out->module_detail, sizeof(out->module_detail), "NeurD is not installed (NeurD.dll not found)");
		break;
	default: // G_FAILED
		out->module_status = g.fail_kind != LEIA_LIFT_MODULE_UNKNOWN ? g.fail_kind : LEIA_LIFT_MODULE_LOAD_FAILED;
		snprintf(out->module_detail, sizeof(out->module_detail), "%s",
		         g.fail_detail[0] != '\0' ? g.fail_detail : "NeurD failed to load");
		break;
	}
}

bool
leia_lift_neurd_get_caps(struct leia_lift_neurd *l, struct leia_lift_neurd_caps *out)
{
	if (out == nullptr) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	if (l == nullptr || !l->k.enabled) {
		out->module_status = LEIA_LIFT_MODULE_DISABLED;
		snprintf(out->module_detail, sizeof(out->module_detail),
		         "2D->3D lift turned off (DXR_LEIA_LIFT / HKLM\\SOFTWARE\\DisplayXR\\Leia\\Lift)");
		neurd_registry_version(out->module_version, sizeof(out->module_version));
		return true; // modes 0 / UNAVAILABLE — a valid answer, not a failure.
	}
	kick(l->k, false);

	uint32_t s = g.state.load();
	out->state = public_state(s);
	fill_module_info(s, out);
	if (out->state == LEIA_LIFT_STATE_UNAVAILABLE) {
		return true;
	}
	// Never NVIEW: NeurD's Config::adjust() re-derives the tile grid from the
	// output type on every convert (SBS 2x1, TB 1x2, DEPTH 1x1), and the public
	// OUTPUT_TYPE prop accepts only 0..2, so OUTPUT_TILES_W/H are overridden —
	// N > 2 tiles per convert is impossible through the public API (<= 0.4.6).
	out->modes = LEIA_LIFT_MODE_DEPTH | LEIA_LIFT_MODE_SBS;
	out->max_streams = kMaxStreams;
	out->max_views = kMaxViews;
	out->depth_semantics = 0; // relative: per-frame min-max normalised depth, larger = farther (NeurD's near=high disparity is flipped in kUnpackR8Cs)
	uint64_t lat = g.latency_ns.load();
	if (s == G_READY) {
		// No lock: backend/backend_name are written once, before the seq_cst
		// store that publishes G_READY, and never again — caps must not wait
		// behind a convert holding g.mtx.
		snprintf(out->backend, sizeof(out->backend), "%s", g.backend_name);
		if (g.float_depth) {
			// The depth of the same inference, per SBS stream (NeurD >=
			// 0.4.9, #559). Metric = metres from the metric video model;
			// else relative inverse depth.
			out->aux_outputs = LEIA_LIFT_AUX_DEPTH;
			out->aux_depth_semantics = (g.k0.video_model == NEURD_MODEL_VIDEO_METRIC_QUALITY)
			                               ? LEIA_LIFT_DEPTH_UNITS_METRIC
			                               : LEIA_LIFT_DEPTH_UNITS_RELATIVE;
		}
		if (lat == 0) {
			lat = (g.backend == NEURD_BACKEND_DIRECTML) ? kPriorLatencyDirectMlNs
			      : (g.backend == NEURD_BACKEND_CUDA)   ? kPriorLatencyCudaNs
			                                                 : kPriorLatencyOtherNs;
		}
	} else {
		snprintf(out->backend, sizeof(out->backend), "neurd-%s",
		         l->k.backend == BACKEND_AUTO ? "auto" : backend_str((enum NeurD_backend)l->k.backend));
		if (lat == 0) {
			lat = kPriorLatencyDirectMlNs;
		}
	}
	out->typical_latency_ns = lat;
	return true;
}

extern "C" bool
leia_lift_neurd_stream_create(struct leia_lift_neurd *l, const struct leia_lift_neurd_stream_desc *desc, uint64_t *out_id)
{
	if (l == nullptr || desc == nullptr || out_id == nullptr || !l->k.enabled) {
		return false;
	}
	if (desc->mode == LEIA_LIFT_MODE_NVIEW) {
		LIFT_WARN_ONCE("Leia lift: N-view not supported — NeurD public API tiles are fixed by output type; "
		               "N-view needs a tiled output type (ask Leia)");
		return false;
	}
	if (desc->mode != LEIA_LIFT_MODE_DEPTH && desc->mode != LEIA_LIFT_MODE_SBS) {
		LIFT_WARN_ONCE("Leia lift: stream_create with unsupported mode %u", desc->mode);
		return false;
	}
	// A stream request re-probes NeurD at once (not rate-limited): a NeurD
	// installed since the last probe moves the module to ACTIVATING right here,
	// and the stream is accepted (its NeurD stream is created lazily on the
	// first convert). Still unavailable => fail soft: false, no state latched.
	kick(l->k, true);
	if (public_state(g.state.load()) == LEIA_LIFT_STATE_UNAVAILABLE) {
		return false;
	}
	// Per-stream knob snapshot (env + one registry read; stream create is rare).
	const struct knobs sk = read_knobs();

	std::lock_guard<std::mutex> lock(g.mtx);
	if (g.streams_live.load() >= kMaxStreams) {
		LIFT_WARN_ONCE("Leia lift: stream limit (%u, NeurD's MAX_STREAMS) reached", kMaxStreams);
		return false;
	}
	auto *s = new (std::nothrow) lift_stream();
	if (s == nullptr) {
		return false;
	}
	s->id = g.next_stream_id++;
	s->mode = desc->mode;
	s->content_hint = desc->content_hint;
	s->input_scale = desc->input_scale;
	s->k = sk;
	s->vp_logged = ~0u;
	s->cam_logged = ~0u;
	s->conv_src_logged = -1;
	s->conv_src_changes = 0;
	s->vp_src_logged = -1;
	s->aux_depth = (desc->aux_outputs & LEIA_LIFT_AUX_DEPTH) != 0 && desc->mode != LEIA_LIFT_MODE_DEPTH;
	l->streams.push_back(s);
	g.streams_live.fetch_add(1);
	if (!l->acquired) {
		l->acquired = true;
		g.refcount++;
	}
	*out_id = s->id;
	U_LOG_W(
	    "Leia lift: stream %llu created (mode %u, %s%s) knobs view_gain=%.2f(%s) y_gain=%.2f(%s) z_gain=%.2f(%s) "
	    "conv_gain=%.2f(%s) depth_gain=%.2f(%s) dilate=%d(%s) offaxis=%d(%s) relief_m=%.3f(%s) "
	    "metric_relief_max_m=%.3f(%s)",
	    (unsigned long long)s->id, s->mode, s->content_hint == 1 ? "photo" : "video",
	    s->aux_depth ? ", +aux depth" : "", (double)sk.view_gain, knob_src_str(sk.src_view_gain), (double)sk.y_gain,
	    knob_src_str(sk.src_y_gain), (double)sk.z_gain, knob_src_str(sk.src_z_gain), (double)sk.conv_gain,
	    knob_src_str(sk.src_conv_gain), (double)sk.depth_gain, knob_src_str(sk.src_depth_gain), (int)sk.dilate,
	    knob_src_str(sk.src_dilate), sk.offaxis ? 1 : 0, knob_src_str(sk.src_offaxis), (double)sk.relief_m,
	    knob_src_str(sk.src_relief), (double)sk.metric_relief_max_m, knob_src_str(sk.src_metric_relief));
	return true;
}

extern "C" void
leia_lift_neurd_stream_destroy(struct leia_lift_neurd *l, uint64_t id)
{
	if (l == nullptr) {
		return;
	}
	std::lock_guard<std::mutex> lock(g.mtx);
	for (auto it = l->streams.begin(); it != l->streams.end(); ++it) {
		if ((*it)->id == id) {
			release_stream_locked(*it);
			delete *it;
			l->streams.erase(it);
			g.streams_live.fetch_sub(1);
			return;
		}
	}
}

extern "C" bool
leia_lift_neurd_convert(struct leia_lift_neurd *l,
                        uint64_t id,
                        void *d3d11_context,
                        void *input,
                        uint32_t w,
                        uint32_t h,
                        const struct leia_lift_neurd_params *p,
                        const float *viewpoints_m,
                        uint32_t viewpoint_floats,
                        const float *eye_left,
                        const float *eye_right,
                        bool eyes_valid,
                        void **out_resource,
                        uint32_t *out_w,
                        uint32_t *out_h,
                        uint32_t *out_format)
{
	if (l == nullptr || !l->k.enabled || d3d11_context == nullptr || input == nullptr || w == 0 || h == 0 ||
	    out_resource == nullptr || out_w == nullptr || out_h == nullptr || out_format == nullptr) {
		return false;
	}
	*out_resource = nullptr;

	kick(l->k, false);
	if (g.state.load() != G_READY) {
		return false; // ACTIVATING or UNAVAILABLE — caps says which.
	}

	LARGE_INTEGER qf, q0, q1;
	QueryPerformanceFrequency(&qf);
	QueryPerformanceCounter(&q0);

	// Stage boundaries for DXR_LEIA_LIFT_STAGE_LOG (see stage_log_every): a
	// before step 1, b after its drain, c after step 2's drain, d before the
	// NeurD call, e after it. Only read on the success path, where every one
	// of them has been passed; off, stamp() does nothing at all.
	const bool stage_log = stage_log_every() != 0;
	int64_t ts_a = q0.QuadPart, ts_b = ts_a, ts_c = ts_a, ts_d = ts_a, ts_e = ts_a;
	const auto stamp = [stage_log](int64_t &slot) {
		if (stage_log) {
			LARGE_INTEGER t;
			QueryPerformanceCounter(&t);
			slot = t.QuadPart;
		}
	};

	try {
		std::lock_guard<std::mutex> lock(g.mtx);
		struct NeurD const *nd = g.nd;

		lift_stream *s = nullptr;
		for (lift_stream *it : l->streams) {
			if (it->id == id) {
				s = it;
				break;
			}
		}
		if (s == nullptr) {
			LIFT_WARN_ONCE("Leia lift: convert on unknown stream id %llu", (unsigned long long)id);
			return false;
		}
		s->depth_valid = false; // describes THIS convert's depth only,
		                        // once it succeeds

		// ---- Validate the input.
		auto *ctx = static_cast<ID3D11DeviceContext *>(d3d11_context);
		auto *in_res = static_cast<ID3D11Resource *>(input);
		ID3D11Texture2D *in_tex = nullptr;
		if (FAILED(in_res->QueryInterface(__uuidof(ID3D11Texture2D), (void **)&in_tex)) || in_tex == nullptr) {
			LIFT_WARN_ONCE("Leia lift: input is not an ID3D11Texture2D");
			return false;
		}
		D3D11_TEXTURE2D_DESC idesc = {};
		in_tex->GetDesc(&idesc);
		DXGI_FORMAT family = DXGI_FORMAT_UNKNOWN;
		switch (idesc.Format) {
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R8G8B8A8_UINT: family = DXGI_FORMAT_R8G8B8A8_TYPELESS; break;
		case DXGI_FORMAT_B8G8R8A8_TYPELESS:
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: family = DXGI_FORMAT_B8G8R8A8_TYPELESS; break;
		default: break;
		}
		if (family == DXGI_FORMAT_UNKNOWN || idesc.SampleDesc.Count != 1 || w > idesc.Width || h > idesc.Height) {
			in_tex->Release();
			LIFT_WARN_ONCE("Leia lift: unsupported input (DXGI fmt %u, %ux%u, samples %u; asked %ux%u) — need "
			               "single-sampled RGBA8/BGRA8",
			               (unsigned)idesc.Format, idesc.Width, idesc.Height, idesc.SampleDesc.Count, w, h);
			return false;
		}

		// ---- Bind the stream to the caller's device (first use / device change).
		ID3D11Device *dev = nullptr;
		in_tex->GetDevice(&dev);
		if (s->dev != dev) {
			release_in_bridge(s);
			release_out_bridge(s);
			release_depth_bridge(s);
			safe_release(s->our_done);
			safe_release(s->dev);
			s->dev = dev; // keeps GetDevice's reference
			D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
			if (FAILED(dev->CreateQuery(&qd, &s->our_done))) {
				in_tex->Release();
				LIFT_WARN_ONCE("Leia lift: CreateQuery on the caller's device failed");
				return false;
			}
			enable_mt_protection(ctx, "caller");
			LUID ours = {};
			if (device_luid(dev, &ours)) {
				bool same = ours.HighPart == g.nd_luid.HighPart && ours.LowPart == g.nd_luid.LowPart;
				U_LOG_W("Leia lift: stream %llu — caller adapter LUID %08lx:%08lx, NeurD %s (%s); bridging "
				        "through shared textures either way",
				        (unsigned long long)s->id, (unsigned long)ours.HighPart, (unsigned long)ours.LowPart,
				        same ? "on the SAME adapter" : "on a DIFFERENT adapter",
				        same ? "same-GPU copy" : "cross-adapter copy");
			}
		} else {
			dev->Release();
		}

		// ---- Lazily create the NeurD stream.
		if (s->ns == nullptr) {
			enum NeurD_status cs = NeurD_create_stream(nd, &s->ns);
			if (cs != NEURD_SUCCESS || s->ns == nullptr) {
				in_tex->Release();
				s->ns = nullptr;
				LIFT_WARN_ONCE("Leia lift: NeurD_create_stream -> %s", status_str(cs));
				return false;
			}
			// NeurD clears per-stream overrides on create_stream:
			// start from scratch.
			s->sp_valid = false;
			s->sp_conv_set = false;
			s->sp_off = false;
			s->retain = false;
			s->auto_zero_h = 0.0f;
			s->metric_scale = 0.0f;
#ifdef DXR_LEIA_NEURD_HAS_CONVERT_EX
			// Ask for the float depth of each convert (want_depth) when
			// the runtime asked for it, or when the metric off-axis
			// camera needs the model's scale (it comes with the depth
			// info). The depth comes back from the same _ex call as the
			// views, so it needs a view-synthesis mode.
			const bool metric_oa = g.k0.video_model == NEURD_MODEL_VIDEO_METRIC_QUALITY && g.offaxis &&
			                       s->k.offaxis && s->mode != LEIA_LIFT_MODE_DEPTH;
			if (g.float_depth && s->mode != LEIA_LIFT_MODE_DEPTH && (s->aux_depth || metric_oa)) {
				s->retain = true;
				U_LOG_W("Leia lift: stream %llu float depth per convert (NeurD_convert_stream_dx_ex, %s)",
				        (unsigned long long)s->id,
				        s->aux_depth ? "aux depth requested" : "metric off-axis scale");
			} else if (s->aux_depth) {
				LIFT_WARN_ONCE(
				    "Leia lift: aux depth requested but NeurD has no float depth (needs >= 0.4.9 "
				    "convert_stream_dx_ex, DirectML, SBS/N-view) — none will be returned");
			}
#endif
		}

		if (!ensure_in_bridge(s, w, h, family)) {
			in_tex->Release();
			return false;
		}

		// ---- 1. Caller's texture -> input bridge (our device), CPU-drained.
		stamp(ts_a);
		D3D11_BOX box = {0, 0, 0, w, h, 1};
		ctx->CopySubresourceRegion(s->in_ours, 0, 0, 0, 0, in_tex, 0, &box);
		in_tex->Release();
		if (!drain(ctx, s->our_done, "caller")) {
			return false;
		}
		stamp(ts_b);

		// ---- 2. Pack bridge texture -> raw RGBA8 buffer (NeurD device), drained.
		if (!set_cb(w, h, w * 4, 0)) {
			return false;
		}
		g.nd_ctx->CSSetShader(g.cs_pack, nullptr, 0);
		g.nd_ctx->CSSetConstantBuffers(0, 1, &g.cb);
		g.nd_ctx->CSSetShaderResources(0, 1, &s->in_srv);
		g.nd_ctx->CSSetUnorderedAccessViews(0, 1, &s->in_uav, nullptr);
		g.nd_ctx->Dispatch(groups16(w), groups16(h), 1);
		unbind_cs();
		if (!drain(g.nd_ctx, g.nd_done, "NeurD (pack)")) {
			return false;
		}
		stamp(ts_c);

		// ---- 3. Global NeurD properties for this stream's mode.
		struct leia_lift_neurd_params dp = {-1.0f, 1.0f, 0, 2};
		if (p != nullptr) {
			dp = *p;
		}
		if (dp.convergence_metric_m > 0.0f) {
			// Provider hosting: the plane as a metric depth (the units of the
			// metric aux depth this stream returned). h0 = S / (255 d) is the
			// 8-bit disparity NeurD's renderers put at zero parallax, and the
			// normalised depth there is 1 - h0 (docs/lift-neurd.md). No scale
			// yet (first frames) = AUTO.
			if (s->metric_scale > 0.0f) {
				const float h0 = leia_lift_h_from_metric_depth(s->metric_scale, dp.convergence_metric_m);
				dp.convergence = h0 > 0.0f ? clampf(1.0f - h0, 0.0f, 1.0f) : -1.0f;
			} else {
				dp.convergence = -1.0f;
			}
		}
		uint32_t views = 2;
		uint32_t cols = 2, rows = 1;
		int32_t out_type = NEURD_OUTPUT_IMAGE_TYPE_SBS;
		if (s->mode == LEIA_LIFT_MODE_DEPTH) {
			out_type = NEURD_OUTPUT_IMAGE_TYPE_DEPTH;
			views = 1;
			cols = rows = 1;
		} else if (s->mode == LEIA_LIFT_MODE_NVIEW) {
			// Runtime contract: N views side by side in ONE row, view 0 leftmost.
			views = std::min(std::max(dp.view_count, 2u), kMaxViews);
			cols = views;
			rows = 1;
		}
		const bool auto_conv = !(dp.convergence >= 0.0f);
		if (s->mode != LEIA_LIFT_MODE_DEPTH && s->conv_src_logged != (auto_conv ? 0 : 1)) {
			// Logged once per change of source, never per frame. A caller whose
			// source alternates frame to frame (two auto-convergences fighting)
			// would still turn that into a per-frame WARN: the first few changes
			// WARN, then one WARN says it is flapping and the rest go to INFO.
			constexpr uint32_t kConvSrcWarnChanges = 4;
			s->conv_src_logged = auto_conv ? 0 : 1;
			const uint32_t n = ++s->conv_src_changes;
			if (n <= kConvSrcWarnChanges) {
				if (auto_conv) {
					U_LOG_W("Leia lift: stream %llu convergence = NeurD auto-convergence (caller AUTO; %s)",
					        (unsigned long long)s->id, autoconv_rule_str(nd->version));
				} else {
					U_LOG_W("Leia lift: stream %llu convergence = caller-set (runtime auto-convergence "
					        "policy or the app) — NeurD auto-convergence OFF",
					        (unsigned long long)s->id);
				}
			} else {
				const char *src = auto_conv ? "NeurD auto-convergence (caller AUTO)" : "caller-set";
				if (n == kConvSrcWarnChanges + 1) {
					U_LOG_W("Leia lift: stream %llu convergence source is flapping (%u changes) — the caller "
					        "alternates AUTO and a set value; further changes logged at INFO",
					        (unsigned long long)s->id, n);
				}
				U_LOG_I("Leia lift: stream %llu convergence = %s (change %u)", (unsigned long long)s->id, src, n);
			}
		}
		// strength: 1 = NeurD's calibrated budget, 0 = flat; negative/NaN = default.
		// The element's strength (1 = nominal) times the depth-gain calibration:
		// NeurD's own gain 1 read as too weak on the panel (David, 2026-09-26:
		// strength 2 "stronger, I like this as default").
		const float strength = (dp.strength >= 0.0f) ? dp.strength : 1.0f;
		const float gain = clampf(strength * s->k.depth_gain, 0.0f, 10.0f);
		// NeurD always fills disocclusions; non-zero picks the blur fill, 0 the
		// cheaper edge stretch.
		const int32_t inpaint = (dp.inpaint != 0) ? NEURD_INPAINT_TYPE_V1_BLUR : NEURD_INPAINT_TYPE_V1_STRETCH;

		// Runtime: convergence = RELATIVE depth placed at the display
		// plane, [0,1] over the frame's depth range (0 = nearest on the
		// glass, 1 = farthest). NeurD: a disparity offset in [-0.2,
		// 0.2]. Linear map about the mid-range, K =
		// DXR_LEIA_LIFT_CONV_GAIN (default 0.4 spans NeurD's full
		// range; negate K if the sign proves reversed on a panel).
		// UNCALIBRATED — see docs/lift-neurd.md.
		const float nd_conv = clampf(s->k.conv_gain * (clampf(dp.convergence, 0.0f, 1.0f) - 0.5f), -0.2f, 0.2f);

		// Output layout + inference size: process-global in NeurD (no
		// per-stream form).
		bool props_ok = prop_i(NEURD_PROP_OUTPUT_TYPE, out_type, g.p_out_type) &&
		                prop_i(NEURD_PROP_OUTPUT_TILES_W, (int32_t)cols, g.p_tiles_w) &&
		                prop_i(NEURD_PROP_OUTPUT_TILES_H, (int32_t)rows, g.p_tiles_h) &&
		                prop_i(NEURD_PROP_INPUT_AUTOSCALING, autoscale_for(s, s->k, h), g.p_autoscale);
		bool per_stream = false;
#ifdef DXR_LEIA_NEURD_HAS_STREAM_PROPS
		// NeurD >= 0.4.9: the per-convert look (fill, auto-convergence,
		// gain, dilation, convergence) is set PER STREAM, so two
		// streams never see each other's values — including each
		// stream's own auto-convergence result, which NeurD keeps per
		// stream only once CONVERGENCE is overridden on it (hence the
		// initial 0).
		if (props_ok && g.stream_props && !s->sp_off) {
			per_stream = true;
			bool sp_ok = sprop_i(s, NEURD_PROP_INPAINT_TYPE, inpaint, s->sp_inpaint) &&
			             sprop_i(s, NEURD_PROP_AUTO_CONVERGENCE, auto_conv ? 1 : 0, s->sp_autoconv) &&
			             sprop_f(s, NEURD_PROP_GAIN_MULTIPLIER, gain, s->sp_gain) &&
			             sprop_i(s, NEURD_PROP_DILATE_RADIO, s->k.dilate, s->sp_dilate);
			if (sp_ok && !auto_conv) {
				sp_ok = sprop_f(s, NEURD_PROP_CONVERGENCE, nd_conv, s->sp_conv);
				s->sp_conv_set = sp_ok;
			} else if (sp_ok && !s->sp_conv_set) {
				sp_ok = sprop_f(s, NEURD_PROP_CONVERGENCE, 0.0f, s->sp_conv);
				s->sp_conv_set = sp_ok;
			}
			s->sp_valid = sp_ok;
			if (!sp_ok) {
				// One WARN above per failed setter; never retry per frame.
				U_LOG_W(
				    "Leia lift: stream %llu per-stream props refused — falling back to the global "
				    "props",
				    (unsigned long long)s->id);
				s->sp_off = true;
				per_stream = false;
			}
		}
#endif
		if (props_ok && !per_stream) {
			props_ok = prop_i(NEURD_PROP_INPAINT_TYPE, inpaint, g.p_inpaint) &&
			           prop_i(NEURD_PROP_AUTO_CONVERGENCE, auto_conv ? 1 : 0, g.p_autoconv) &&
			           prop_f(NEURD_PROP_GAIN_MULTIPLIER, gain, g.p_gain) &&
			           prop_i(NEURD_PROP_DILATE_RADIO, s->k.dilate, g.p_dilate);
			if (props_ok && !auto_conv) {
				props_ok = prop_f(NEURD_PROP_CONVERGENCE, nd_conv, g.p_conv);
			}
		}
		g.props_valid = props_ok;
		if (!props_ok) {
			return false;
		}

		// ---- 4. Viewpoints (SBS / NVIEW): explicit, else tracked eyes, else default.
		std::vector<float> vp;
		std::vector<float> src_m; // metres, (x,y,z) per view
		// The runtime's viewpoint policy covers only viewpoints the
		// RUNTIME passed (rect-relative, already processed). Eyes the
		// DP read from its own tracker are panel-centred and raw:
		// legacy mapping.
		const bool runtime_vp = viewpoints_m != nullptr && viewpoint_floats >= 3;
		if (s->mode != LEIA_LIFT_MODE_DEPTH) {
			const uint32_t slots = cols * rows; // NeurD wants one triplet per grid tile
			struct leia_lift_vp_policy pol = {};
			pol.active = dp.has_policy && runtime_vp;
			pol.baseline_m = dp.baseline_m;
			pol.axis_mode = dp.axis_mode;
			pol.max_offset_m = dp.max_offset_m;
			pol.ref_z_m = dp.ref_z_m;
			const struct leia_lift_vp_gains gains = {s->k.view_gain, s->k.y_gain, s->k.z_gain};
			if (viewpoints_m != nullptr && viewpoint_floats >= 3 && viewpoint_floats % 3 == 0) {
				const uint32_t k = viewpoint_floats / 3;
				if (k == views) {
					src_m.assign(viewpoints_m, viewpoints_m + viewpoint_floats);
				} else if (k == 2) {
					eye_left = viewpoints_m;
					eye_right = viewpoints_m + 3;
					eyes_valid = true;
				} else {
					LIFT_WARN_ONCE("Leia lift: %u explicit viewpoints for %u views — using tracked eyes", k,
					               views);
				}
			}
			if (src_m.empty() && eyes_valid && eye_left != nullptr && eye_right != nullptr) {
				// N views one eye-baseline apart, centred on the eye midpoint.
				float c[3], d[3];
				for (int a = 0; a < 3; a++) {
					c[a] = 0.5f * (eye_left[a] + eye_right[a]);
					d[a] = eye_right[a] - eye_left[a];
				}
				for (uint32_t i = 0; i < views; i++) {
					float t = (float)i - 0.5f * (float)(views - 1);
					for (int a = 0; a < 3; a++) {
						src_m.push_back(c[a] + t * d[a]);
					}
				}
			}
			if (!src_m.empty()) {
				vp.reserve(slots * 3);
				for (uint32_t i = 0; i < slots; i++) {
					uint32_t v = std::min(i, views - 1); // extra grid slots repeat the last view
					float n[3];
					leia_lift_vp_map(&pol, &gains, &src_m[v * 3], n);
					vp.insert(vp.end(), n, n + 3);
				}
			} else if (s->mode == LEIA_LIFT_MODE_NVIEW) {
				// Untracked N-view: evenly spaced, one unit apart (the ±0.5 stereo
				// spacing extended), centred on 0.
				for (uint32_t i = 0; i < slots; i++) {
					uint32_t v = std::min(i, views - 1);
					vp.push_back((float)v - 0.5f * (float)(views - 1));
					vp.push_back(0.0f);
					vp.push_back(0.0f);
				}
			}
			// SBS untracked: vp stays empty -> NeurD's own default ±0.5 pattern.

			// Which viewpoint contract this stream is on, logged once per change
			// (lifecycle: an app switching axis mode, or an old runtime).
			const uint32_t vp_key = pol.active ? (1u | (dp.axis_mode << 1)) : 0u;
			if (!vp.empty() && s->vp_logged != vp_key) {
				s->vp_logged = vp_key;
				const char *axis_s = dp.axis_mode == LEIA_LIFT_AXIS_XYZ ? "XYZ"
				                     : dp.axis_mode == LEIA_LIFT_AXIS_XY ? "XY"
				                                                         : "X";
				if (pol.active) {
					U_LOG_W("Leia lift: stream %llu viewpoints = runtime policy (frame %s, axis %s, baseline "
					        "%.1f mm%s, max offset %.0f mm%s, rect %.0fx%.0f mm, ref z %.0f mm) view_gain=%.2f "
					        "y_gain=%.2f z_gain=%.2f",
					        (unsigned long long)s->id, dp.viewpoint_frame == 1u ? "rect" : "panel", axis_s,
					        (double)(dp.baseline_m * 1000.0f), dp.baseline_m > 0.0f ? "" : " (unknown: 63)",
					        (double)(dp.max_offset_m * 1000.0f), dp.max_offset_m > 0.0f ? "" : " (unclamped: ±3)",
					        (double)(dp.rect_width_m * 1000.0f), (double)(dp.rect_height_m * 1000.0f),
					        (double)((dp.ref_z_m > 0.0f ? dp.ref_z_m : LEIA_LIFT_VP_DEFAULT_REF_Z_M) * 1000.0f),
					        (double)s->k.view_gain, (double)s->k.y_gain, (double)s->k.z_gain);
					if (dp.axis_mode == LEIA_LIFT_AXIS_XY || dp.axis_mode == LEIA_LIFT_AXIS_XYZ) {
						// Vertical parallax caused jumps under the legacy contract
						// (panel-centred, never recentred); flag the first time it is honoured.
						LIFT_WARN_ONCE("Leia lift: honouring VERTICAL look-around (axis %s, y_gain %.2f) — if the "
						               "image jumps with head height, lower DXR_LEIA_LIFT_Y_GAIN / YGain",
						               axis_s, (double)s->k.y_gain);
					}
				} else {
					U_LOG_W("Leia lift: stream %llu viewpoints = legacy mapping (x only, 63 mm unit, ±3: %s)",
					        (unsigned long long)s->id,
					        runtime_vp ? "runtime predates the viewpoint policy" : "eyes from the DP's own tracker");
				}
			}

			// Which viewpoints this convert used, logged once per change: an A/B of
			// DXR_LEIA_LIFT_VIEW_GAIN with nobody in front of the tracker lands on the
			// default pattern and reads as "the gain does nothing".
			// Per stream: a process-wide "last" WARNed every frame while two
			// streams on different sources were converting.
			const int vp_src = !vp.empty() ? (eyes_valid ? 1 : 2) : 0;
			if (s->vp_src_logged != vp_src) {
				s->vp_src_logged = vp_src;
				U_LOG_W("Leia lift: stream %llu viewpoints = %s (mode %d, %u view(s)%s)", (unsigned long long)s->id,
				        vp_src == 1 ? "TRACKED eyes" : (vp_src == 2 ? "explicit/untracked N-view" : "DEFAULT pattern (no tracked eyes)"),
				        (int)s->mode, views, vp_src != 0 ? ", view_gain applied" : ", view_gain NOT applied");
			}
		}

		// ---- 4b. Metric off-axis camera (NeurD >= 0.4.9, media_sdk
		// #561 OFFAXIS): eyes in metres through a screen of known size, instead
		// of the dimensionless pattern. Needs the runtime's viewpoint
		// policy (rect-relative eyes + the rect's size); OffAxis=0
		// forces the legacy path for A/B.
		bool use_oa = false;
		float oa_zero_h = -1.0f;
		struct leia_lift_oa_screen oa_log = {}; // for the camera log line
#ifdef DXR_LEIA_NEURD_HAS_CONVERT_EX
		struct NeurD_screen_desc oa_screen = {};
		std::vector<struct NeurD_view_frustum> oa_views;
		if (g.offaxis && s->k.offaxis && s->mode != LEIA_LIFT_MODE_DEPTH && dp.has_policy &&
		    dp.viewpoint_frame == 1u && dp.rect_width_m > 0.0f && dp.rect_height_m > 0.0f) {
			struct leia_lift_oa_in oi = {};
			oi.rect_width_m = dp.rect_width_m;
			oi.rect_height_m = dp.rect_height_m;
			// The runtime's reference distance (rig nominal viewer / axis
			// pinning) when it reports one, else the panel's own nominal
			// distance.
			oi.nominal_z_m = (dp.has_app_rig && dp.nominal_z_m > 0.0f) ? dp.nominal_z_m : dp.ref_z_m;
			oi.viewpoint_source = dp.has_app_rig ? dp.viewpoint_source : LEIA_LIFT_VIEWPOINTS_TRACKED;
			oi.view_gain = s->k.view_gain;
			oi.y_gain = s->k.y_gain;
			oi.baseline_m = dp.baseline_m;
			oi.strength = dp.strength;
			oi.convergence = dp.convergence; // < 0 = auto
			oi.auto_zero_h = s->auto_zero_h;
			oi.metric = s->metric_scale > 0.0f;
			oi.inverse_depth_scale = s->metric_scale;
			oi.relief_m = s->k.relief_m;
			oi.metric_relief_max_m = s->k.metric_relief_max_m;
			// Only RUNTIME viewpoints are rect-relative; with none, the
			// default pair at the nominal distance (never the DP
			// tracker's panel-centred eyes).
			const uint32_t n_in = (runtime_vp && !src_m.empty()) ? (uint32_t)(src_m.size() / 3) : 0u;
			std::vector<float> eyes((size_t)std::max(n_in, 2u) * 3);
			struct leia_lift_oa_screen sc = {};
			uint32_t n_out = 0;
			if (leia_lift_oa_build(&oi, n_in > 0 ? src_m.data() : nullptr, n_in, &sc, eyes.data(), &n_out,
			                       &oa_zero_h)) {
				oa_log = sc;
				oa_screen.struct_size = (uint32_t)sizeof(oa_screen);
				oa_screen.screen_width_m = sc.screen_width_m;
				oa_screen.screen_height_m = sc.screen_height_m;
				oa_screen.depth_scale_m = sc.depth_scale_m;
				oa_screen.convergence_depth_m = sc.convergence_depth_m;
				oa_screen.nominal_eye_z_m = sc.nominal_eye_z_m;
				oa_views.resize(n_out);
				for (uint32_t i = 0; i < n_out; i++) {
					oa_views[i].eye_x_m = eyes[i * 3 + 0];
					oa_views[i].eye_y_m = eyes[i * 3 + 1];
					oa_views[i].eye_z_m = eyes[i * 3 + 2];
				}
				use_oa = true;
			}
		}
#endif
		if (s->mode != LEIA_LIFT_MODE_DEPTH) {
			// Which camera this stream is on, logged once per change (not
			// per frame).
			const uint32_t src_bits = dp.has_app_rig ? (dp.viewpoint_source & 7u) : 0u;
			const uint32_t cam_key = (use_oa ? 1u : 0u) | (src_bits << 1) |
			                         ((s->metric_scale > 0.0f ? 1u : 0u) << 4) |
			                         (runtime_vp ? 1u << 5 : 0u);
			if (s->cam_logged != cam_key) {
				s->cam_logged = cam_key;
				log_camera(s, dp, use_oa, runtime_vp, oa_log);
			}
		}

		// ---- 5. Convert (blocking).
		stamp(ts_d);
		struct NeurD_image nin = {};
		nin.data = s->in_buf;
		nin.width = (int32_t)w;
		nin.height = (int32_t)h;
		nin.stride = (int32_t)(w * 4);
		nin.pix_fmt = NEURD_PIXEL_FORMAT_RGBA8;
		struct NeurD_image nout = {};
		enum NeurD_status st = NEURD_GENERIC_ERROR;
		bool converted = false;
#ifdef DXR_LEIA_NEURD_HAS_CONVERT_EX
		// One call for the views and (want_depth) the depth of the same
		// inference: the off-axis camera, or the dimensionless pattern
		// when only the depth is wanted (SBS untracked = NeurD's own
		// default +/-0.5 pair).
		void *ex_depth = nullptr;
		struct NeurD_depth_info ex_info = {};
		static const float kDefaultPair[6] = {-0.5f, 0.0f, 0.0f, 0.5f, 0.0f, 0.0f};
		const bool ex_dimless = !use_oa && s->retain && (!vp.empty() || s->mode == LEIA_LIFT_MODE_SBS);
		if (use_oa || ex_dimless) {
			struct NeurD_convert_params cp = {};
			cp.struct_size = (uint32_t)sizeof(cp);
			cp.output_pix_fmt = NEURD_PIXEL_FORMAT_RGBA8;
			cp.want_depth = s->retain ? NEURD_TRUE : NEURD_FALSE;
			if (use_oa) {
				cp.camera = NEURD_CAMERA_MODEL_OFFAXIS;
				cp.screen = &oa_screen;
				cp.views = oa_views.data();
				cp.view_count = (int32_t)oa_views.size();
			} else {
				cp.camera = NEURD_CAMERA_MODEL_DIMENSIONLESS;
				cp.viewpoint_pattern_xyz = vp.empty() ? kDefaultPair : vp.data();
				cp.viewpoint_pattern_size = vp.empty() ? 6 : (int32_t)vp.size();
			}
			ex_info.struct_size = (uint32_t)sizeof(ex_info);
			struct NeurD_convert_outputs co = {};
			co.struct_size = (uint32_t)sizeof(co);
			co.depth_info = &ex_info;
			st = NeurD_convert_stream_dx_ex(nd, s->ns, &nin, &cp, &co);
			if (st == NEURD_UNAVAILABLE_OUTDATED_RUNTIME && co.views.data != nullptr) {
				// Depth unsupported on this backend; the views are fine.
				LIFT_WARN_ONCE("Leia lift: NeurD returned no float depth (backend without a depth path)");
				st = NEURD_SUCCESS;
			}
			if (st == NEURD_SUCCESS && co.views.data != nullptr) {
				converted = true;
				nout = co.views;
				ex_depth = co.depth.data;
			} else if (use_oa) {
				LIFT_WARN_ONCE(
				    "Leia lift: off-axis convert -> %s (screen %.3fx%.3f m, D %.3f, C %.3f, N %.3f, %u "
				    "eye(s)) — falling back to the legacy camera for that frame",
				    status_str(st), (double)oa_screen.screen_width_m, (double)oa_screen.screen_height_m,
				    (double)oa_screen.depth_scale_m, (double)oa_screen.convergence_depth_m,
				    (double)oa_screen.nominal_eye_z_m, (unsigned)oa_views.size());
				use_oa = false;
				oa_zero_h = -1.0f;
				nout = {};
			} else {
				LIFT_WARN_ONCE("Leia lift: convert_stream_dx_ex (depth) -> %s — falling back to the plain "
				               "convert, no depth for that frame",
				               status_str(st));
				nout = {};
			}
		}
#endif
		if (converted) {
			// Off-axis convert done.
		} else if (!vp.empty() && !g.interactive_unavailable) {
			st = nd_convert_stream_dx_interactive(nd, s->ns, &nin, vp.data(), (int)vp.size(),
			                                      NEURD_PIXEL_FORMAT_RGBA8, &nout);
			if (st == NEURD_UNAVAILABLE_OUTDATED_RUNTIME) {
				g.interactive_unavailable = true;
				U_LOG_W("Leia lift: NeurD interactive convert unavailable — tracked viewpoints ignored");
			}
			if (st != NEURD_SUCCESS && s->mode == LEIA_LIFT_MODE_SBS) {
				LIFT_WARN_ONCE("Leia lift: interactive convert -> %s; retrying with the default pattern",
				               status_str(st));
				st = NeurD_convert_stream_dx(nd, s->ns, &nin, NEURD_PIXEL_FORMAT_RGBA8, &nout);
			}
		} else if (s->mode == LEIA_LIFT_MODE_NVIEW && g.interactive_unavailable) {
			LIFT_WARN_ONCE("Leia lift: N-view needs NeurD >= 0.4.5 (interactive convert)");
			return false;
		} else {
			st = NeurD_convert_stream_dx(nd, s->ns, &nin, NEURD_PIXEL_FORMAT_RGBA8, &nout);
		}
		if (st != NEURD_SUCCESS || nout.data == nullptr) {
			LIFT_WARN_ONCE("Leia lift: NeurD convert failed: %s", status_str(st));
			return false;
		}
		stamp(ts_e);

		// ---- 5a. Depth of the same inference (aux output / metric
		// scale) and the module's own auto-convergence (the off-axis
		// camera's AUTO anchor).
		bool have_info = false;
#ifdef DXR_LEIA_NEURD_HAS_CONVERT_EX
		if (s->retain && ex_depth != nullptr) {
			capture_depth_locked(s, auto_conv, w, h, use_oa ? oa_zero_h : -1.0f, use_oa ? &oa_screen : nullptr,
			                     ex_depth, ex_info);
			have_info = true;
		} else if (s->retain) {
			LIFT_WARN_ONCE("Leia lift: want_depth convert returned no depth — no depth for that frame");
		}
#endif
		if (use_oa && auto_conv && !have_info) {
			float c = 0.0f;
			enum NeurD_status cs = NEURD_UNAVAILABLE_OUTDATED_RUNTIME;
#ifdef DXR_LEIA_NEURD_HAS_STREAM_PROPS
			if (g.stream_props && !s->sp_off) {
				cs = NeurD_get_stream_prop_1f(nd, s->ns, NEURD_PROP_CONVERGENCE, &c);
			}
#endif
			if (cs != NEURD_SUCCESS && LEIA_NEURD_HAS(nd, get_prop_1f)) {
				cs = NeurD_get_prop_1f(nd, NEURD_PROP_CONVERGENCE, &c);
			}
			if (cs == NEURD_SUCCESS) {
				s->auto_zero_h = leia_lift_nd_legacy_zero_h(c);
			}
		}

		// ---- 5b. Trust NeurD's actual layout, not the requested one: tiles in
		// the one-row output = output aspect / input aspect (robust to NeurD's
		// inference autoscaling). A mismatch would be mislabelled downstream.
		if (nout.width <= 0 || nout.height <= 0) {
			LIFT_WARN_ONCE("Leia lift: NeurD output has no size (%dx%d)", nout.width, nout.height);
			s->depth_valid = false;
			return false;
		}
		const double tiles_f =
		    ((double)nout.width * (double)h) / ((double)nout.height * (double)w);
		const uint32_t tiles = (uint32_t)(tiles_f + 0.5);
		if (tiles != cols * rows) {
			LIFT_WARN_ONCE("Leia lift: NeurD returned %dx%d (%u tile(s)) for a %ux%u input, expected %u — "
			               "frame dropped",
			               nout.width, nout.height, tiles, w, h, cols * rows);
			s->depth_valid = false;
			return false;
		}

		// ---- 6. Output (+ depth) -> bridges (NeurD device), drained;
		// hand ours back.
		if (!stage_output(s, nout) || !drain(g.nd_ctx, g.nd_done, "NeurD (unpack)")) {
			s->depth_valid = false;
			return false;
		}

		*out_resource = static_cast<ID3D11Resource *>(s->out_ours);
		*out_w = s->out_w;
		*out_h = s->out_h;
		*out_format = (uint32_t)s->out_fmt;
	} catch (...) {
		// std::vector / std::mutex can throw; nothing may escape into the C runtime.
		LIFT_WARN_ONCE("Leia lift: exception in convert — frame dropped");
		return false;
	}

	QueryPerformanceCounter(&q1);
	const double to_ns = 1e9 / (double)qf.QuadPart;
	const uint64_t ns = (uint64_t)((double)(q1.QuadPart - q0.QuadPart) * to_ns);
	const uint64_t prev = g.latency_ns.load();
	g.latency_ns.store(prev == 0 ? ns : (prev * 7 + ns) / 8);

	// The stages add up to the total by construction, so a surprise shows up as
	// one of them, not as a missing remainder.
	if (stage_log) {
		const auto ema = [to_ns](std::atomic<uint64_t> &slot, int64_t from, int64_t to) {
			const uint64_t v = to > from ? (uint64_t)((double)(to - from) * to_ns) : 0;
			const uint64_t p = slot.load();
			slot.store(p == 0 ? v : (p * 7 + v) / 8);
		};
		ema(g.stage_head_ns, q0.QuadPart, ts_a);
		ema(g.stage_in_ns, ts_a, ts_b);
		ema(g.stage_pack_ns, ts_b, ts_c);
		ema(g.stage_prep_ns, ts_c, ts_d);
		ema(g.stage_conv_ns, ts_d, ts_e);
		ema(g.stage_out_ns, ts_e, q1.QuadPart);

		const uint64_t n = g.stage_n.fetch_add(1) + 1;
		if (n % stage_log_every() == 0) {
			U_LOG_W("Leia lift: convert %ux%u %.2f ms = head %.2f + in %.2f + pack %.2f + prep %.2f + "
			        "neurd %.2f + out %.2f (EMA, %llu converts)",
			        w, h, (double)g.latency_ns.load() / 1e6, (double)g.stage_head_ns.load() / 1e6,
			        (double)g.stage_in_ns.load() / 1e6, (double)g.stage_pack_ns.load() / 1e6,
			        (double)g.stage_prep_ns.load() / 1e6, (double)g.stage_conv_ns.load() / 1e6,
			        (double)g.stage_out_ns.load() / 1e6, (unsigned long long)n);
		}
	}
	return true;
}

extern "C" bool
leia_lift_neurd_get_depth(struct leia_lift_neurd *l, uint64_t id, struct leia_lift_neurd_depth *out)
{
	if (l == nullptr || out == nullptr) {
		return false;
	}
	std::lock_guard<std::mutex> lock(g.mtx);
	for (lift_stream *s : l->streams) {
		if (s->id == id) {
			if (!s->depth_valid || s->depth_out.resource == nullptr) {
				return false;
			}
			*out = s->depth_out;
			return true;
		}
	}
	return false;
}

/*
 *
 * Conversion-provider hosting (leia_lift_neurd.h). The display processor never
 * calls these.
 *
 */

extern "C" void
leia_lift_neurd_set_setting_reader(leia_lift_neurd_setting_fn fn)
{
	g_setting_reader = fn;
}

extern "C" void
leia_lift_neurd_set_manual_activation(bool manual)
{
	g_manual = manual;
}

extern "C" bool
leia_lift_neurd_probe_presence(struct leia_lift_neurd *l, struct leia_lift_neurd_presence *out)
{
	if (l == nullptr || out == nullptr) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	const uint64_t floor_v = l->k.min_version;
	out->min_major = (uint32_t)NEURD_GET_VERSION_MAJOR(floor_v);
	out->min_minor = (uint32_t)NEURD_GET_VERSION_MINOR(floor_v);
	out->min_patch = (uint32_t)NEURD_GET_VERSION_PATCH(floor_v);
	out->enabled = l->k.enabled;
	if (!l->k.enabled) {
		return true;
	}
	const char *where = "?";
	out->found = neurd_resolve(out->path, sizeof(out->path), &where);
	snprintf(out->where, sizeof(out->where), "%s", where != nullptr ? where : "?");
	if (!out->found) {
		out->path[0] = '\0';
		return true;
	}
	uint64_t ver = 0;
	if (file_neurd_version(out->path, &ver)) {
		out->have_version = true;
		out->ver_major = (uint32_t)NEURD_GET_VERSION_MAJOR(ver);
		out->ver_minor = (uint32_t)NEURD_GET_VERSION_MINOR(ver);
		out->ver_patch = (uint32_t)NEURD_GET_VERSION_PATCH(ver);
		out->too_old = ver < floor_v;
		out->own_autoconv = ver >= kNeurDOwnAutoConvVersion;
	}
	file_product_name(out->path, out->product_name, sizeof(out->product_name));
	return true;
}

extern "C" void
leia_lift_neurd_get_status(struct leia_lift_neurd *l, struct leia_lift_neurd_status *out)
{
	if (out == nullptr) {
		return;
	}
	memset(out, 0, sizeof(*out));
	if (l == nullptr || !l->k.enabled) {
		out->module_status = LEIA_LIFT_MODULE_DISABLED;
		snprintf(out->detail, sizeof(out->detail), "2D->3D conversion turned off (Enable=0)");
		return;
	}
	const uint32_t s = g.state.load();
	{
		std::lock_guard<std::mutex> lock(g.info_mtx);
		snprintf(out->licence, sizeof(out->licence), "%s", g.licence);
		switch (s) {
		case G_READY:
			out->module_status = LEIA_LIFT_MODULE_READY;
			snprintf(out->detail, sizeof(out->detail), "%s", g.licence[0] != '\0' ? g.licence : "loaded");
			break;
		case G_UNPROBED:
		case G_LOADING:
			out->module_status = LEIA_LIFT_MODULE_ACTIVATING;
			snprintf(out->detail, sizeof(out->detail), "loading NeurD");
			break;
		case G_RETRY_WAIT:
			out->module_status = LEIA_LIFT_MODULE_ACTIVATING;
			out->network_retry = true;
			snprintf(out->detail, sizeof(out->detail), "licence activation needs the network");
			break;
		case G_ABSENT:
			out->module_status = LEIA_LIFT_MODULE_ABSENT;
			snprintf(out->detail, sizeof(out->detail), "NeurD is not installed (NeurD.dll not found)");
			break;
		default: // G_FAILED
			out->module_status =
			    g.fail_kind != LEIA_LIFT_MODULE_UNKNOWN ? g.fail_kind : LEIA_LIFT_MODULE_LOAD_FAILED;
			snprintf(out->detail, sizeof(out->detail), "%s",
			         g.fail_detail[0] != '\0' ? g.fail_detail : "NeurD failed to load");
			break;
		}
	}
	if (s == G_FAILED) {
		std::lock_guard<std::mutex> lock(g.probe_mtx);
		out->recheckable = g.fail_recheckable;
	}
	if (s == G_READY) {
		// Written once before the store that published G_READY (see get_caps).
		if (g.nd != nullptr) {
			snprintf(out->version, sizeof(out->version), "%u.%u.%u", (unsigned)NEURD_GET_VERSION_MAJOR(g.nd->version),
			         (unsigned)NEURD_GET_VERSION_MINOR(g.nd->version),
			         (unsigned)NEURD_GET_VERSION_PATCH(g.nd->version));
		}
		snprintf(out->backend, sizeof(out->backend), "%s", g.backend_name);
		out->float_depth = g.float_depth;
		out->metric_depth = g.float_depth && g.k0.video_model == NEURD_MODEL_VIDEO_METRIC_QUALITY;
		out->offaxis = g.offaxis && g.k0.offaxis;
		out->own_autoconv = g.nd != nullptr && g.nd->version >= kNeurDOwnAutoConvVersion;
		out->nd_luid = ((uint64_t)(uint32_t)g.nd_luid.HighPart << 32) | (uint64_t)g.nd_luid.LowPart;
	}
	out->latency_ns = g.latency_ns.load();
}

extern "C" uint32_t
leia_lift_neurd_activate(struct leia_lift_neurd *l)
{
	if (l == nullptr || !l->k.enabled) {
		return LEIA_LIFT_MODULE_DISABLED;
	}
	try {
		kick(l->k, true, true);
	} catch (...) {
		LIFT_WARN_ONCE("Leia lift: exception during activation");
	}
	struct leia_lift_neurd_status st;
	leia_lift_neurd_get_status(l, &st);
	return st.module_status;
}

extern "C" void
leia_lift_neurd_stream_reset(struct leia_lift_neurd *l, uint64_t id)
{
	if (l == nullptr) {
		return;
	}
	std::lock_guard<std::mutex> lock(g.mtx);
	for (lift_stream *s : l->streams) {
		if (s->id == id) {
			if (s->ns != nullptr && g.state.load() == G_READY && LEIA_NEURD_HAS(g.nd, destroy_stream)) {
				NeurD_destroy_stream(g.nd, s->ns);
			}
			s->ns = nullptr; // re-created (with fresh temporal state) on the next convert
			s->depth_valid = false;
			return;
		}
	}
}
