// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Platform-neutral half of the Android stereo camera source: parse the
 *         OEM factory stereo-calibration block a Leia tablet publishes in its
 *         camera characteristics, and convert it to the runtime's RAW
 *         calibration for a given stream size.
 *
 * No Android, CNSDK or runtime dependency, so it is host-tested
 * (tests/test_stereo_camera_android_calib.c, Linux CI) like
 * ../drv_leia/leia_stereo_camera_parse.c. Layout: docs/android-stereo-camera.md.
 *
 * @ingroup drv_leia_android
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! One lens of the factory block, at the sensor's full active array.
struct leia_scam_lens
{
	double fx, fy, cx, cy;
	//! OpenCV order: k1 k2 p1 p2 k3 k4 k5 k6 (RADTAN8).
	double d[8];
};

/*!
 * The factory block as stored. "main" is the lens whose characteristics
 * carry the block (the one the vendor tracking service uses); R and T map
 * main-camera points into the other ("sub") lens: x_sub = R * x_main + T
 * (OpenCV stereoCalibrate with camera 1 = main), T in mm.
 */
struct leia_scam_factory_calib
{
	struct leia_scam_lens main, sub;
	double R[3][3];
	double T[3];
};

//! Smallest block the parser accepts (leading byte + main + sub + R + T).
#define LEIA_SCAM_FACTORY_BLOCK_MIN_BYTES 353u

/*!
 * Parse the block (byte 0 is ignored: it differs per device). Returns false
 * when it is too short or holds values no real calibration can have (non-finite,
 * non-positive focal length, a rotation that is not close to orthonormal, a
 * baseline outside 1..200 mm).
 */
bool
leia_scam_factory_calib_parse(const uint8_t *bytes, size_t len, struct leia_scam_factory_calib *out);

/*!
 * The RAW calibration the runtime wants, for ONE stream size, already in the
 * SBS order the plug-in publishes (left eye = the lens on the camera's own
 * left, spec §4).
 */
struct leia_scam_stream_calib
{
	uint32_t width, height; //!< per published eye, after the rotation
	double k[2][4];        //!< fx fy cx cy per eye, pixels at width x height
	double d[2][8];        //!< RADTAN8 per eye
	double R_rl[3][3];     //!< x_right = R_rl * x_left + T_rl
	double T_rl_mm[3];
	//! true = the SBS left eye is the factory "sub" lens, right = "main".
	bool left_is_sub;
};

/*!
 * Rescale the block from the full active array (@p array_w x @p array_h) to
 * the per-eye output the plug-in publishes, in two steps that mirror the
 * pipeline:
 *  1. array -> capture (@p cap_w x @p cap_h): the HAL produces a stream of a
 *     different aspect from the largest centred region of the array with the
 *     stream's aspect (scale to the width and crop rows when the stream is
 *     wider, scale to the height and crop columns when it is narrower);
 *  2. capture -> output (@p width x @p height): the plug-in's own centre crop,
 *     at even offsets (pack_eye).
 * @p cap_w / @p cap_h 0 = the output is captured directly (step 2 is a no-op).
 * Step 1 is pixel-centre aware (c' = (c - offset + 1/2) s - 1/2, pixel centres
 * at integer coordinates like the block's OpenCV numbers), so it composes
 * exactly with the runtime's per-mode rule (XR_DXR_stereo_camera v8 §5.5);
 * before v8 it was c' = c s, (s - 1) / 2 px off (-0.35 px on the tablets).
 * Then orient the pair: the lens whose centre lies at -x of the other (the
 * camera's own left) becomes the left eye.
 *
 * The two steps matter on a sensor that is not 4:3: a phone-class panel's
 * 4576x3168 array captured at 1280x960 and cropped to 1280x720 differs from
 * "1280x720 straight from the array" by 8 % in focal length and ~53 px in the
 * principal point.
 *
 * Last, @p rot_cw (0, 90, 180 or 270) turns each eye clockwise by that angle
 * AFTER the crop, as pack_eye does: the published eye is then @p height x
 * @p width for 90 / 270, and the intrinsics, the tangential distortion, R and T
 * are turned with it (x' = Q x for both lenses, R' = Q R Q^T, T' = Q T). The
 * eye order is decided on the turned geometry. A lens pair whose baseline lies
 * along the sensor's y axis (a phone held upright) is published this way, so
 * that the runtime's rectifier sees a side-by-side pair.
 *
 * The rotation is the last step, so it applies to whatever R / T the caller
 * put in @p f (the factory block, or a later recalibration of R).
 */
