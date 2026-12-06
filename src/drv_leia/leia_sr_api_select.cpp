// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Implementation of the SR v1/v2 API selector. See the header for why
 *         this is a single decision point rather than a per-call-site check.
 * @ingroup drv_leia
 */

#include "leia_sr_api_select.h"

#include "util/u_logging.h"
#include "leia_sr_serialize.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#ifdef DXR_LEIA_HAS_SR_V2
#include <sr/sr_instance.h>
#include <sr/sr_result.h>
#include <sr/sr_version.h>
#include <sr/sr_weaver.h>
#endif

namespace {

enum leia_sr_api g_api = LEIA_SR_API_V1;
char g_reason[192] = "unresolved";
//! The v2 runtime has srWeaverSetTrackingLossMode (MANUAL eye tracking).
bool g_loss_mode = false;
std::once_flag g_once;

void
set_reason(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(g_reason, sizeof(g_reason), fmt, ap);
	va_end(ap);
}

#ifdef DXR_LEIA_HAS_SR_V2
/*!
 * Is the v2 runtime actually usable on this machine?
 *
 * The loader is a static lib that `LoadLibrary`s `LeiaSR_runtime.dll` on first
 * use, so "can I create an instance?" is the honest probe — a machine with an
 * older SR Platform has no such DLL and fails here rather than at some later,
 * less obvious call. The instance is destroyed immediately; this only answers
 * the availability question. The real instance is created by whoever needs it.
 *
 * Deliberately NOT `srInitialize`d: initialisation starts trackers and can
 * touch the lens, and a capability probe must not have side effects a user
 * could see. Creation alone proves the runtime loaded and speaks our API
 * version, which is the whole question.
 */
bool
v2_runtime_usable(char *version_out, size_t version_cap)
{
	SrInstanceCreateInfo ci{};
	ci.sType = SR_TYPE_INSTANCE_CREATE_INFO;
	ci.pNext = nullptr;
	ci.apiVersion = SR_CURRENT_API_VERSION;
	ci.networkMode = SR_NETWORK_MODE_STANDALONE;

	SrInstance inst = nullptr;
	const SrResult r = leia_sr_serialized([&] { return srCreateInstance(&ci, &inst); });
	if (!SR_SUCCEEDED(r) || inst == nullptr) {
		snprintf(version_out, version_cap, "srCreateInstance failed (%d)", static_cast<int>(r));
		return false;
	}

	// Best-effort: the version string makes the log line diagnostic rather than
	// merely affirmative. A failure here does not disqualify the runtime.
	char ver[96] = {0};
	if (!SR_SUCCEEDED(srGetRuntimeVersion(inst, ver, static_cast<uint32_t>(sizeof(ver)))) || ver[0] == '\0') {
		snprintf(ver, sizeof(ver), "version unknown");
	}
	snprintf(version_out, version_cap, "%s", ver);

#ifdef SR_WEAVER_TRACKING_LOSS_MODE_AVAILABLE
	// MANUAL eye tracking: SR's own probe is the call with a NULL weaver after
	// srCreateInstance. HANDLE_INVALID = the function exists; an older runtime
	// answers FUNCTION_UNSUPPORTED. No side effect either way.
	SrResult lm = SR_ERROR_FUNCTION_UNSUPPORTED;
	try {
		lm = srWeaverSetTrackingLossMode(nullptr, SR_TRACKING_LOSS_MODE_MANAGED);
	} catch (...) {
		lm = SR_ERROR_FUNCTION_UNSUPPORTED;
	}
	g_loss_mode = lm == SR_ERROR_HANDLE_INVALID;
	U_LOG_W("SR weaver tracking-loss mode (MANUAL eye tracking): %s (probe %d)",
	        g_loss_mode ? "supported" : "not in this SR runtime", (int)lm);
#endif

	leia_sr_serialized([&] { return srDestroyInstance(inst); });
	return true;
}
#endif // DXR_LEIA_HAS_SR_V2

void
resolve_once(void)
{
	// (0) Explicit override. This exists so BOTH paths are testable on one
	//     binary — every arm migration is verified with =v1 and =v2 and the
	//     results compared. Without it, exercising v1 would mean uninstalling
	//     a Platform, which is exactly the friction that lets a dual-path
	//     divergence go unnoticed.
	const char *env_raw = std::getenv("DXR_LEIA_SR_API");

	// Trim surrounding whitespace before comparing. `set DXR_LEIA_SR_API=v1 &&
	// app.exe` in cmd.exe puts the space BEFORE the `&&` inside the value, so
	// the variable is "v1 " and a strict compare rejects it. Caught by walking
	// into it during the first A/B run: the selector correctly warned and
	// resolved automatically, which meant the "v1 control" silently ran v2 —
	// the exact class of mistake this env var exists to prevent.
	char env_buf[32] = {0};
	const char *env = nullptr;
	if (env_raw != nullptr) {
		while (*env_raw == ' ' || *env_raw == '\t') {
			env_raw++;
		}
		snprintf(env_buf, sizeof(env_buf), "%s", env_raw);
		size_t n = strlen(env_buf);
		while (n > 0 && (env_buf[n - 1] == ' ' || env_buf[n - 1] == '\t' || env_buf[n - 1] == '\r')) {
			env_buf[--n] = '\0';
		}
		env = env_buf;
	}

	if (env != nullptr && env[0] != '\0' && _stricmp(env, "auto") != 0) {
		if (_stricmp(env, "v1") == 0) {
			g_api = LEIA_SR_API_V1;
			set_reason("DXR_LEIA_SR_API=v1 (forced)");
			return;
		}
		if (_stricmp(env, "v2") == 0) {
#ifdef DXR_LEIA_HAS_SR_V2
			char ver[128] = {0};
			if (v2_runtime_usable(ver, sizeof(ver))) {
				g_api = LEIA_SR_API_V2;
				set_reason("DXR_LEIA_SR_API=v2 (forced), runtime %s", ver);
			} else {
				// Forced and unavailable is a bad state to paper over: the
				// operator asked for v2 and is about to silently measure v1.
				g_api = LEIA_SR_API_V1;
				set_reason("DXR_LEIA_SR_API=v2 FORCED BUT UNAVAILABLE (%s) - using v1", ver);
				U_LOG_E("SR API: v2 was forced but is unusable (%s). Falling back to v1 - "
				        "any A/B result from this run is NOT a v2 result.",
				        ver);
			}
#else
			g_api = LEIA_SR_API_V1;
			set_reason("DXR_LEIA_SR_API=v2 FORCED but plug-in built without v2 SDK - using v1");
			U_LOG_E("SR API: v2 was forced but this plug-in was built without the v2 SDK. "
			        "Falling back to v1 - any A/B result from this run is NOT a v2 result.");
#endif
			return;
		}
		U_LOG_W("SR API: DXR_LEIA_SR_API='%s' unrecognised (want v1|v2|auto) - resolving automatically", env);
	}

	// (1) Automatic. Prefer v2 when the runtime is actually there.
#ifdef DXR_LEIA_HAS_SR_V2
	char ver[128] = {0};
	if (v2_runtime_usable(ver, sizeof(ver))) {
		g_api = LEIA_SR_API_V2;
		set_reason("v2 runtime available (%s)", ver);
		return;
	}
	g_api = LEIA_SR_API_V1;
	set_reason("v2 runtime unavailable (%s) - SR Platform predates the C99 API", ver);
#else
	g_api = LEIA_SR_API_V1;
	set_reason("built without the v2 SDK (DXR_LEIA_HAS_SR_V2 undefined)");
#endif
}

} // namespace

extern "C" enum leia_sr_api
leia_sr_api_selected(void)
{
	std::call_once(g_once, [] {
		resolve_once();
		// Logged exactly once, at WARN so it survives the default filter. The
		// whole point of this layer is that "which path is live?" must never be
		// a question you answer by guessing.
		U_LOG_W("SR API: using %s - %s", g_api == LEIA_SR_API_V2 ? "v2 (C99)" : "v1 (legacy C++)", g_reason);
	});
	return g_api;
}

extern "C" const char *
leia_sr_api_reason(void)
{
	(void)leia_sr_api_selected(); // ensure resolved
	return g_reason;
}

extern "C" bool
leia_sr_api_tracking_loss_mode_available(void)
{
	return leia_sr_api_selected() == LEIA_SR_API_V2 && g_loss_mode;
}
