// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  One process-wide lock around the SR calls that create, query or
 *         destroy SR objects (#661).
 * @ingroup drv_leia
 *
 * The SR SDK reloads a process-wide weaving configuration from inside
 * `srCreateInstance` (`SRContext` construction), `srGetRuntimeCapabilities`
 * (`getPrimaryActiveSRDisplay` -> `reconfigureWeaver`) and weaver / display
 * creation, and that reload has no lock spanning SR contexts. The plug-in
 * makes those calls from several threads at once: the async weaver-create
 * worker, the async reaper, the display-enumeration poll and the render
 * thread. Two of them overlapping frees the same strings twice: a full
 * page-heap run stopped on exactly that `free` (#661), and the same race is the
 * likeliest cause of the abort and heap-corruption service crashes seen after
 * repeated 2D/3D flips.
 *
 * The SR-side fix belongs to the vendor. This lock is the plug-in's second line
 * of defence, so an installed SR Platform without that fix cannot take the
 * service down.
 *
 * Rules that keep it deadlock-free:
 * - It wraps ONE SR call at a time: `leia_sr_serialized([&] { return srX(...); })`.
 *   Never hold it across a wait, a retry sleep or plug-in code.
 * - Nothing taken inside it: SR callbacks (system monitor, eye tracker) take
 *   only their own mutex and never call a serialized SR function, so a
 *   `srDestroy*` that waits for an in-flight callback cannot wait on us.
 * - It is recursive, so a nested wrapper on the same thread is harmless.
 *
 * Per-frame calls (weave, lens enable/disable, predicted eyes) are NOT wrapped:
 * they are not on the config-reload path and must not wait behind a create.
 *
 * Kill switch: `DXR_LEIA_SR_SERIALIZE=0` in the hosting process's environment
 * (for the service: the service's own environment) turns the lock off; read
 * once per process.
 */

#pragma once

#include <cstdlib>
#include <cstring>
#include <mutex>

namespace leia_sr_serialize_detail {

//! The lock, or nullptr when the kill switch turned it off.
inline std::recursive_mutex *
mutex_if_enabled()
{
	static std::recursive_mutex m;
	static const bool enabled = [] {
		const char *e = std::getenv("DXR_LEIA_SR_SERIALIZE");
		return !(e != nullptr && std::strcmp(e, "0") == 0);
	}();
	return enabled ? &m : nullptr;
}

} // namespace leia_sr_serialize_detail

//! Run @p f (one SR create / query / destroy call) under the process-wide SR
//! lifecycle lock; see the file comment. Exceptions propagate; the lock is
//! released either way.
template <typename F>
inline auto
leia_sr_serialized(F &&f) -> decltype(f())
{
	std::recursive_mutex *m = leia_sr_serialize_detail::mutex_if_enabled();
	if (m == nullptr) {
		return f();
	}
	std::lock_guard<std::recursive_mutex> g(*m);
	return f();
}