bool
leia_scam_stream_calib_from_factory(const struct leia_scam_factory_calib *f,
                                    uint32_t array_w,
                                    uint32_t array_h,
                                    uint32_t cap_w,
                                    uint32_t cap_h,
                                    uint32_t width,
                                    uint32_t height,
                                    uint32_t rot_cw,
                                    struct leia_scam_stream_calib *out);

/*!
 * true when the block's baseline lies along the sensor's y axis (|T.y| >
 * |T.x|): the pair is stacked vertically in the sensor frame and must be
 * published turned by 90 or 270 degrees.
 */
bool
leia_scam_factory_is_vertical(const struct leia_scam_factory_calib *f);

/*!
 * Re-read the block's extrinsics in the opposite convention: R <- R^T,
 * T <- -R^T T. A block written as x_main = R * x_sub + T (the "sub" lens as
 * stereoCalibrate's first camera) becomes the x_sub = R * x_main + T this file
 * assumes. Applying it twice is the identity. Intrinsics are untouched.
 */
void
leia_scam_factory_swap_convention(struct leia_scam_factory_calib *f);

/*!
 * Which side of the main lens the sub lens sits on along the PUBLISHED x axis,
 * from the HAL's own lens poses (ACAMERA_LENS_POSE_TRANSLATION of each
 * physical lens, @p main_t / @p sub_t). Those are in the Android sensor
 * coordinate axes: x right, y up, z out of the screen, the device in its
 * natural orientation, as the user sees it. Only the difference of the two is
 * used, so either pose reference (primary camera or gyroscope) works.
 *
 * The device-frame offset d = sub - main is taken to the upright camera image
 * (x' = d.x for a rear lens, -d.x for a front one, which sees the user from
 * the other side; y' = -d.y because image y points down), then by
 * (@p rot_cw - @p sensor_orientation) clockwise: the published frame is the
 * sensor image turned by @p rot_cw, and the sensor image is the upright image
 * turned back by @p sensor_orientation.
 *
 * The poses decide only when they MEASURE this pair: the length of sub - main
 * must be within LEIA_SCAM_POSE_BASELINE_TOL of @p baseline_mm, the
 * calibrated baseline (|T| of the block or record being oriented). A HAL can
 * publish poses that are not this pair's geometry (an Android 12 tablet's
 * front pair: lens 1 at (1.1, -10.0, 0) mm of lens 3, 10.1 mm against a
 * calibrated 15.0 mm, and on the wrong side: trusting them inverted the
 * depth). Such poses decide nothing and the block keeps its own order.
 *
 * Returns +1 when the sub lens is at +x (main is then the camera's own left,
 * the SBS left eye), -1 when it is at -x, and 0 when the poses decide nothing:
 * a sensor orientation that is not a multiple of 90, a baseline outside
 * 1..200 mm (both lenses at the origin is the usual "not published"), no
 * calibrated baseline, a length that does not match it, or an offset less
 * than ~45 degrees from the published x axis. @p ev (may be NULL) receives
 * the inputs and the reason, for the log.
 */
#define LEIA_SCAM_POSE_BASELINE_TOL 0.15

enum leia_scam_pose_why
{
	LEIA_SCAM_POSE_DECIDES = 0,
	LEIA_SCAM_POSE_BAD_INPUT,     //!< no poses / orientation / baseline to work with
	LEIA_SCAM_POSE_NOT_PUBLISHED, //!< |sub - main| outside 1..200 mm (both at the origin)
	LEIA_SCAM_POSE_LENGTH,        //!< |sub - main| is not the calibrated baseline
	LEIA_SCAM_POSE_OFF_AXIS,      //!< more than 45 deg from the published x axis
};

