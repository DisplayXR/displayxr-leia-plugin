// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Which quarter turn the head-roll fallback of the eye pair needs.
 *
 * The eye pair's last fallback (the "listener_roll" tier of
 * leia_cnsdk_get_primary_eyes) builds a nominal interpupillary vector from the
 * face detector's head roll and lays it in DISPLAY space, assuming that roll is
 * already relative to the display as held. That was measured on a tablet held
 * in landscape. On a portrait-natural phone held in portrait the same roll reads
 * about a quarter turn off for a level head (-87 deg), so this tier puts the
 * eyes one above the other while the measured tiers put them side by side, and
 * the eye pair flips between the two whenever the measured tiers miss a frame.
 *
 * The fix measures the offset instead of assuming it: whenever a MEASURED eye
 * pair is served (look-around, non-predicted, held, or the listener's own eye
 * points), its display roll is compared with the detector roll of the same
 * moment. The difference, rounded to a quarter turn, is latched after a few
 * agreeing samples and applied to the fallback until the display orientation
 * changes (the offset is per orientation). Until then the fallback keeps its
 * old behaviour (offset 0).
 *
 * Only clear samples count: the measured pair must be near level (a tilted or
 * moving head, e.g. the phone being handled, gives a detector roll and a
 * measured roll that disagree by an arbitrary angle), and the difference must
 * sit near a quarter turn (a difference like 28.5 deg says nothing). Once
 * latched, the offset changes only after many consecutive clear contrary
 * samples: on a portrait phone a restarted session being handled latched
 * 1 -> 0 -> 1 within 18 s from samples such as "measured -32.0 deg, detector
 * -60.5 deg", and each wrong latch made an app drop 3D.
 *
 * No Android, CNSDK or runtime dependency: host-tested
 * (tests/test_roll_frame.c, Linux CI).
 *
 * @ingroup drv_leia_android
 */

#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Agreeing clear samples needed before the FIRST quarter turn of an
//! orientation is latched.
#define LEIA_ROLL_FRAME_SAMPLES 3

/*!
 * Consecutive clear samples that agree with each other and contradict the
 * latched quarter turn needed to change it. A clear sample agreeing with the
 * latch restarts the count; an unclear one leaves it as is. Re-latching is an
 * unusual event (the detector's frame does not change within an orientation),
 * so it needs clear evidence.
 */
#define LEIA_ROLL_FRAME_RELATCH_SAMPLES 10

/*!
 * A sample is clear only when the measured pair's display roll is within this
 * many degrees of level: the offset is learnt from a level head, where both the
 * measured tier and the detector are at their most reliable.
 */
#define LEIA_ROLL_FRAME_LEVEL_DEG 15.0f

/*!
 * A sample is clear only when detector roll minus measured roll is within this
 * many degrees of a multiple of 90 deg. Anything nearer 45 deg is ambiguous.
 */
#define LEIA_ROLL_FRAME_TOLERANCE_DEG 20.0f

struct leia_roll_frame
{
	int steps;     //!< display orientation steps the state belongs to (-1 = none yet)
	int quarter;   //!< latched quarter turns (0..3) to add to the detector roll
	bool latched;  //!< quarter is measured for @ref steps
	int candidate; //!< quarter the current run of clear samples agrees on
	int run;       //!< length of that run (after a latch: contrary samples only)
};

//! A fresh state: nothing measured, the fallback keeps its roll unchanged.
void
leia_roll_frame_init(struct leia_roll_frame *f);

/*!
 * One measured sample: @p measured_rad is the display roll of a measured eye
 * pair (atan2 of right minus left), @p detector_rad the fallback's roll for the
 * same moment (sign already applied), @p steps the display orientation steps.
 * Unclear samples (see @ref LEIA_ROLL_FRAME_LEVEL_DEG and
 * @ref LEIA_ROLL_FRAME_TOLERANCE_DEG) are ignored. Returns true when this sample
 * latched a (new) quarter turn.
 */
bool
leia_roll_frame_observe(struct leia_roll_frame *f, float measured_rad, float detector_rad, int steps);

//! The roll the fallback should use for @p detector_rad in orientation @p steps.
float
leia_roll_frame_apply(const struct leia_roll_frame *f, float detector_rad, int steps);

#ifdef __cplusplus
}
#endif
