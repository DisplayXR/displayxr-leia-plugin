// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Hold a camera open back while the platform would refuse it.
 *
 * The stereo camera is opened from the runtime's service process, whose camera
 * access is "only while in use": the platform allows it only once it has
 * applied a foreground state with the camera capability to the runtime's uid,
 * and it can apply that seconds after the consumer's app came forward. An
 * openCamera in that window is refused, and a refused open is not free here:
 * each one is a round trip to the camera service, and the retry loop around
 * it hands the tracking camera over and back.
 *
 * A runtime that carries the host slot `android_camera_access` answers "may
 * this process open a camera now?" without touching the camera service. This
 * is the decision around that answer: hold the open while the answer is
 * WAITING, for at most LEIA_CAG_BUDGET_NS, then open whatever the answer (the
 * retry loop takes over, exactly as without the slot). If an open gets through
 * while the answer still said WAITING, the answer is not trusted again.
 *
 * No Android, vendor SDK or runtime dependency: host-tested
 * (tests/test_camera_access_gate.c, Linux CI).
 *
 * @ingroup drv_leia_android
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The host's answers. The values are the runtime's
 * XRT_PLUGIN_ANDROID_CAMERA_ACCESS_* (xrt/xrt_plugin.h), repeated here so this
 * file builds against a runtime header that predates them; the plug-in checks
 * they agree where it has both.
 */
#define LEIA_CAG_UNKNOWN 0 //!< no slot, or the host cannot answer
#define LEIA_CAG_ALLOWED 1 //!< an open would be let through
#define LEIA_CAG_WAITING 2 //!< an open would be refused now; it may lift
#define LEIA_CAG_DENIED 3  //!< refused for good (permission / app-op)

/*!
 * The longest an open is held back. Longer than the platform's default settle
 * time for a uid state (5 s), well inside the watchdog's give-up time (15 s),
 * which keeps running while the open is held.
 */
#define LEIA_CAG_BUDGET_NS (8000LL * 1000 * 1000)

enum leia_cag_action
{
	LEIA_CAG_OPEN = 0, //!< go on and open
	LEIA_CAG_HOLD,     //!< do not open now; ask again shortly
};

//! What just happened, for the caller's one-off log lines.
enum leia_cag_event
{
	LEIA_CAG_EVENT_NONE = 0,
	LEIA_CAG_EVENT_HOLD_BEGAN,   //!< first WAITING of a hold
	LEIA_CAG_EVENT_LIFTED,       //!< the answer left WAITING during a hold
	LEIA_CAG_EVENT_BUDGET_SPENT, //!< still WAITING after the budget: opening anyway
};

struct leia_cag
{
	int64_t hold_start_ns; //!< 0 = not holding
	uint32_t checks;       //!< answers read during this hold
	uint32_t held_checks;  //!< answers read during the hold that just ended (LIFTED / BUDGET_SPENT), the last one included
	bool spent;            //!< the budget ran out while WAITING: open despite it
	bool distrust;         //!< an open got through while WAITING: never hold again
};

//! A new camera object: nothing held, the answer trusted.
void
leia_cag_reset(struct leia_cag *g);

/*!
 * Before an open attempt, with the host's @p answer read just now.
 *
 * @param[out] out_event   what changed (never NULL)
 * @param[out] out_held_ns for LIFTED and BUDGET_SPENT, how long the open was
 *                         held (never NULL); held_checks then says how many
 *                         answers were read during it
 */
enum leia_cag_action
leia_cag_before_open(struct leia_cag *g,
                     int answer,
                     int64_t now_ns,
                     enum leia_cag_event *out_event,
                     int64_t *out_held_ns);

/*!
 * After an open attempt that leia_cag_before_open let through with
 * @p answer_before. Returns true when this result is what made the answer
 * distrusted (the open succeeded although the answer was WAITING), once.
 */
bool
leia_cag_after_open(struct leia_cag *g, bool opened, int answer_before);

#ifdef __cplusplus
}
#endif