struct leia_scam_pose_eval
{
	//! sub - main in the published frame (x right, y down), mm.
	double offset_mm[2];
	//! |sub - main| in 3D, mm, and as a fraction of the calibrated baseline.
	double length_mm, ratio;
	//! Clockwise turn applied after the upright-image step: rot_cw - sensor_orientation, 0..270.
	int32_t turn_deg;
	//! +1 / -1 / 0 as returned.
	int side;
	enum leia_scam_pose_why why;
};

int
leia_scam_pose_sub_side(const double main_t[3],
                        const double sub_t[3],
                        bool front,
                        int32_t sensor_orientation,
                        uint32_t rot_cw,
                        double baseline_mm,
                        struct leia_scam_pose_eval *ev);

//! One sensor readout mode: its output size and its frame rate.
struct leia_scam_sensor_mode
{
	uint32_t w, h, fps;
};

/*!
 * Parse a vendor sensor-mode table as int32 [count, fields, w, h, fps, ...]
 * (Qualcomm HALs publish one: "org.quic.camera2.sensormode.info.SensorModeTable",
 * e.g. [2, 3, 4192, 3144, 30, 2288, 1284, 90]). Fields beyond the third are
 * skipped. Returns the number of modes written (at most @p cap), 0 when the
 * table is malformed.
 */
size_t
leia_scam_parse_sensor_modes(const int32_t *v, size_t n, struct leia_scam_sensor_mode *out, size_t cap);

/*!
 * The width, in active-array pixels, of the field a @p sw x @p sh stream sees
 * when the HAL serves it at @p fps: the largest mode (by area) that runs at
 * @p fps or faster (else the fastest mode) covers the array at the largest
 * integer bin k with k * mode <= array (a 2288x1284 mode of a 4576x3168 array
 * is 2x2-binned 4576x2568), and the stream is the largest centred region of
 * its aspect within that. 0 when there are no modes.
 */
double
leia_scam_stream_field_width(uint32_t array_w,
                             uint32_t array_h,
                             const struct leia_scam_sensor_mode *modes,
                             size_t n,
                             uint32_t fps,
                             uint32_t sw,
                             uint32_t sh);

/*!
 * How much wider our tracking frame's field is than the head tracker's own
 * capture: field(our stream at @p our_fps) / field(@p trk_w x @p trk_h at
 * @p trk_fps). 0 when the modes do not tell (no table). On a phone-class
 * front lens, our 1280x960@30 (mode 4192x3144) against the tracker's
 * 640x480@90 (mode 2288x1284 = 4576x2568 binned, 4:3 cut 3424 wide) gives
 * 4192 / 3424 = 1.224.
 */
double
leia_scam_track_fov_ratio(uint32_t array_w,
                          uint32_t array_h,
                          const struct leia_scam_sensor_mode *modes,
                          size_t n,
                          uint32_t our_w,
                          uint32_t our_h,
                          uint32_t our_fps,
                          uint32_t trk_w,
                          uint32_t trk_h,
                          uint32_t trk_fps);

/*!
 * The tracker's configured intrinsics (@p fx @p fy @p ppx @p ppy at
 * @p cfg_w x @p cfg_h, its own capture) re-expressed for our @p w x @p h
 * frame whose field is @p ratio times wider, both centred on the same
 * optical axis: f' = f * (w / cfg_w) / ratio, pp' = centre + (pp - cfg
 * centre) * (w / cfg_w) / ratio. Distortion is in normalised coordinates and
 * carries over unchanged. Returns false on a degenerate input.
 */
bool
leia_scam_track_intrinsics_from_config(double fx,
                                       double fy,
                                       double ppx,
                                       double ppy,
                                       uint32_t cfg_w,
                                       uint32_t cfg_h,
                                       double ratio,
                                       uint32_t w,
                                       uint32_t h,
                                       double out[4]);

/*!
 * Make the block agree with the HAL's lens poses: when
 * leia_scam_pose_sub_side() decides and the block, read in this file's
 * convention and turned by @p rot_cw, puts the sub lens on the other side,
 * swap the block's convention (leia_scam_factory_swap_convention) in place.
 * The calibrated baseline the poses must reproduce is the block's |T|.
 * Returns 1 when it swapped, 0 when the poses agree, -1 when the poses decide
 * nothing (the block is then left as it is). @p ev (may be NULL) receives the
 * pose evaluation; @p block_side (may be NULL) the side the block alone puts
 * the sub lens on along the published x axis (+1 / -1).
 */
int
leia_scam_factory_orient_by_pose(struct leia_scam_factory_calib *f,
                                 const double main_t[3],
                                 const double sub_t[3],
                                 bool front,
                                 int32_t sensor_orientation,
                                 uint32_t rot_cw,
                                 struct leia_scam_pose_eval *ev,
                                 int *block_side);

/*!
 * The size the factory block's intrinsics are expressed at. Usually the
 * active array; on some modules a listed output size instead (a phone-class
 * module's block centres on its largest 4:3 output 4192x3144, not on its
 * 4576x3168 array). Rule: keep the array unless both lenses' principal points
 * sit more than 3 % (of the width / height) off its centre AND one of the
 * @p n candidate sizes (@p sizes = w0 h0 w1 h1 ..., no larger than the array,
 * at least half its width) has them within 1 %; then the closest candidate
 * wins. Writes the array size when nothing better fits. Returns the
 * worst-lens relative offset of the choice.
 */
double
leia_scam_pick_calib_reference(const struct leia_scam_factory_calib *f,
                               uint32_t array_w,
                               uint32_t array_h,
                               const uint32_t *sizes,
                               size_t n,
                               uint32_t *out_w,
                               uint32_t *out_h);

/*!
 * Re-express the block's intrinsics, given at @p ref_w x @p ref_h, at the
 * active array: the inverse of the HAL's array -> stream step (largest centred
 * region of the stream's aspect, scaled). A reference of the array's aspect
 * (within 1 %, e.g. 3264x2448 on a 3280x2464 array) is the whole array scaled
 * per axis: x by the width ratio, y by the height ratio, pixel-centre aware. A
 * no-op when the reference is the array. R, T and distortion are unchanged.
 */
void
leia_scam_factory_to_array(const struct leia_scam_factory_calib *f,
                           uint32_t ref_w,
                           uint32_t ref_h,
                           uint32_t array_w,
                           uint32_t array_h,
                           struct leia_scam_factory_calib *out);

/*!
 * One lens's intrinsics rescaled to a stream (same crop rule as above): what
 * the vendor's in-app face tracker needs for the lens it is fed.
 */
void
leia_scam_lens_for_stream(const struct leia_scam_lens *l,
                          uint32_t array_w,
                          uint32_t array_h,
                          uint32_t width,
                          uint32_t height,
                          struct leia_scam_lens *out);

/*!
 * The published frame's orientation (runtime XR_DXR_stereo_camera v7): the
 * clockwise turn that makes the frame upright in the device's natural
 * orientation, Camera2 SENSOR_ORIENTATION semantics, once each eye was turned
 * by @p rot clockwise. That is (sensor orientation - rot) mod 360: unturned
 * tablet frames keep their sensor's 270 (front) / 90 (rear); a phone-class
 * pair turned by its sensor's 270 reports 0. -1 when the sensor orientation
 * is not known (@p have_sensor_orientation false) or is not a multiple of 90,
 * or @p rot is not one of 0 / 90 / 180 / 270.
 */
int32_t
leia_scam_frame_orientation_deg(bool have_sensor_orientation, int32_t sensor_orientation, uint32_t rot);

//! |T| in mm.
double
leia_scam_factory_baseline_mm(const struct leia_scam_factory_calib *f);

//! FNV-1a 64 of the block: a stable per-device key that exports nothing.
uint64_t
leia_scam_block_hash(const uint8_t *bytes, size_t len);

/*
 *
 * Factory-block read retry (#505). The block is read over JNI, which needs the
 * host's JavaVM + Context (leia_cnsdk_get_jni). The runtime's camera manager
 * can enumerate before the host has published them; an empty read made then
 * says nothing about the block, so it must never be cached as "absent".
 *
 */

//! Outcome of reading the block for one pair (logical id + its lenses).
enum leia_scam_block_read
{
	//! Bytes were read.
	LEIA_SCAM_BLOCK_READ_FOUND = 0,
	//! JNI worked and every characteristics read listed its keys: no block.
	LEIA_SCAM_BLOCK_READ_ABSENT = 1,
	//! No JavaVM / Context from the host yet: not readable, says nothing.
	LEIA_SCAM_BLOCK_READ_NO_JNI = 2,
	//! JNI was there but a characteristics call threw or returned null.
	LEIA_SCAM_BLOCK_READ_FAILED = 3,
	//! The process lacks android.permission.CAMERA: the camera service then
	//! strips the permission-gated vendor keys from the characteristics, so
	//! the keys list without the block although the HAL publishes it (#505,
	//! measured on a nubia Pad 3D II after a fresh runtime install).
	LEIA_SCAM_BLOCK_READ_NO_PERMISSION = 4,
};

/*!
 * One pair's verdict from the reads of its logical id and lenses: FOUND if
 * any read found the block; else NO_JNI if any read had no JNI; else
 * NO_PERMISSION if any lacked the camera permission; else FAILED if any
 * failed; ABSENT only when every read succeeded and none found it (and when
 * @p n is 0).
 */
enum leia_scam_block_read
leia_scam_block_read_combine(const enum leia_scam_block_read *reads, size_t n);

//! What to do with a pair after a read (leia_scam_block_retry_step).
enum leia_scam_block_verdict
{
	//! Not readable yet: keep the pair unlisted, read again from next_ns.
	LEIA_SCAM_BLOCK_PENDING = 0,
	//! The block was read.
	LEIA_SCAM_BLOCK_HAVE = 1,
	//! A successful read found no block: final, raw only.
	LEIA_SCAM_BLOCK_NONE = 2,
	//! Never readable within the bounds: final, raw only.
	LEIA_SCAM_BLOCK_GAVE_UP = 3,
};

//! Retry period while a pair is pending.
#define LEIA_SCAM_BLOCK_RETRY_PERIOD_NS (500ll * 1000 * 1000)
//! How long to wait for the host's JNI context, from the first read.
#define LEIA_SCAM_BLOCK_NO_JNI_LIMIT_NS (30000ll * 1000 * 1000)
//! Failed reads WITH a JNI context before giving up.
#define LEIA_SCAM_BLOCK_MAX_FAILED 3u

struct leia_scam_block_retry
{
	int64_t first_ns;  //!< time of the first read (valid when attempts > 0)
	int64_t next_ns;   //!< no read before this while pending
	uint32_t attempts; //!< reads made
	uint32_t failed;   //!< FAILED reads (JNI there)
	bool jni_seen;     //!< some read had a JNI context
	enum leia_scam_block_verdict verdict;
};

//! Is a read due at @p now_ns? Only while pending (a fresh struct is due at once).
bool
leia_scam_block_retry_due(const struct leia_scam_block_retry *st, int64_t now_ns);

/*!
 * Fold one read made at @p now_ns into @p st and return the new verdict.
 * FOUND -> HAVE and ABSENT -> NONE at once; NO_JNI stays PENDING until
 * LEIA_SCAM_BLOCK_NO_JNI_LIMIT_NS after the first read; FAILED stays PENDING
 * for LEIA_SCAM_BLOCK_MAX_FAILED reads; NO_PERMISSION stays PENDING with no
 * bound (the grant can come at any time, and the check is cheap). A final
 * verdict never changes.
 */
enum leia_scam_block_verdict
leia_scam_block_retry_step(struct leia_scam_block_retry *st, enum leia_scam_block_read r, int64_t now_ns);

#ifdef __cplusplus
}
#endif
