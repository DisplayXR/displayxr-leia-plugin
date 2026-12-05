// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Android stereo camera source. See the header for the contract and
 *         knobs; docs/android-stereo-camera.md for the design and the device
 *         results it rests on.
 *
 * Shape: ONE YUV_420_888 stream per physical lens of the logical pair, at the
 * sensor's 4:3 aspect (1280x960 for a 1280x720 eye), and nothing else:
 *
 *   logical pair ──┬─ main lens: 1280x960 YUV ─┬─ centre 1280x720 crop -> SBS eye
 *                  │                           └─ 2x2 box -> 640x480 Y8 -> CNSDK in-app tracking
 *                  └─ sub lens:  1280x960 YUV ──── centre 1280x720 crop -> SBS eye
 *
 * Why this and not the vendor camera app's shape (GPU eye streams + a third
 * 640x480 YUV stream on one lens): a CPU NV12 path needs CPU-readable eyes, the
 * NDK refuses a CPU-readable PRIVATE reader (AImageReader_newWithUsage ->
 * AMEDIA_ERROR_INVALID_PARAMETER, measured), and two YUV outputs on one lens
 * abort this HAL (measured in the A0 probe). The 4:3 capture keeps the tracking
 * frame at the full sensor field of view, i.e. exactly what the vendor tracking
 * service itself feeds its detector, with the same intrinsics. A GPU path
 * (PRIVATE eyes, AHardwareBuffer transport) is the A4 performance phase.
 *
 * Spec v8 (runtime #2803) adds, on the rear pair only: one further YUV
 * stream capture (1920x1440 by default; a mode switch to it is a session
 * reconfigure) and one JPEG still output per lens in every session (a still is
 * one request on the running session, decoded here). Still ONE YUV output per
 * lens. The front pair keeps exactly the shape above. Design and the stage 0
 * numbers: docs/android-stereo-camera.md, "Capture modes, controls and stills".
 *
 * - The two eyes arrive on the image readers' own threads with identical
 *   sensor timestamps; the second of a pair packs both into one SBS NV12
 *   buffer (one copy), publishes it latest-wins, and wakes wait_frame.
 * - The tracking frame is never processed on a camera thread: the pack step
 *   writes it into a latest-frame slot and a feeder thread hands it to CNSDK
 *   (detection runs on the caller's thread and can block for 500 ms when no
 *   face is in view). Stale frames are dropped, never queued.
 * - The main lens is the one whose characteristics carry the factory block,
 *   which is also the lens the vendor tracking service tracks from, so the
 *   in-app tracker sees the same camera pose and intrinsics.
 * - Timestamps: the sensor clock is BOOTTIME (timestamp source REALTIME);
 *   published frames are converted to CLOCK_MONOTONIC per frame, CNSDK gets
 *   BOOTTIME (its "system" timestamp space).
 * - Watchdog: a pair that stops for kStallNs is treated like a device error
 *   (the HAL's silent-stall recovery reports nothing): the session is torn
 *   down and reopened with back-off, wait_frame reports SUSPENDED meanwhile and
 *   ERROR when the device stays gone. Losing the device right after opening
 *   it twice in a row is also terminal: that is a HAL failing the open, and
 *   reopening into it only crashes it again.
 * - The pair is opened only once the camera service reports both lenses free,
 *   after tracking has been handed in-app (so the tracking service has
 *   released its lens), never by evicting a client that still streams one.
 *
 * @ingroup drv_leia_android
 */

#include "leia_stereo_camera_android.h"

#ifdef XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA

/*
 * A camera that does not say how its frame is turned is wrong on a
 * portrait-natural phone: the consumer guesses the turn, mis-rotates the pair
 * and drops to one eye. The field and this macro first ship in runtime v2.58.1
 * (XR_DXR_stereo_camera v7). Before this guard an older runtime pin compiled
 * the field OUT silently and release builds reported UNKNOWN while every dev
 * build (against runtime main) reported the real turn. Fail the build instead:
 * this only constrains the headers we compile against, not the runtimes the
 * .so loads into (the info struct is struct_size-gated).
 */
#ifndef XRT_PLUGIN_STEREO_CAMERA_INFO_HAS_FRAME_ORIENTATION
#error "runtime headers predate XRT_PLUGIN_STEREO_CAMERA_INFO_HAS_FRAME_ORIENTATION: raise DXR_RUNTIME_GIT_TAG_ANDROID to v2.58.1 or newer"
#endif

#include "leia_camera_access_gate.h"
#include "leia_gyro_android.h"
#include "leia_scam_frame_motion.h"
#include "leia_scam_gap_engine.h"
#include "leia_scam_separate.h"
#include "leia_stereo_camera_android_calib.h"
#include "leia_stereo_camera_android_gpu.h"
#include "leia_stereo_camera_android_modes.h"
#include "leia_stereo_camera_android_pack.h"
#include "leia_stereo_camera_android_rec.h"
#include "leia_stereo_camera_android_relock.h"
#include "leia_stereo_camera_android_still.h"
#include "leia_stereo_camera_android_user_calib.h"
#include "leia_display_config_android.h"
#include "leia_tracking_feed_stats.h"
#include "leia_track_stamp_policy.h"
#include "leia_cnsdk.h"

#include <camera/NdkCameraCaptureSession.h>
#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraMetadata.h>
#include <camera/NdkCaptureRequest.h>
#include <android/hardware_buffer.h>
#include <android/imagedecoder.h>
#include <dlfcn.h>
#include <jni.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <dlfcn.h>

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <new>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

/*
 * Spec v8 (capture modes, controls, stills): each slot group is compiled only
 * when the runtime headers announce it, like every earlier appended field, so
 * the plug-in still builds against an older (pre-v8) runtime and behaves
 * exactly as before there. LEIA_SCAM_V8 = any of them.
 */
#if defined(XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_MODES) || defined(XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_CONTROLS) ||   \
    defined(XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_STILL)
#define LEIA_SCAM_V8 1
#endif

/*
 * Spec v9 (GPU frames, §5.10 / §9c): the four slots are compiled only when the
 * runtime headers announce them. Everything else of GPU delivery is compiled in
 * every build and stays dead without them: a camera opens in CPU delivery and
 * only stereo_camera_set_delivery can leave it.
 */
#ifdef XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_GPU_FRAMES
#define LEIA_SCAM_GPU 1
#endif

#ifdef LEIA_SCAM_HARNESS
#include <android/log.h>
#define SCAM_LOG_W(...) __android_log_print(ANDROID_LOG_WARN, "DXRSCAM", __VA_ARGS__)
#define SCAM_LOG_I(...) __android_log_print(ANDROID_LOG_INFO, "DXRSCAM", __VA_ARGS__)
#else
#include "util/u_logging.h"
#define SCAM_LOG_W(...) U_LOG_W(__VA_ARGS__)
#define SCAM_LOG_I(...) U_LOG_I(__VA_ARGS__)
#endif

namespace {

constexpr int64_t kNsPerMs = 1000000;
constexpr int64_t kStallNs = 1500 * kNsPerMs;      //!< no pair for this long = stalled
constexpr int64_t kReopenFirstNs = 500 * kNsPerMs;  //!< first reopen delay
constexpr int64_t kReopenMaxNs = 4000 * kNsPerMs;   //!< back-off cap
constexpr int64_t kReopenFastMaxNs = 1000 * kNsPerMs; //!< back-off cap for the first 10 s down
constexpr int64_t kReopenRefusedNs = 250 * kNsPerMs;  //!< retry period while the open is refused by policy
constexpr int64_t kGiveUpNs = 15000 * kNsPerMs;     //!< device gone this long -> ERROR
constexpr int64_t kEarlyFailNs = 3000 * kNsPerMs;   //!< a loss this soon after open counts as an open failure
constexpr int kEarlyFailMax = 2;                    //!< consecutive open failures -> ERROR, no more reopens
constexpr int64_t kOtherPairCloseNs = 1500 * kNsPerMs; //!< how long an open waits for this process's other pair to close
constexpr int64_t kLensFreeNs = 3000 * kNsPerMs;    //!< how long the tracking service gets to release its lens
//! While an open is held for camera access (leia_camera_access_gate.h), how long
//! one ask of the runtime may block; it returns as soon as the answer changes.
constexpr uint32_t kAccessWaitMs = 50;
static_assert(LEIA_CAG_BUDGET_NS < kGiveUpNs, "the access hold must leave the refusal retry loop some of the budget");
//! Capture-result lookup: a result belongs to a pair when its logical stamp is
//! this close to the pair's (the logical stamp is the primary lens's).
constexpr int64_t kPairToleranceNs = 1 * kNsPerMs;
//! Pairing tolerance between the two lenses' IMAGE stamps (default; capped at 0.3
//! of the frame period, leia_scam_pair_tolerance_ns): a constant lens offset of a
//! few ms still pairs, two different frames never do.
//! debug.dxr.leia.scam_pair_tol_ms overrides it.
constexpr int64_t kPairTolDefaultNs = 8 * kNsPerMs;
constexpr uint32_t kTrackW = 640, kTrackH = 480;    //!< the in-app detector accepts only this
/*!
 * What CNSDK's predictor adds to the stamp of a fed frame by itself. The
 * shared-camera sink carries a timestamp and nothing else, so the predictor
 * times such a frame with its fallback constants (device traces of the fed
 * path: H,predictor.camera_timing source=3, fallback=constants): 8.33 ms
 * exposure and 8.673 ms rolling-shutter skew, i.e. stamp + exposure / 2 +
 * skew / 2 = stamp + 8.50 ms at the image centre. The stereo stream's lens
 * runs auto-exposure up to a frame period in its own sensor mode (measured on
 * the tablet: 33.1 ms / 31.2 ms skew at 30 fps, 8.3 .. 16.4 ms / 7.8 ms at
 * 60 fps), so its real sample time differs from that by -4 .. +24 ms with the
 * light and the rate (stamp_for_tracker).
 * debug.dxr.leia.scam_track_assumed_ms overrides it.
 */
constexpr int64_t kTrackAssumedOffsetNs = 8501500;
constexpr int kEyeMaxImages = 4;
//! Readers of a large capture (kStreamMaxDefault raised by the knob): kPendingPerEye + 1.
constexpr int kEyeMaxImagesLarge = 3;
constexpr uint64_t kLargeCapturePixels = 4000000;
constexpr size_t kPendingPerEye = 2;
//! JPEG still readers: one still at a time, plus one spare.
constexpr int kJpegMaxImages = 2;
/*!
 * GPU delivery (spec v9 §9c): images per lens reader. The runtime may hold
 * leia_scam_gpu_max_frames_out() of them (this minus what the plug-in itself
 * needs: kPendingPerEye waiting for a partner, the one just acquired, the
 * unfetched published pair, the pair handed out), so with 12 the runtime holds
 * up to 7: exactly one grant under spec v9 §5.10.3 as revised 2026-12-04
 * (maxHeldFrames 2 + 2 released frames behind pending release fences + 1
 * pending + 1 on its camera thread + 1 for its refinement's read of a
 * CPU-mappable frame; 6 with GPU-only buffers). Each image is one
 * lens's capture (1280x960 NV12 = 1.8 MB, 1920x1440 = 4.1 MB).
 * debug.dxr.leia.scam_gpu_images overrides it (kGpuImagesMax at most).
 */
constexpr uint32_t kGpuImagesDefault = LEIA_SCAM_GPU_IMAGES_DEFAULT;
constexpr uint32_t kGpuImagesMax = 32;
//! xrt_plugin_stereo_camera_delivery values (pinned below when the header has them).
constexpr uint32_t kDeliveryCpu = 0, kDeliveryGpu = 1;
//! XRT_PLUGIN_STEREO_CAMERA_FORMAT_GPU_PAIR (pinned below when the header has it).
constexpr uint32_t kFormatGpuPair = 0x100;
//! Spec v8 §5.7: a still that has not arrived within this fails (the stream never
//! pauses for it: the JPEG outputs share the running session, stage 0 §4b).
[[maybe_unused]] constexpr int64_t kStillJpegWaitNs = 3000 * kNsPerMs;
//! A still on the running capture is just the next pair: give it a second.
[[maybe_unused]] constexpr int64_t kStillSameCaptureNs = 1000 * kNsPerMs;
//! The longest frame a STREAM mode on its own capture may need (1/30 s + slack).
constexpr int64_t kStreamFrameNs = 33400000;
//! Default stream cap on a pair that may reconfigure (stage 0: lowest latency,
//! full 29.80 fps): debug.dxr.leia.scam_max_stream overrides it.
constexpr uint32_t kStreamMaxDefaultW = 1920, kStreamMaxDefaultH = 1440;
//! Default still width cap per eye (the lead's call: 4096x3072 on the rear pair).
constexpr uint32_t kStillMaxDefaultW = 4096;
//! Without the HAL's AF, the distance a cleared focus bit means: 0.5 D = 2 m.
//! Stage 0's rear lens bottoms out at 0.30-0.33 D (~hyperfocal, ~3.2 m), so at
//! 2 m the depth of field reaches ~1.2 m to ~5.3 m (H x d / (H +- d)): the
//! distances people and tabletop scenes are shot at, at the cost of sharpness
//! at infinity (0.31 D would cover ~1.6 m to infinity instead).
//! debug.dxr.leia.scam_default_focus_d overrides it.
constexpr float kDefaultFocusD = 0.5f;
//! A start holds frames while its lens phase locks; never longer than this per
//! session (12 pairs take ~400 ms): past it the lock gives up, WARNs why
//! (no pairs / no results / no per-lens stamps) and frames flow unshifted.
constexpr int64_t kPhaseHoldMaxNs = 2500 * kNsPerMs;
//! Early preview: how long a pair published before the lock waits for its own
//! capture result (it carries the pair's per-eye times; results normally come
//! before the images).
constexpr int64_t kUnlockedResultWaitNs = 25 * kNsPerMs;
//! Early preview: how long a still waits for the lock of a start under way
//! (4 restarts of ~0.7 s and the measurements between them fit).
constexpr int64_t kStillPhaseWaitNs = 6000 * kNsPerMs;
//! Metering rectangle: this fraction of the logical array's shorter side.
constexpr double kMeteringFrac = 0.05;
constexpr int kRateWindow = 60;
//! Where this OEM publishes the factory stereo block (a vendor characteristics
//! key on the logical camera and its main lens). debug.dxr.leia.scam_calib_key_prefix overrides it.
constexpr const char *kCalibKeyPrefix = "com.zte.chi.eeprom.";

int64_t
clock_ns(clockid_t id)
{
	struct timespec ts;
	clock_gettime(id, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

//! BOOTTIME - MONOTONIC, sampled now (grows only across suspend).
int64_t
boot_minus_mono_ns()
{
	const int64_t m0 = clock_ns(CLOCK_MONOTONIC);
	const int64_t b = clock_ns(CLOCK_BOOTTIME);
	const int64_t m1 = clock_ns(CLOCK_MONOTONIC);
	return b - (m0 + (m1 - m0) / 2);
}

std::string
prop_str(const char *name, const char *dflt)
{
	char v[PROP_VALUE_MAX] = {0};
	if (__system_property_get(name, v) > 0) {
		return std::string(v);
	}
	return std::string(dflt);
}

bool
prop_bool(const char *name, bool dflt)
{
	std::string v = prop_str(name, "");
	if (v.empty()) {
		return dflt;
	}
	return !(v == "0" || v == "false" || v == "off");
}

/*!
 * GPU frames (runtime spec v9 §5.10, §9c), read once per process so the caps
 * the runtime reads and the cameras it opens always agree (changing a knob
 * needs a restart of the process that loads the plug-in):
 *  - debug.dxr.leia.scam_gpu=0          withhold GPU frames on every pair (the
 *                                       caps advertise none). A knob only ever
 *                                       withholds: the runtime alone switches a
 *                                       camera to GPU delivery.
 *  - debug.dxr.leia.scam_gpu_kind=cpu_gpu|gpu  the buffers: YUV_420_888 with
 *                                       GPU_SAMPLED_IMAGE | CPU_READ_OFTEN
 *                                       (default: CPU-mappable, spec decision 6)
 *                                       or PRIVATE with GPU_SAMPLED_IMAGE only
 *                                       (GPU-only), for an A/B of the two.
 *  - debug.dxr.leia.scam_gpu_images=N   images per lens reader (default 12).
 * (Property names stay within Android's 31 characters.)
 */
struct gpu_config
{
	bool enabled{false};
	leia_scam_gpu_kind kind{LEIA_SCAM_GPU_KIND_CPU_GPU};
	uint32_t images{0};
	uint32_t max_out{0}; //!< xrt_plugin_stereo_camera_gpu_caps::max_frames_out
};

const gpu_config &
gpu_cfg()
{
	static gpu_config g;
	static std::once_flag once;
	std::call_once(once, [] {
		g.enabled = prop_bool("debug.dxr.leia.scam_gpu", true);
		const std::string k = prop_str("debug.dxr.leia.scam_gpu_kind", "");
		const bool kind_ok = leia_scam_gpu_parse_kind(k.c_str(), &g.kind);
		const int n = atoi(prop_str("debug.dxr.leia.scam_gpu_images", "0").c_str());
		g.images = n > 0 ? std::min<uint32_t>((uint32_t)n, kGpuImagesMax) : kGpuImagesDefault;
		g.max_out = leia_scam_gpu_max_frames_out(g.images, (uint32_t)kPendingPerEye);
		SCAM_LOG_W("leia stereo camera (android): GPU frames (runtime spec v9) %s on the rear pair (the front pair is "
		           "the eye tracker's: not in stage 1); buffers %s%s, %u images per lens reader, the runtime may hold "
		           "%u frame(s)%s",
		           g.enabled ? "offered" : "WITHHELD (debug.dxr.leia.scam_gpu=0)",
		           g.kind == LEIA_SCAM_GPU_KIND_GPU ? "GPU-only (PRIVATE + GPU_SAMPLED_IMAGE)"
		                                            : "CPU-mappable (YUV_420_888 + GPU_SAMPLED_IMAGE | CPU_READ_OFTEN)",
		           kind_ok ? "" : " (debug.dxr.leia.scam_gpu_kind not understood: the default)", g.images, g.max_out,
		           g.max_out == 0 ? ": too few images, so none are offered" : "");
	});
	return g;
}

//! Whether a pair offers GPU frames: stage 1 = the rear pair only. The front
//! pair is also the eye tracker's lens and its tracking feed would stop
//! (GPU_KEEPS_TRACKING, stage 4).
bool
gpu_offered(bool front)
{
	const gpu_config &g = gpu_cfg();
	return !front && g.enabled && g.max_out > 0;
}

/*
 *
 * JNI: the factory block is a vendor characteristics key, which the NDK
 * cannot look up by name. Read it through CameraCharacteristics.getKeys().
 *
 */

struct jni_env
{
	JavaVM *vm{nullptr};
	JNIEnv *env{nullptr};
	bool attached{false};
	jobject ctx{nullptr};

	bool
	acquire()
	{
		void *vmp = nullptr, *ctxp = nullptr;
		if (!leia_cnsdk_get_jni(&vmp, &ctxp) || vmp == nullptr || ctxp == nullptr) {
			return false;
		}
		vm = (JavaVM *)vmp;
		ctx = (jobject)ctxp;
		jint r = vm->GetEnv((void **)&env, JNI_VERSION_1_6);
		if (r == JNI_EDETACHED) {
			if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) {
				return false;
			}
			attached = true;
		} else if (r != JNI_OK) {
			return false;
		}
		return env != nullptr;
	}
	~jni_env()
	{
		if (attached && vm != nullptr) {
			vm->DetachCurrentThread();
		}
	}
	bool
	ok()
	{
		if (env->ExceptionCheck()) {
			env->ExceptionClear();
			return false;
		}
		return true;
	}
};

/*!
 * Does this process hold android.permission.CAMERA (Context.checkSelfPermission)?
 * Without it the camera service strips the permission-gated vendor keys from
 * CameraCharacteristics, the factory block included, while getKeys() still
 * lists the rest (#505: measured after a fresh runtime install, whose CAMERA
 * grant is only requested at the first stream's consent). A failed check
 * counts as granted, so the read itself decides.
 */
bool
has_camera_permission(jni_env &j)
{
	JNIEnv *env = j.env;
	jclass ctx_cls = env->FindClass("android/content/Context");
	if (!j.ok() || ctx_cls == nullptr) {
		return true;
	}
	jmethodID check = env->GetMethodID(ctx_cls, "checkSelfPermission", "(Ljava/lang/String;)I");
	if (!j.ok() || check == nullptr) {
		env->DeleteLocalRef(ctx_cls);
		return true;
	}
	jstring perm = env->NewStringUTF("android.permission.CAMERA");
	const jint r = env->CallIntMethod(j.ctx, check, perm);
	const bool ok = j.ok();
	env->DeleteLocalRef(perm);
	env->DeleteLocalRef(ctx_cls);
	return !ok || r == 0; // PackageManager.PERMISSION_GRANTED
}

/*!
 * This process's state as the platform sees it, for the refusal log:
 * ActivityManager.getMyMemoryState() importance (100 FOREGROUND, 125
 * FOREGROUND_SERVICE, 200 VISIBLE, 230 PERCEPTIBLE, 300 SERVICE, 400 CACHED),
 * PowerManager.isInteractive() and KeyguardManager.isKeyguardLocked().
 * "?" for what could not be read. No permission needed.
 */
std::string
process_state_str()
{
	int importance = -1, interactive = -1, keyguard = -1;
	jni_env j;
	if (j.acquire()) {
		JNIEnv *env = j.env;
		env->PushLocalFrame(16);
		jclass am = env->FindClass("android/app/ActivityManager");
		jclass info = env->FindClass("android/app/ActivityManager$RunningAppProcessInfo");
		if (j.ok() && am != nullptr && info != nullptr) {
			jmethodID ctor = env->GetMethodID(info, "<init>", "()V");
			jmethodID get = env->GetStaticMethodID(am, "getMyMemoryState",
			                                       "(Landroid/app/ActivityManager$RunningAppProcessInfo;)V");
			jfieldID imp = env->GetFieldID(info, "importance", "I");
			if (j.ok() && ctor != nullptr && get != nullptr && imp != nullptr) {
				jobject o = env->NewObject(info, ctor);
				if (j.ok() && o != nullptr) {
					env->CallStaticVoidMethod(am, get, o);
					if (j.ok()) {
						importance = env->GetIntField(o, imp);
					}
				}
			}
		}
		j.ok();
		jclass ctx_cls = env->FindClass("android/content/Context");
		jmethodID gs = j.ok() && ctx_cls != nullptr
		                   ? env->GetMethodID(ctx_cls, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;")
		                   : nullptr;
		if (gs != nullptr && j.ok()) {
			jobject pm = env->CallObjectMethod(j.ctx, gs, env->NewStringUTF("power"));
			jclass pm_cls = j.ok() ? env->FindClass("android/os/PowerManager") : nullptr;
			jmethodID ii = pm_cls != nullptr && j.ok() ? env->GetMethodID(pm_cls, "isInteractive", "()Z") : nullptr;
			if (pm != nullptr && ii != nullptr && j.ok()) {
				const jboolean b = env->CallBooleanMethod(pm, ii);
				if (j.ok()) {
					interactive = b ? 1 : 0;
				}
			}
			jobject km = j.ok() ? env->CallObjectMethod(j.ctx, gs, env->NewStringUTF("keyguard")) : nullptr;
			jclass km_cls = j.ok() ? env->FindClass("android/app/KeyguardManager") : nullptr;
			jmethodID kl = km_cls != nullptr && j.ok() ? env->GetMethodID(km_cls, "isKeyguardLocked", "()Z") : nullptr;
			if (km != nullptr && kl != nullptr && j.ok()) {
				const jboolean b = env->CallBooleanMethod(km, kl);
				if (j.ok()) {
					keyguard = b ? 1 : 0;
				}
			}
		}
		j.ok();
		env->PopLocalFrame(nullptr);
	}
	char buf[96];
	snprintf(buf, sizeof(buf), "importance %d, interactive %d, keyguard %d", importance, interactive, keyguard);
	return buf;
}

/*!
 * Bytes of the characteristics key of @p cam_id named @p full_name, else of
 * the first listed key whose name ends with @p suffix. Vendor keys are usually
 * NOT in getKeys() (measured on a Lume Pad 2), so the named lookup comes
 * first; it builds the Key exactly as an app would.
 *
 * #505: ABSENT only when the characteristics were read AND getKeys() listed
 * them without the key. A read without the host's JavaVM / Context (NO_JNI:
 * the runtime's camera manager can enumerate before the host published them)
 * or one whose characteristics call threw (FAILED, @p out_why says where)
 * says nothing about the block.
 */
leia_scam_block_read
read_vendor_block(const char *cam_id, const char *full_name, const char *suffix, std::vector<uint8_t> &out,
                  std::string *out_key, std::string *out_why)
{
	jni_env j;
	if (!j.acquire()) {
		return LEIA_SCAM_BLOCK_READ_NO_JNI;
	}
	JNIEnv *env = j.env;
	if (!has_camera_permission(j)) {
		return LEIA_SCAM_BLOCK_READ_NO_PERMISSION;
	}
	bool found = false;
	leia_scam_block_read res = LEIA_SCAM_BLOCK_READ_FAILED;
	const char *step = "?";
	env->PushLocalFrame(64);
	do {
		step = "Context.getSystemService(\"camera\")";
		jclass ctx_cls = env->FindClass("android/content/Context");
		if (!j.ok() || ctx_cls == nullptr) {
			break;
		}
		jmethodID get_service = env->GetMethodID(ctx_cls, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
		if (!j.ok()) {
			break;
		}
		jobject cm = env->CallObjectMethod(j.ctx, get_service, env->NewStringUTF("camera"));
		if (!j.ok() || cm == nullptr) {
			break;
		}
		step = "CameraManager.getCameraCharacteristics";
		jclass cm_cls = env->FindClass("android/hardware/camera2/CameraManager");
		jmethodID get_cc = env->GetMethodID(cm_cls, "getCameraCharacteristics",
		                                    "(Ljava/lang/String;)Landroid/hardware/camera2/CameraCharacteristics;");
		if (!j.ok()) {
			break;
		}
		jobject cc = env->CallObjectMethod(cm, get_cc, env->NewStringUTF(cam_id));
		if (!j.ok() || cc == nullptr) {
			break;
		}
		step = "CameraCharacteristics key lookup";
		jclass cc_cls = env->FindClass("android/hardware/camera2/CameraCharacteristics");
		jclass key_cls = env->FindClass("android/hardware/camera2/CameraCharacteristics$Key");
		jclass list_cls = env->FindClass("java/util/List");
		jmethodID get_keys = env->GetMethodID(cc_cls, "getKeys", "()Ljava/util/List;");
		jmethodID get = env->GetMethodID(cc_cls, "get",
		                                 "(Landroid/hardware/camera2/CameraCharacteristics$Key;)Ljava/lang/Object;");
		jmethodID key_name = env->GetMethodID(key_cls, "getName", "()Ljava/lang/String;");
		jmethodID l_size = env->GetMethodID(list_cls, "size", "()I");
		jmethodID l_get = env->GetMethodID(list_cls, "get", "(I)Ljava/lang/Object;");
		if (!j.ok()) {
			break;
		}
		jclass bytes_cls = env->FindClass("[B");
		if (full_name != nullptr && full_name[0] != '\0') {
			jmethodID key_ctor = env->GetMethodID(key_cls, "<init>", "(Ljava/lang/String;Ljava/lang/Class;)V");
			if (j.ok() && key_ctor != nullptr) {
				jobject key = env->NewObject(key_cls, key_ctor, env->NewStringUTF(full_name), bytes_cls);
				jobject v = j.ok() && key != nullptr ? env->CallObjectMethod(cc, get, key) : nullptr;
				if (j.ok() && v != nullptr && env->IsInstanceOf(v, bytes_cls)) {
					jbyteArray arr = (jbyteArray)v;
					const jsize len = env->GetArrayLength(arr);
					out.resize((size_t)len);
					env->GetByteArrayRegion(arr, 0, len, (jbyte *)out.data());
					found = j.ok() && len > 0;
					if (found && out_key != nullptr) {
						*out_key = full_name;
					}
				}
			}
			if (found) {
				break;
			}
		}
		step = "CameraCharacteristics.getKeys()";
		jobject keys = env->CallObjectMethod(cc, get_keys);
		if (!j.ok() || keys == nullptr) {
			break;
		}
		const jint n = env->CallIntMethod(keys, l_size);
		if (!j.ok()) {
			break;
		}
		const size_t slen = strlen(suffix);
		for (jint i = 0; i < n && !found; i++) {
			jobject key = env->CallObjectMethod(keys, l_get, i);
			if (!j.ok() || key == nullptr) {
				continue;
			}
			jstring jname = (jstring)env->CallObjectMethod(key, key_name);
			if (!j.ok() || jname == nullptr) {
				env->DeleteLocalRef(key);
				continue;
			}
			const char *name = env->GetStringUTFChars(jname, nullptr);
			const size_t nlen = name != nullptr ? strlen(name) : 0;
			const bool match = name != nullptr && nlen >= slen && strcmp(name + nlen - slen, suffix) == 0;
			if (match && out_key != nullptr) {
				*out_key = name;
			}
			if (name != nullptr) {
				env->ReleaseStringUTFChars(jname, name);
			}
			if (match) {
				jobject v = env->CallObjectMethod(cc, get, key);
				if (j.ok() && v != nullptr && env->IsInstanceOf(v, bytes_cls)) {
					jbyteArray arr = (jbyteArray)v;
					const jsize len = env->GetArrayLength(arr);
					out.resize((size_t)len);
					env->GetByteArrayRegion(arr, 0, len, (jbyte *)out.data());
					found = j.ok() && len > 0;
				}
			}
			env->DeleteLocalRef(jname);
			env->DeleteLocalRef(key);
		}
		if (!found) {
			res = LEIA_SCAM_BLOCK_READ_ABSENT; // the keys were listed: the block is not there
		}
	} while (false);
	j.ok();
	env->PopLocalFrame(nullptr);
	if (found) {
		return LEIA_SCAM_BLOCK_READ_FOUND;
	}
	if (res == LEIA_SCAM_BLOCK_READ_FAILED && out_why != nullptr) {
		*out_why = std::string(step) + " failed for camera " + cam_id;
	}
	return res;
}

/*!
 * An int32[] characteristics key of @p cam_id by its full name (vendor keys
 * included), over JNI as read_vendor_block. False when absent.
 */
bool
read_vendor_i32(const char *cam_id, const char *full_name, std::vector<int32_t> &out)
{
	jni_env j;
	if (!j.acquire()) {
		return false;
	}
	JNIEnv *env = j.env;
	bool found = false;
	env->PushLocalFrame(32);
	do {
		jclass ctx_cls = env->FindClass("android/content/Context");
		jmethodID get_service = ctx_cls != nullptr ? env->GetMethodID(ctx_cls, "getSystemService",
		                                                              "(Ljava/lang/String;)Ljava/lang/Object;")
		                                           : nullptr;
		if (!j.ok() || get_service == nullptr) {
			break;
		}
		// Every call that can throw is checked before the next JNI call: with
		// an exception pending, CheckJNI aborts the whole process. A provider
		// that has just died throws from getCameraCharacteristics ("unknown
		// device"), which took the service down here once.
		jobject cm = env->CallObjectMethod(j.ctx, get_service, env->NewStringUTF("camera"));
		if (!j.ok() || cm == nullptr) {
			break;
		}
		jclass cm_cls = env->FindClass("android/hardware/camera2/CameraManager");
		if (!j.ok() || cm_cls == nullptr) {
			break;
		}
		jmethodID get_cc = env->GetMethodID(cm_cls, "getCameraCharacteristics",
		                                    "(Ljava/lang/String;)Landroid/hardware/camera2/CameraCharacteristics;");
		jobject cc = j.ok() ? env->CallObjectMethod(cm, get_cc, env->NewStringUTF(cam_id)) : nullptr;
		if (!j.ok() || cc == nullptr) {
			break;
		}
		jclass cc_cls = env->FindClass("android/hardware/camera2/CameraCharacteristics");
		jclass key_cls = env->FindClass("android/hardware/camera2/CameraCharacteristics$Key");
		jclass ints_cls = env->FindClass("[I");
		if (!j.ok() || cc == nullptr || cc_cls == nullptr || key_cls == nullptr || ints_cls == nullptr) {
			break;
		}
		jmethodID get = env->GetMethodID(cc_cls, "get",
		                                 "(Landroid/hardware/camera2/CameraCharacteristics$Key;)Ljava/lang/Object;");
		jmethodID key_ctor = env->GetMethodID(key_cls, "<init>", "(Ljava/lang/String;Ljava/lang/Class;)V");
		if (!j.ok() || get == nullptr || key_ctor == nullptr) {
			break;
		}
		jobject key = env->NewObject(key_cls, key_ctor, env->NewStringUTF(full_name), ints_cls);
		jobject v = j.ok() && key != nullptr ? env->CallObjectMethod(cc, get, key) : nullptr;
		if (j.ok() && v != nullptr && env->IsInstanceOf(v, ints_cls)) {
			jintArray arr = (jintArray)v;
			const jsize len = env->GetArrayLength(arr);
			out.resize((size_t)len);
			env->GetIntArrayRegion(arr, 0, len, (jint *)out.data());
			found = j.ok() && len > 0;
		}
	} while (false);
	j.ok();
	env->PopLocalFrame(nullptr);
	return found;
}

/*
 *
 * User stereo calibration: the record the Leia calibration app publishes for a
 * logical pair (leia_stereo_camera_android_user_calib.h). Read through its
 * exported, permission-free ContentProvider; the runtime APK declares the app
 * in <queries> for Android 11+ package visibility. The calibration app is
 * never started from here (no activity, no intent): the query is all.
 *
 */

constexpr const char *kUserCalibAuthority = "com.leiainc.calibrationapp.stereo";

enum class user_calib_query
{
	ROW,           //!< a record (json filled)
	NO_ROW,        //!< provider answered, nothing saved for this pair
	NOT_INSTALLED, //!< the provider does not resolve (app absent, or invisible: no <queries>)
	UNREACHABLE,   //!< resolves but query() returned null: the provider process could not be started
	FAILED,        //!< an exception, or a row without a "json" column
	NO_JNI,
};

//! Clear a pending exception, describing it in @p out when non-NULL.
bool
take_exception(JNIEnv *env, std::string *out)
{
	if (!env->ExceptionCheck()) {
		return false;
	}
	jthrowable t = env->ExceptionOccurred();
	env->ExceptionClear();
	if (out != nullptr && t != nullptr) {
		jclass tc = env->FindClass("java/lang/Throwable");
		jmethodID ts = tc != nullptr ? env->GetMethodID(tc, "toString", "()Ljava/lang/String;") : nullptr;
		jstring s = ts != nullptr ? (jstring)env->CallObjectMethod(t, ts) : nullptr;
		if (env->ExceptionCheck()) {
			env->ExceptionClear();
			s = nullptr;
		}
		if (s != nullptr) {
			const char *c = env->GetStringUTFChars(s, nullptr);
			if (c != nullptr) {
				*out = c;
				env->ReleaseStringUTFChars(s, c);
			}
		}
	}
	return true;
}

user_calib_query
query_user_calib(const char *logical_id, std::string &json, std::string &detail)
{
	jni_env j;
	if (!j.acquire()) {
		return user_calib_query::NO_JNI;
	}
	JNIEnv *env = j.env;
	user_calib_query res = user_calib_query::FAILED;
	env->PushLocalFrame(32);
	do {
		jclass ctx_cls = env->FindClass("android/content/Context");
		jclass pm_cls = env->FindClass("android/content/pm/PackageManager");
		jclass cr_cls = env->FindClass("android/content/ContentResolver");
		jclass uri_cls = env->FindClass("android/net/Uri");
		jclass cur_cls = env->FindClass("android/database/Cursor");
		if (take_exception(env, &detail)) {
			break;
		}
		jmethodID get_pm = env->GetMethodID(ctx_cls, "getPackageManager", "()Landroid/content/pm/PackageManager;");
		jmethodID resolve = env->GetMethodID(pm_cls, "resolveContentProvider",
		                                     "(Ljava/lang/String;I)Landroid/content/pm/ProviderInfo;");
		jmethodID get_cr = env->GetMethodID(ctx_cls, "getContentResolver", "()Landroid/content/ContentResolver;");
		jmethodID parse = env->GetStaticMethodID(uri_cls, "parse", "(Ljava/lang/String;)Landroid/net/Uri;");
		jmethodID query = env->GetMethodID(cr_cls, "query",
		                                   "(Landroid/net/Uri;[Ljava/lang/String;Ljava/lang/String;[Ljava/lang/"
		                                   "String;Ljava/lang/String;)Landroid/database/Cursor;");
		jmethodID move_first = env->GetMethodID(cur_cls, "moveToFirst", "()Z");
		jmethodID col_index = env->GetMethodID(cur_cls, "getColumnIndex", "(Ljava/lang/String;)I");
		jmethodID get_string = env->GetMethodID(cur_cls, "getString", "(I)Ljava/lang/String;");
		jmethodID close = env->GetMethodID(cur_cls, "close", "()V");
		if (take_exception(env, &detail)) {
			break;
		}
		jobject pm = env->CallObjectMethod(j.ctx, get_pm);
		if (take_exception(env, &detail) || pm == nullptr) {
			break;
		}
		jobject pi = env->CallObjectMethod(pm, resolve, env->NewStringUTF(kUserCalibAuthority), (jint)0);
		if (take_exception(env, &detail)) {
			break;
		}
		if (pi == nullptr) {
			res = user_calib_query::NOT_INSTALLED;
			break;
		}
		char uri[128];
		snprintf(uri, sizeof(uri), "content://%s/pairs/%s", kUserCalibAuthority, logical_id);
		jobject juri = env->CallStaticObjectMethod(uri_cls, parse, env->NewStringUTF(uri));
		jobject cr = env->CallObjectMethod(j.ctx, get_cr);
		if (take_exception(env, &detail) || juri == nullptr || cr == nullptr) {
			break;
		}
		jobject cur = env->CallObjectMethod(cr, query, juri, nullptr, nullptr, nullptr, nullptr);
		if (take_exception(env, &detail)) {
			break;
		}
		if (cur == nullptr) {
			res = user_calib_query::UNREACHABLE;
			break;
		}
		const jboolean any = env->CallBooleanMethod(cur, move_first);
		if (!take_exception(env, &detail)) {
			if (!any) {
				res = user_calib_query::NO_ROW;
			} else {
				const jint col = env->CallIntMethod(cur, col_index, env->NewStringUTF("json"));
				jstring s = col >= 0 && !env->ExceptionCheck() ? (jstring)env->CallObjectMethod(cur, get_string, col)
				                                               : nullptr;
				if (!take_exception(env, &detail) && s != nullptr) {
					const char *c = env->GetStringUTFChars(s, nullptr);
					if (c != nullptr) {
						json = c;
						env->ReleaseStringUTFChars(s, c);
						res = user_calib_query::ROW;
					}
				} else if (detail.empty()) {
					detail = "row has no \"json\" column";
				}
			}
		}
		env->CallVoidMethod(cur, close);
		take_exception(env, nullptr);
	} while (false);
	take_exception(env, nullptr);
	env->PopLocalFrame(nullptr);
	return res;
}

/*!
 * The host process's own files directory (Context.getFilesDir()), where the
 * last accepted user calibration is kept. Resolved once; empty when unknown.
 */
const std::string &
files_dir()
{
	static std::string dir;
	static bool tried = false;
	if (tried) {
		return dir;
	}
	tried = true;
	jni_env j;
	if (!j.acquire()) {
		return dir;
	}
	JNIEnv *env = j.env;
	env->PushLocalFrame(16);
	jclass ctx_cls = env->FindClass("android/content/Context");
	jclass file_cls = env->FindClass("java/io/File");
	jmethodID get_files = ctx_cls != nullptr ? env->GetMethodID(ctx_cls, "getFilesDir", "()Ljava/io/File;") : nullptr;
	jmethodID get_path =
	    file_cls != nullptr ? env->GetMethodID(file_cls, "getAbsolutePath", "()Ljava/lang/String;") : nullptr;
	jobject f = j.ok() && get_files != nullptr ? env->CallObjectMethod(j.ctx, get_files) : nullptr;
	jstring s = j.ok() && f != nullptr && get_path != nullptr ? (jstring)env->CallObjectMethod(f, get_path) : nullptr;
	if (j.ok() && s != nullptr) {
		const char *c = env->GetStringUTFChars(s, nullptr);
		if (c != nullptr) {
			dir = c;
			env->ReleaseStringUTFChars(s, c);
		}
	}
	j.ok();
	env->PopLocalFrame(nullptr);
	return dir;
}

/*!
 * The host process's external files directory
 * (Context.getExternalFilesDir(null), /sdcard/Android/data/<pkg>/files), which
 * adb can read without run-as: where the tracking-frame dump goes. Resolved
 * once; empty when unknown.
 */
const std::string &
ext_files_dir()
{
	static std::string dir;
	static bool tried = false;
	if (tried) {
		return dir;
	}
	tried = true;
	jni_env j;
	if (!j.acquire()) {
		return dir;
	}
	JNIEnv *env = j.env;
	env->PushLocalFrame(16);
	jclass ctx_cls = env->FindClass("android/content/Context");
	jclass file_cls = env->FindClass("java/io/File");
	jmethodID get_files = ctx_cls != nullptr
	                          ? env->GetMethodID(ctx_cls, "getExternalFilesDir", "(Ljava/lang/String;)Ljava/io/File;")
	                          : nullptr;
	jmethodID get_path =
	    file_cls != nullptr ? env->GetMethodID(file_cls, "getAbsolutePath", "()Ljava/lang/String;") : nullptr;
	jobject f = j.ok() && get_files != nullptr ? env->CallObjectMethod(j.ctx, get_files, (jstring) nullptr) : nullptr;
	jstring s = j.ok() && f != nullptr && get_path != nullptr ? (jstring)env->CallObjectMethod(f, get_path) : nullptr;
	if (j.ok() && s != nullptr) {
		const char *c = env->GetStringUTFChars(s, nullptr);
		if (c != nullptr) {
			dir = c;
			env->ReleaseStringUTFChars(s, c);
		}
	}
	j.ok();
	env->PopLocalFrame(nullptr);
	return dir;
}

//! Cache file of one pair, keyed by the pair and the factory block's SHA-256.
std::string
user_calib_cache_path(const char *logical_id, const uint8_t block_sha256[32])
{
	const std::string &dir = files_dir();
	if (dir.empty()) {
		return std::string();
	}
	char hex[65];
	leia_scam_sha256_hex(block_sha256, hex);
	hex[16] = '\0';
	return dir + "/leia_scam_user_calib_" + logical_id + "_" + hex + ".json";
}

bool
read_small_file(const std::string &path, std::string &out, int64_t *out_mtime_s)
{
	FILE *f = path.empty() ? nullptr : fopen(path.c_str(), "rb");
	if (f == nullptr) {
		return false;
	}
	struct stat st;
	if (fstat(fileno(f), &st) != 0 || st.st_size <= 0 || st.st_size > 64 * 1024) {
		fclose(f);
		return false;
	}
	out.resize((size_t)st.st_size);
	const bool ok = fread(&out[0], 1, out.size(), f) == out.size();
	fclose(f);
	if (out_mtime_s != nullptr) {
		*out_mtime_s = (int64_t)st.st_mtime;
	}
	return ok;
}

//! Write via a temporary file and rename, so a reader never sees half a record.
bool
write_small_file(const std::string &path, const std::string &data)
{
	if (path.empty()) {
		return false;
	}
	const std::string tmp = path + ".tmp";
	FILE *f = fopen(tmp.c_str(), "wb");
	if (f == nullptr) {
		return false;
	}
	const bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
	if (fclose(f) != 0 || !ok || rename(tmp.c_str(), path.c_str()) != 0) {
		remove(tmp.c_str());
		return false;
	}
	return true;
}

/*
 *
 * Discovery.
 *
 */

//! ACAMERA_LOGICAL_MULTI_CAMERA_SENSOR_SYNC_TYPE values (NDK camera metadata).
constexpr int kSensorSyncApproximate = 0;
constexpr int kSensorSyncCalibrated = 1;

struct pair_desc
{
	char logical_id[16]{};
	//! The logical camera's sensor sync type (kSensorSync*), -1 = not declared.
	//! Decides what identical per-lens stamps mean (leia_scam_follow_*).
	int sync_type{-1};
	char lens_a[16]{}, lens_b[16]{}; //!< the physical lenses, in the HAL's order
	//! #505: the factory block's read state. Until it is final (not PENDING)
	//! nothing below is derived and no pair is listed.
	leia_scam_block_retry block_retry{};
	//! The pending reason last logged (-1 = none), so each reason logs once.
	int block_deferred_reason{-1};
	char main_id[16]{}; //!< lens that carries the factory block (= the tracking service's)
	char sub_id[16]{};
	bool front{false};
	uint32_t array_w{0}, array_h{0}; //!< main lens active array
	bool calibrated{false};
	//! The factory block re-expressed at the active array (see ref_w / ref_h).
	leia_scam_factory_calib factory{};
	leia_scam_stream_calib stream{};
	uint64_t block_hash{0};
	//! Size the block's intrinsics were expressed at (= array unless the block
	//! centres on a listed output size, leia_scam_pick_calib_reference).
	uint32_t ref_w{0}, ref_h{0};
	int32_t sensor_orientation{0};
	//! ACAMERA_SENSOR_ORIENTATION was read (the frame orientation is unknown otherwise).
	bool have_sensor_orientation{false};
	//! Clockwise turn applied to each eye after the crop: 90 / 270 when the
	//! lenses are stacked along the sensor's y axis (a phone held upright), so
	//! the published pair is side by side and upright in the device's natural
	//! orientation. debug.dxr.leia.scam_rotate=0|90|180|270 forces it.
	uint32_t rot{0};
	//! Crop of the capture, before the turn (= the eye size when rot is 0 / 180).
	uint32_t crop_w{1280}, crop_h{720};
	//! Published per-eye size (after the turn).
	uint32_t eye_w{1280}, eye_h{720};
	//! What each lens streams: 4:3 at the eye width when the lenses list it
	//! (the eye is then a centre crop and the tracking frame keeps the full
	//! field of view), else the eye size itself.
	uint32_t cap_w{1280}, cap_h{720};
	bool swap_override{false}, swap_value{false};
	//! What decided the eye order (leia_scam_factory_orient_by_pose): 1 = the
	//! HAL's lens poses disagreed with the block, which is then READ in the
	//! other convention (oriented_factory); 0 = they agreed; -1 = no usable
	//! poses (the block decides alone). `factory` itself stays as stored, so a
	//! later R from another source (same convention as the block) composes.
	int pose_orient{-1};
	double pose_main[3]{}, pose_sub[3]{}; //!< ACAMERA_LENS_POSE_TRANSLATION, metres
	bool have_pose{false};
	uint8_t pose_ref{0}; //!< ACAMERA_LENS_POSE_REFERENCE of both lenses
	//! The poses' evaluation against the block (why they decided or not), for the log.
	leia_scam_pose_eval pose_eval{};
	float measured_rate{0.0f};
	//! Spec v8 §5.5: the listed modes (mode 0 = the default eye), built once
	//! the pair is described (describe_v8_locked). Every one keeps the
	//! default's horizontal field of view (leia_scam_build_modes).
	leia_scam_mode modes[LEIA_SCAM_MODES_MAX]{};
	uint32_t n_modes{0};
	//! Spec v8 §5.6: the logical camera's control characteristics. hal.af_modes
	//! is NOT stored (a pair_desc is copied); hal_caps_of() points it at af_modes.
	uint8_t af_modes[8]{};
	size_t n_af_modes{0};
	leia_scam_hal_caps hal{};
	leia_scam_control_caps ctl_caps{};
	//! The lens cannot focus (the HAL lists a minimum focus distance of 0).
	bool fixed_focus{false};
	//! The HAL's AF may be used (debug.dxr.leia.scam_hal_af=1); else AF off + one distance.
	bool hal_af{false};
	float default_focus_d{0.5f};
	//! Index of the mode taken from the JPEG still output, -1 = none (no JPEG outputs).
	int still_out{-1};
	//! Measured pair rate of the own stream capture (the default's is measured_rate).
	float measured_own_rate{0.0f};
	//! The logical camera's active array: metering regions are relative to it.
	uint32_t log_aw{0}, log_ah{0};
	//! The user calibration (calibration app) is checked against these: the
	//! SHA-256 of the exact block bytes read, and the block's own R, which
	//! factory.R returns to whenever no valid record applies.
	bool have_block{false};
	uint8_t block_sha256[32]{};
	double factory_R[3][3]{};
	//! Outcome of the last user-calibration read, logged only when it changes.
	std::string user_calib_state;
	//! Provider back-off: after an unreachable provider, no query before this
	//! (CLOCK_MONOTONIC). Each blocked query costs the OEM policy log lines.
	int64_t user_calib_next_query_ns{0};
	bool user_calib_disabled{false};
	//! The record last written to the cache file (skip rewriting it).
	std::string user_calib_cached;
	//! The factory block at the array, as stored (factory returns to it before
	//! any user / served calibration is applied).
	leia_scam_factory_calib block_factory{};
	//! factory holds a served FULL record: its convention is explicit
	//! (x_sub = R x_main + T, the writer's), so the lens-pose swap
	//! (pose_orient) never applies to it.
	bool factory_explicit{false};
	//! Why the factory block is absent (for the source log line).
	std::string block_why;
	//! The calibration generation (stereo_camera_get_calibration_generation):
	//! moves whenever the published calibration's source or numbers change.
	uint32_t calib_gen{0};
	uint64_t calib_fp{0}; //!< fingerprint of what calib_gen describes (0 = none yet)
	//! Where the published calibration comes from (calib_source_t, = the runtime's
	//! xrt_plugin_stereo_camera_calibration_source): set with user_calib_state.
	uint32_t calib_source{0};
	//! The size the intrinsics in use are stated at (a served mirror record's
	//! imageSize, else the block's reference size), for the open log.
	uint32_t calib_ref_w{0}, calib_ref_h{0};
	const char *calib_ref_what{"factory block reference"};
};

//! The values of xrt_plugin_stereo_camera_calibration_source (runtime XR_DXR_stereo_camera v8),
//! kept here so the selection compiles against runtime headers that predate the field.
enum calib_source_t : uint32_t
{
	CALIB_SOURCE_UNKNOWN = 0,  //!< uncalibrated / raw only
	CALIB_SOURCE_FACTORY = 1,  //!< the factory EEPROM block
	CALIB_SOURCE_MEASURED = 2, //!< a served display-config record, or the calibration app's record
};

const char *
calib_source_name(uint32_t s)
{
	return s == CALIB_SOURCE_FACTORY ? "FACTORY" : s == CALIB_SOURCE_MEASURED ? "MEASURED" : "UNKNOWN";
}

std::mutex g_mu;
bool g_scanned = false;
std::vector<pair_desc> g_pairs; //!< index 0 = front when present
ACameraManager *g_mgr = nullptr;
int64_t g_user_calib_read_ns = 0; //!< CLOCK_MONOTONIC of the last user-calibration read
constexpr int64_t kUserCalibRereadNs = 1000 * kNsPerMs;
constexpr int64_t kUserCalibUnreachableRetryNs = 30000 * kNsPerMs;

/*
 * The display config read directly from the display-config service
 * (leia_display_config_android.h), not through a CNSDK core: before the pairs
 * are first listed (bounded, kDcfgFirstReadMs), then again on every camera
 * open and every DISPLAY_CONFIG_CHANGED broadcast of the calibration app, on
 * g_dcfg_worker. A record that changes moves the pair's calibration
 * generation, which the runtime polls.
 */
constexpr int64_t kDcfgFirstReadMs = 1500;
constexpr int64_t kDcfgReadMs = 2000;
enum dcfg_state
{
	DCFG_UNKNOWN, //!< never read
	DCFG_OK,      //!< g_dcfg_served is the service's current section
	DCFG_FAILED,  //!< the last read failed: g_dcfg_why
};
std::mutex g_dcfg_mu; //!< guards the g_dcfg_* state below (never held across a read)
int g_dcfg_state = DCFG_UNKNOWN;
std::vector<leia_scam_served_stereo> g_dcfg_served;
std::string g_dcfg_why;
std::string g_dcfg_logged; //!< the outcome last logged (one WARN per change)
//! Published per listed index for the runtime's lock-free generation poll.
constexpr size_t kMaxPairs = 4;
std::atomic<uint32_t> g_calib_gen_pub[kMaxPairs];
//! Published per listed index with the generations (publish_calib_gens_locked), read
//! lock-free by stereo_camera_get_gpu_caps: 0 = nothing there, kFacingFront, kFacingRear.
constexpr uint32_t kFacingFront = 1, kFacingRear = 2;
std::atomic<uint32_t> g_pair_facing_pub[kMaxPairs];

leia_scam_factory_calib
oriented_factory(const pair_desc &p);

/*!
 * Put the calibration app's rotation for @p p into p.factory.R when a valid
 * record exists, else the block's own R, and recompute the stream
 * calibration. The record replaces R ONLY: intrinsics, T and the reference
 * size stay the plug-in's. R is in the sensors' native frame, so it goes in
 * before the eye turn (leia_scam_stream_calib_from_factory turns last).
 *
 * The provider is authoritative when it answers. When it does not (the
 * calibration app's process is not running and an OEM auto-start policy
 * refuses to start it for a provider query: measured on the phone-class
 * device, AutoLaunchManagerService "Provider RelatedStart BlockResult = true"
 * for the runtime's own uid), the last accepted record is used from a copy in
 * this process's files directory, keyed by the pair and the block's SHA-256,
 * through the same gate. After an unreachable answer the provider is not
 * asked again for kUserCalibUnreachableRetryNs.
 *
 * One WARN whenever the outcome changes.
 */
/*!
 * The served record (display config "stereoCalibrations", read by CNSDK) for
 * @p p, when it applies. Returns true and fills p.factory when it does; else
 * false with @p why (why it was skipped, for the log line).
 */
bool
apply_served_locked(pair_desc &p, std::string &why, std::string &state)
{
	if (!prop_bool("debug.dxr.leia.scam_served_calib", true)) {
		why = "disabled by debug.dxr.leia.scam_served_calib=0";
		return false;
	}
	leia_scam_served_stereo srv;
	memset(&srv, 0, sizeof(srv));
	// The display-config service, read directly, first; the snapshot a CNSDK
	// core of this process took is the fallback (a read that failed).
	int r = LEIA_CNSDK_SERVED_UNKNOWN;
	const char *via = "read from the display-config service";
	std::string direct_why;
	{
		std::lock_guard<std::mutex> lk(g_dcfg_mu);
		if (g_dcfg_state == DCFG_OK) {
			const leia_scam_served_stereo *f =
			    leia_scam_served_find(g_dcfg_served.data(), g_dcfg_served.size(), p.logical_id);
			if (f != nullptr) {
				srv = *f;
			}
			r = f != nullptr ? LEIA_CNSDK_SERVED_FOUND : LEIA_CNSDK_SERVED_NONE;
		} else {
			direct_why = g_dcfg_state == DCFG_UNKNOWN ? std::string("not read yet") : g_dcfg_why;
		}
	}
	if (r == LEIA_CNSDK_SERVED_UNKNOWN) {
		via = "via a CNSDK core's snapshot";
		r = leia_cnsdk_find_stereo_calibration(p.logical_id, &srv);
	}
	if (r == LEIA_CNSDK_SERVED_UNKNOWN) {
		why = "the display-config service could not be read (" + direct_why +
		      ") and no CNSDK core of this process has read its display config yet (both checked again on "
		      "enumerate, open and a display-config change)";
		return false;
	}
	if (r == LEIA_CNSDK_SERVED_UNSUPPORTED) {
		why = "the display-config service could not be read (" + direct_why +
		      ") and the CNSDK on the device predates 0.10.91 (no stereoCalibrations accessor)";
		return false;
	}
	if (r == LEIA_CNSDK_SERVED_NONE) {
		why = std::string("the served display config has no stereoCalibrations entry for logical ") + p.logical_id;
		return false;
	}
	leia_scam_factory_calib conv{};
	double delta = 0.0;
	const leia_scam_served_verdict v =
	    leia_scam_served_to_factory(&srv, p.main_id, p.sub_id, p.array_w, p.array_h,
	                                p.have_block ? &p.block_factory : nullptr, p.have_block ? p.block_sha256 : nullptr,
	                                &conv, &delta);
	char buf[300];
	if (v == LEIA_SCAM_SERVED_FULL) {
		if (!p.have_block && leia_scam_factory_is_vertical(&conv)) {
			why = "a vertical (turned) pair without a factory block is not supported";
			return false;
		}
		// The record's eye order must agree with the HAL's lens poses (when
		// they decide): a record that puts the sub lens on the other side is
		// refused, never silently mirrored.
		if (p.have_pose && p.have_sensor_orientation && prop_bool("debug.dxr.leia.scam_pose", true)) {
			leia_scam_factory_calib probe = conv;
			if (leia_scam_factory_orient_by_pose(&probe, p.pose_main, p.pose_sub, p.front, p.sensor_orientation,
			                                     p.rot, nullptr, nullptr) == 1) {
				why = "its eye order contradicts the HAL's lens poses";
				return false;
			}
		}
		p.factory = conv;
		p.factory_explicit = true;
		p.calib_ref_w = (uint32_t)srv.width;
		p.calib_ref_h = (uint32_t)srv.height;
		p.calib_ref_what = "served record imageSize";
		snprintf(buf, sizeof(buf),
		         "source=served display config record (mirror: full lens model at %dx%d, lensIds [%s, %s], saved "
		         "%s, R %.3f deg from the factory R, %s)",
		         srv.width, srv.height, srv.lens_ids[0], srv.lens_ids[1], srv.timestamp[0] ? srv.timestamp : "?",
		         delta, via);
		state = buf;
		return true;
	}
	if (v == LEIA_SCAM_SERVED_ROTATION) {
		memcpy(p.factory.R, conv.R, sizeof(p.factory.R));
		snprintf(buf, sizeof(buf),
		         "source=served display config record (user: R only on this factory block, saved %s, R %.3f deg "
		         "from the factory R, %s)",
		         srv.timestamp[0] ? srv.timestamp : "?", delta, via);
		state = buf;
		return true;
	}
	why = std::string("the served record of logical ") + p.logical_id + " was refused: " +
	      leia_scam_served_verdict_str(v);
	return false;
}

/*!
 * Pick the calibration of @p p, in order (one WARN whenever the outcome
 * changes, naming the source that won and why the ones above it were skipped):
 *  1. the served display config record (leia_cnsdk_find_stereo_calibration):
 *     a mirror record replaces the whole lens model, a user record R only;
 *  2. the calibration app's provider (content://com.leiainc.calibrationapp.stereo,
 *     or its cached copy): R only, as before. Only a fallback: an OEM
 *     auto-launch policy blocks a cold start of that provider;
 *  3. the factory block.
 */
void
apply_user_calib_inner_locked(pair_desc &p)
{
	const leia_scam_factory_calib prev = p.factory;
	p.factory_explicit = false;
	p.calib_ref_w = p.ref_w;
	p.calib_ref_h = p.ref_h;
	p.calib_ref_what = "factory block reference";
	if (p.have_block) {
		p.factory = p.block_factory;
	}
	std::string served_why, served_state;
	if (apply_served_locked(p, served_why, served_state)) {
		const leia_scam_factory_calib of = oriented_factory(p);
		p.calibrated = leia_scam_stream_calib_from_factory(&of, p.array_w, p.array_h, p.cap_w, p.cap_h, p.crop_w,
		                                                   p.crop_h, p.rot, &p.stream);
		p.calib_source = p.calibrated ? CALIB_SOURCE_MEASURED : CALIB_SOURCE_UNKNOWN;
		const std::string state = served_state + "; calibration app provider and factory block skipped (the served "
		                                         "record wins)";
		if (state != p.user_calib_state) {
			p.user_calib_state = state;
			SCAM_LOG_W("leia stereo camera (android): %s pair (logical %s) calibration %s", p.front ? "front" : "rear",
			           p.logical_id, state.c_str());
		}
		return;
	}
	if (!p.have_block || p.ref_w == 0) {
		// No factory block: only a served mirror record could calibrate it.
		if (p.calibrated) {
			p.calibrated = false;
		}
		p.calib_source = CALIB_SOURCE_UNKNOWN;
		const std::string state = "source=none (raw only, ideal parallel pair downstream): served display config "
		                          "record skipped (" +
		                          served_why +
		                          "); calibration app provider skipped (it refines the factory block's R); factory "
		                          "block skipped (" +
		                          p.block_why + ")";
		if (state != p.user_calib_state) {
			p.user_calib_state = state;
			SCAM_LOG_W("leia stereo camera (android): %s pair (logical %s) calibration %s", p.front ? "front" : "rear",
			           p.logical_id, state.c_str());
		}
		return;
	}
	const bool disabled = !prop_bool("debug.dxr.leia.scam_user_calib", true);
	const int64_t now = clock_ns(CLOCK_MONOTONIC);
	if (!disabled && !p.user_calib_disabled && now < p.user_calib_next_query_ns && !p.user_calib_state.empty() &&
	    p.user_calib_state.rfind("source=served", 0) != 0) {
		p.factory = prev; // backing off an unreachable provider: keep the current source
		return;
	}
	p.user_calib_disabled = disabled;
	memcpy(p.factory.R, p.factory_R, sizeof(p.factory.R));
	std::string state;
	std::string age;
	char buf[400];
	uint32_t source = CALIB_SOURCE_FACTORY;
	if (disabled) {
		state = "source=factory (user calibration disabled by debug.dxr.leia.scam_user_calib=0)";
	} else {
		std::string json, detail;
		const user_calib_query q = query_user_calib(p.logical_id, json, detail);
		std::string why; // the provider's answer, when it gave no record
		leia_scam_user_calib_provider prov = LEIA_SCAM_PROVIDER_UNAVAILABLE;
		switch (q) {
		case user_calib_query::ROW: prov = LEIA_SCAM_PROVIDER_RECORD; break;
		case user_calib_query::NO_ROW:
			prov = LEIA_SCAM_PROVIDER_NO_RECORD;
			why = "no user calibration saved for this pair";
			break;
		case user_calib_query::NOT_INSTALLED:
			prov = LEIA_SCAM_PROVIDER_NO_RECORD;
			why = std::string("calibration app not installed or not visible: content://") + kUserCalibAuthority +
			      " does not resolve";
			break;
		case user_calib_query::UNREACHABLE:
			why = std::string("content://") + kUserCalibAuthority +
			      " unreachable: query returned null; the calibration app's process is not running and an OEM "
			      "self-start policy may block starting it for a provider query; next try in 30 s";
			p.user_calib_next_query_ns = now + kUserCalibUnreachableRetryNs;
			break;
		case user_calib_query::NO_JNI: why = "no JNI context to query the calibration app"; break;
		case user_calib_query::FAILED: why = "user calibration query failed: " + (detail.empty() ? "?" : detail); break;
		}
		const std::string cache_path = user_calib_cache_path(p.logical_id, p.block_sha256);
		std::string cached;
		int64_t cached_mtime = 0;
		const bool have_cache = prov == LEIA_SCAM_PROVIDER_UNAVAILABLE &&
		                        read_small_file(cache_path, cached, &cached_mtime);
		leia_scam_user_calib_choice c;
		leia_scam_user_calib_choose(prov, json.data(), json.size(), have_cache ? cached.data() : nullptr,
		                            have_cache ? cached.size() : 0, p.logical_id, p.main_id, p.sub_id,
		                            p.block_sha256, p.factory_R, &c);
		if (c.cache_write && json != p.user_calib_cached) {
			if (write_small_file(cache_path, json)) {
				p.user_calib_cached = json;
			} else {
				SCAM_LOG_I("leia stereo camera (android): could not cache the user calibration at %s",
				           cache_path.empty() ? "(no files dir)" : cache_path.c_str());
			}
		}
		if (c.cache_drop && !cache_path.empty() && remove(cache_path.c_str()) == 0) {
			p.user_calib_cached.clear();
		}
		const char *ts = c.rec.timestamp[0] != '\0' ? c.rec.timestamp : "?";
		const char *method = c.rec.method[0] != '\0' ? c.rec.method : "?";
		switch (c.source) {
		case LEIA_SCAM_USER_CALIB_SRC_PROVIDER:
			source = CALIB_SOURCE_MEASURED;
			memcpy(p.factory.R, c.rec.R, sizeof(p.factory.R));
			snprintf(buf, sizeof(buf),
			         "source=user-calibration (saved %s, method %s, R differs from the factory R by %.3f deg)", ts,
			         method, c.delta_deg);
			state = buf;
			break;
		case LEIA_SCAM_USER_CALIB_SRC_CACHE: {
			source = CALIB_SOURCE_MEASURED;
			memcpy(p.factory.R, c.rec.R, sizeof(p.factory.R));
			snprintf(buf, sizeof(buf),
			         "source=user-calibration, cached copy (saved %s, method %s, R differs from the factory R by "
			         "%.3f deg; provider: %s)",
			         ts, method, c.delta_deg, why.c_str());
			state = buf;
			const int64_t age_s = (int64_t)time(nullptr) - cached_mtime;
			snprintf(buf, sizeof(buf), "; cache written %lld s ago", (long long)(age_s > 0 ? age_s : 0));
			age = buf;
		} break;
		case LEIA_SCAM_USER_CALIB_SRC_FACTORY:
			if (c.considered) {
				const char *what = prov == LEIA_SCAM_PROVIDER_RECORD ? "user calibration" : "cached user calibration";
				if (c.parse_failed) {
					snprintf(buf, sizeof(buf), "source=factory (%s record does not parse)", what);
				} else {
					snprintf(buf, sizeof(buf), "source=factory (%s of %s ignored: %s%s%s)", what, ts,
					         leia_scam_user_calib_verdict_str(c.verdict), why.empty() ? "" : "; provider: ",
					         why.c_str());
				}
				state = buf;
			} else {
				state = "source=factory (" + why + ")";
			}
			break;
		}
	}
	const leia_scam_factory_calib p_oriented_tmp = oriented_factory(p);
	p.calibrated = leia_scam_stream_calib_from_factory(&p_oriented_tmp, p.array_w, p.array_h, p.cap_w, p.cap_h, p.crop_w,
	                                                   p.crop_h, p.rot, &p.stream);
	p.calib_source = p.calibrated ? source : CALIB_SOURCE_UNKNOWN;
	state = "rotation " + state + "; served display config record skipped (" + served_why + ")";
	if (state != p.user_calib_state) {
		p.user_calib_state = state;
		SCAM_LOG_W("leia stereo camera (android): %s pair (logical %s) calibration %s%s", p.front ? "front" : "rear",
		           p.logical_id, state.c_str(), age.c_str());
	}
}

//! FNV-1a over @p n bytes, continuing @p h.
uint64_t
fnv(uint64_t h, const void *data, size_t n)
{
	const uint8_t *b = (const uint8_t *)data;
	for (size_t i = 0; i < n; i++) {
		h ^= b[i];
		h *= 1099511628211ull;
	}
	return h;
}

/*!
 * What a client of @p p's calibration sees: the source that won (the
 * "source=..." token of the state line) and, when calibrated, the published
 * numbers. Never 0.
 */
uint64_t
calib_fingerprint(const pair_desc &p)
{
	uint64_t h = 1469598103934665603ull;
	const std::string &st = p.user_calib_state;
	const size_t at = st.find("source=");
	if (at != std::string::npos) {
		const size_t end = st.find_first_of(" ;,(", at);
		const std::string tag = st.substr(at, end == std::string::npos ? std::string::npos : end - at);
		h = fnv(h, tag.data(), tag.size());
	}
	const uint8_t cal = p.calibrated ? 1 : 0;
	h = fnv(h, &cal, 1);
	// The source token above already separates served / user-calibration / factory / none;
	// the reported source is hashed too, so a change of it always moves the generation.
	h = fnv(h, &p.calib_source, sizeof(p.calib_source));
	if (p.calibrated) {
		const leia_scam_stream_calib &c = p.stream;
		h = fnv(h, &c.width, sizeof(c.width));
		h = fnv(h, &c.height, sizeof(c.height));
		h = fnv(h, c.k, sizeof(c.k));
		h = fnv(h, c.d, sizeof(c.d));
		h = fnv(h, c.R_rl, sizeof(c.R_rl));
		h = fnv(h, c.T_rl_mm, sizeof(c.T_rl_mm));
		const uint8_t ls = c.left_is_sub ? 1 : 0;
		h = fnv(h, &ls, 1);
	}
	return h != 0 ? h : 1;
}

//! Publish every listed pair's generation for the runtime's lock-free poll.
void
publish_calib_gens_locked()
{
	for (size_t i = 0; i < g_pairs.size() && i < kMaxPairs; i++) {
		g_calib_gen_pub[i].store(g_pairs[i].calib_gen, std::memory_order_release);
		g_pair_facing_pub[i].store(g_pairs[i].front ? kFacingFront : kFacingRear, std::memory_order_release);
	}
	for (size_t i = g_pairs.size(); i < kMaxPairs; i++) {
		g_pair_facing_pub[i].store(0, std::memory_order_release); // no longer listed
	}
}

/*!
 * Pick the calibration of @p p (apply_user_calib_inner_locked) and move its
 * calibration generation when the source that won or the published numbers
 * changed: the runtime then re-reads stereo_camera_get_calibration, rebuilds
 * its rectifier and moves the frames' calibrationGeneration. The first pick
 * (before the pair is ever listed) only records the fingerprint.
 */
void
apply_user_calib_locked(pair_desc &p)
{
	apply_user_calib_inner_locked(p);
	const uint64_t fp = calib_fingerprint(p);
	if (p.calib_fp != 0 && fp != p.calib_fp) {
		p.calib_gen++;
		const leia_scam_stream_calib &c = p.stream;
		const double b = sqrt(c.T_rl_mm[0] * c.T_rl_mm[0] + c.T_rl_mm[1] * c.T_rl_mm[1] +
		                      c.T_rl_mm[2] * c.T_rl_mm[2]);
		SCAM_LOG_W("leia stereo camera (android): %s pair (logical %s): calibration generation %u -> %u "
		           "(%s, source %s; T (%.3f, %.3f, %.3f) mm, baseline %.3f mm, left fx %.2f px at %ux%u); the "
		           "runtime re-reads it",
		           p.front ? "front" : "rear", p.logical_id, p.calib_gen - 1, p.calib_gen,
		           p.calibrated ? "calibrated" : "raw only", calib_source_name(p.calib_source), p.calibrated ? c.T_rl_mm[0] : 0.0,
		           p.calibrated ? c.T_rl_mm[1] : 0.0, p.calibrated ? c.T_rl_mm[2] : 0.0, p.calibrated ? b : 0.0,
		           p.calibrated ? c.k[0][0] : 0.0, c.width, c.height);
	}
	p.calib_fp = fp;
	if (!g_pairs.empty() && &p >= &g_pairs.front() && &p <= &g_pairs.back()) {
		const size_t i = (size_t)(&p - &g_pairs.front());
		if (i < kMaxPairs) {
			g_calib_gen_pub[i].store(p.calib_gen, std::memory_order_release);
		}
	}
}

/*!
 * Read the display config from the display-config service (bounded by
 * @p timeout_ms, no lock held) and keep its stereoCalibrations section.
 * One WARN whenever the outcome changes. @p reason names the trigger.
 */
void
dcfg_refresh(int64_t timeout_ms, const char *reason)
{
	const int64_t t0 = clock_ns(CLOCK_MONOTONIC);
	std::string json, why;
	const bool read = leia_dcfg_read(timeout_ms, json, why);
	const double ms = (double)(clock_ns(CLOCK_MONOTONIC) - t0) / 1e6;
	std::vector<leia_scam_served_stereo> all(16);
	size_t n = 0;
	const bool parsed = read && leia_scam_served_parse_config(json.data(), json.size(), all.data(), all.size(), &n);
	all.resize(n);
	std::string outcome;
	if (!read) {
		outcome = "not read: " + why;
	} else if (!parsed) {
		outcome = "read, but the config does not parse (" + std::to_string(json.size()) + " bytes)";
	} else if (all.empty()) {
		outcome = "stereoCalibrations: none";
	} else {
		outcome = "stereoCalibrations:";
		for (const leia_scam_served_stereo &e : all) {
			outcome += std::string(" logical ") + e.logical_id + (e.block_sha256[0] != '\0' ? " (user" : " (mirror") +
			           ", saved " + (e.timestamp[0] != '\0' ? e.timestamp : "?") + ")";
		}
	}
	std::lock_guard<std::mutex> lk(g_dcfg_mu);
	if (parsed) {
		g_dcfg_state = DCFG_OK;
		g_dcfg_served = all;
		g_dcfg_why.clear();
	} else {
		// A failed read keeps a good earlier answer: the service did not say it changed.
		if (g_dcfg_state != DCFG_OK) {
			g_dcfg_state = DCFG_FAILED;
		}
		g_dcfg_why = read ? "the served config does not parse" : why;
	}
	// A read the calibration app asked for (DISPLAY_CONFIG_CHANGED) always logs: it is a
	// one-off event, and a silent re-read cannot be told from one that never ran.
	const bool asked = reason != nullptr && std::strncmp(reason, "DISPLAY_CONFIG_CHANGED", 22) == 0;
	if (outcome != g_dcfg_logged || asked) {
		g_dcfg_logged = outcome;
		SCAM_LOG_W("leia stereo camera (android): display config read from the display-config service (%s, "
		           "%.0f ms, bound %lld ms): %s",
		           reason, ms, (long long)timeout_ms, outcome.c_str());
	}
}

/*
 * Which camera ids the camera service reports in use, from its own
 * availability callbacks. Opening the logical pair while another client (the
 * tracking service) still streams one of its lenses makes the camera service
 * evict that client inside the vendor HAL, and on a phone-class device that
 * aborted the camera provider (SIGABRT in the CHI multicamera notify path)
 * every time, taking the tracking camera down with it. So the pair is opened
 * only once both lenses are free.
 */
std::mutex g_avail_mu;
std::condition_variable g_avail_cv;
std::vector<std::string> g_in_use;

void
avail_on(void *, const char *id)
{
	std::lock_guard<std::mutex> lk(g_avail_mu);
	g_in_use.erase(std::remove(g_in_use.begin(), g_in_use.end(), std::string(id)), g_in_use.end());
	g_avail_cv.notify_all();
}

void
avail_off(void *, const char *id)
{
	std::lock_guard<std::mutex> lk(g_avail_mu);
	if (std::find(g_in_use.begin(), g_in_use.end(), std::string(id)) == g_in_use.end()) {
		g_in_use.emplace_back(id);
	}
	g_avail_cv.notify_all();
}

ACameraManager_AvailabilityCallbacks g_avail_cb{nullptr, avail_on, avail_off};

/*
 * Retry triggers after a policy refusal (ACAMERA_ERROR_CAMERA_DISABLED): the
 * camera service calls onCameraAccessPrioritiesChanged when the access
 * priorities of camera clients change (AOSP: on process-state changes of
 * monitored uids; stated from knowledge, not verified on this OEM build), and
 * the availability callbacks fire when a camera is opened or closed. Each
 * bumps a generation; a refused open retries at once when one moved, and the
 * 250 ms poll stays as the fallback.
 */
std::atomic<uint64_t> g_access_gen{0};
//! The runtime's "may this process open a camera now?" (host slot), or NULL.
std::atomic<int32_t (*)(uint32_t)> g_camera_access{nullptr};
std::atomic<uint64_t> g_avail_gen{0};

void
access_changed(void *)
{
	g_access_gen++;
}

void
avail_on_ext(void *ctx, const char *id)
{
	avail_on(ctx, id);
	g_avail_gen++;
}

void
avail_off_ext(void *ctx, const char *id)
{
	avail_off(ctx, id);
	g_avail_gen++;
}

//! Zero-initialised storage, filled field by field in mgr(): the
//! physical-camera members are API 30 and are never named (they stay NULL).
ACameraManager_ExtendedAvailabilityCallbacks g_ext_cb;

ACameraManager *
mgr()
{
	if (g_mgr == nullptr) {
		g_mgr = ACameraManager_create();
		// Registered once, long before any open (enumerate scans first), so the
		// initial status of every camera has arrived by the time it is needed.
		// Extended (API 29): availability + access-priority changes (retry
		// triggers after a refusal). The plain callbacks if it is refused.
		g_ext_cb.availabilityCallbacks.context = nullptr;
		g_ext_cb.availabilityCallbacks.onCameraAvailable = avail_on_ext;
		g_ext_cb.availabilityCallbacks.onCameraUnavailable = avail_off_ext;
		g_ext_cb.onCameraAccessPrioritiesChanged = access_changed;
		if (g_mgr != nullptr && ACameraManager_registerExtendedAvailabilityCallback(g_mgr, &g_ext_cb) != ACAMERA_OK &&
		    ACameraManager_registerAvailabilityCallback(g_mgr, &g_avail_cb) != ACAMERA_OK) {
			SCAM_LOG_W("leia stereo camera (android): no camera availability callback; lenses are not checked "
			           "before an open");
		}
	}
	return g_mgr;
}

/*!
 * Wait until neither lens of @p d is in use, or @p timeout_ns, or @p abort.
 * Returns the id still in use ("" = both free).
 */
std::string
wait_lenses_free(const pair_desc &d, int64_t timeout_ns, const std::atomic<bool> &abort)
{
	auto busy = [&]() -> std::string {
		for (const char *id : {d.main_id, d.sub_id}) {
			if (std::find(g_in_use.begin(), g_in_use.end(), std::string(id)) != g_in_use.end()) {
				return id;
			}
		}
		return "";
	};
	const int64_t deadline = clock_ns(CLOCK_MONOTONIC) + timeout_ns;
	std::unique_lock<std::mutex> lk(g_avail_mu);
	for (;;) {
		std::string b = busy();
		const int64_t now = clock_ns(CLOCK_MONOTONIC);
		if (b.empty() || abort.load() || now >= deadline) {
			return b;
		}
		g_avail_cv.wait_for(lk, std::chrono::nanoseconds(std::min<int64_t>(deadline - now, 100 * kNsPerMs)));
	}
}

bool
get_i32(const ACameraMetadata *m, uint32_t tag, std::vector<int32_t> &out)
{
	ACameraMetadata_const_entry e{};
	if (ACameraMetadata_getConstEntry(m, tag, &e) != ACAMERA_OK || e.count == 0) {
		return false;
	}
	out.assign(e.data.i32, e.data.i32 + e.count);
	return true;
}

bool
get_u8(const ACameraMetadata *m, uint32_t tag, uint8_t *out)
{
	ACameraMetadata_const_entry e{};
	if (ACameraMetadata_getConstEntry(m, tag, &e) != ACAMERA_OK || e.count == 0) {
		return false;
	}
	*out = e.data.u8[0];
	return true;
}

/*!
 * One physical lens's ACAMERA_LENS_POSE_TRANSLATION (Android sensor-coordinate
 * axes, metres). False when it is absent or its reference cannot be compared
 * (UNDEFINED / AUTOMOTIVE); @p ref gets the reference (0 = primary camera,
 * the pre-P meaning when the tag is missing).
 */
bool
read_lens_pose(const char *cam_id, double out[3], uint8_t *ref)
{
	ACameraMetadata *m = nullptr;
	if (ACameraManager_getCameraCharacteristics(mgr(), cam_id, &m) != ACAMERA_OK || m == nullptr) {
		return false;
	}
	*ref = ACAMERA_LENS_POSE_REFERENCE_PRIMARY_CAMERA;
	get_u8(m, ACAMERA_LENS_POSE_REFERENCE, ref);
	ACameraMetadata_const_entry e{};
	const bool ok = ACameraMetadata_getConstEntry(m, ACAMERA_LENS_POSE_TRANSLATION, &e) == ACAMERA_OK &&
	                e.count >= 3 &&
	                (*ref == ACAMERA_LENS_POSE_REFERENCE_PRIMARY_CAMERA || *ref == ACAMERA_LENS_POSE_REFERENCE_GYROSCOPE);
	if (ok) {
		for (int i = 0; i < 3; i++) {
			out[i] = (double)e.data.f[i];
		}
	}
	ACameraMetadata_free(m);
	return ok;
}

bool
stream_supported(const ACameraMetadata *m, int32_t format, uint32_t w, uint32_t h)
{
	std::vector<int32_t> c;
	if (!get_i32(m, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, c)) {
		return false;
	}
	for (size_t i = 0; i + 3 < c.size(); i += 4) {
		if (c[i] == format && c[i + 1] == (int32_t)w && c[i + 2] == (int32_t)h &&
		    c[i + 3] == ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT) {
			return true;
		}
	}
	return false;
}

void
parse_size(const std::string &s, uint32_t *w, uint32_t *h)
{
	unsigned a = 0, b = 0;
	if (sscanf(s.c_str(), "%ux%u", &a, &b) == 2 && a >= 160 && b >= 120 && a <= 4096 && b <= 4096) {
		*w = a & ~1u;
		*h = b & ~1u;
	}
}

//! p.hal with its AF-mode list pointing into @p p itself.
leia_scam_hal_caps
hal_caps_of(const pair_desc &p)
{
	leia_scam_hal_caps h = p.hal;
	h.af_modes = p.af_modes;
	h.n_af_modes = p.n_af_modes;
	return h;
}

//! The default eye of @p p as the capture + crop + turn the source runs for it.
leia_scam_eye_geom
default_geom(const pair_desc &p)
{
	leia_scam_eye_geom g{};
	g.cap_w = p.cap_w;
	g.cap_h = p.cap_h;
	g.crop_w = p.crop_w;
	g.crop_h = p.crop_h;
	g.rot = p.rot;
	return g;
}

//! @p format output sizes of @p m with their minimum frame durations (0 = not listed).
[[maybe_unused]] std::vector<leia_scam_size>
output_sizes(const ACameraMetadata *m, int32_t format)
{
	std::vector<leia_scam_size> out;
	std::vector<int32_t> c;
	if (!get_i32(m, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, c)) {
		return out;
	}
	for (size_t i = 0; i + 3 < c.size(); i += 4) {
		if (c[i] == format && c[i + 3] == ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT &&
		    c[i + 1] > 0 && c[i + 2] > 0) {
			out.push_back({(uint32_t)c[i + 1], (uint32_t)c[i + 2], 0});
		}
	}
	ACameraMetadata_const_entry e{};
	if (ACameraMetadata_getConstEntry(m, ACAMERA_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, &e) == ACAMERA_OK) {
		for (uint32_t i = 0; i + 3 < e.count; i += 4) {
			if (e.data.i64[i] != format) {
				continue;
			}
			for (leia_scam_size &s : out) {
				if ((int64_t)s.w == e.data.i64[i + 1] && (int64_t)s.h == e.data.i64[i + 2]) {
					s.min_frame_duration_ns = e.data.i64[i + 3];
				}
			}
		}
	}
	return out;
}

/*!
 * Spec v8: the mode list and the control caps of @p p, from the lenses' and
 * the logical camera's characteristics (once the pair is described). One
 * WARN with the result. Knobs:
 *   debug.dxr.leia.scam_modes=0          list the default mode only (v7 behaviour)
 *   debug.dxr.leia.scam_max_stream=WxH   largest own-capture STREAM mode (rear default
 *                                        1920x1440; the front never reconfigures)
 *   debug.dxr.leia.scam_max_still=WxH    largest still from the JPEG output (default 4096 wide)
 *   debug.dxr.leia.scam_still=0          no JPEG still output in the session (rear)
 *   debug.dxr.leia.scam_front_controls=1 metering + exposure compensation on the front pair
 *   debug.dxr.leia.scam_hal_af=1         use the HAL's AF (CONTINUOUS / AUTO_ONCE) on a pair
 */
[[maybe_unused]] void
describe_v8_locked(ACameraManager *m, pair_desc &p)
{
	// Sizes both lenses list, with the larger of the two minimum frame durations.
	std::vector<leia_scam_size> sizes, jpegs;
	ACameraMetadata *mm = nullptr, *sm = nullptr;
	if (ACameraManager_getCameraCharacteristics(m, p.main_id, &mm) == ACAMERA_OK && mm != nullptr &&
	    ACameraManager_getCameraCharacteristics(m, p.sub_id, &sm) == ACAMERA_OK && sm != nullptr) {
		for (int32_t fmt : {(int32_t)AIMAGE_FORMAT_YUV_420_888, (int32_t)AIMAGE_FORMAT_JPEG}) {
			std::vector<leia_scam_size> &dst = fmt == AIMAGE_FORMAT_JPEG ? jpegs : sizes;
			const std::vector<leia_scam_size> a = output_sizes(mm, fmt), b = output_sizes(sm, fmt);
			for (const leia_scam_size &x : a) {
				for (const leia_scam_size &y : b) {
					if (x.w == y.w && x.h == y.h) {
						leia_scam_size s = x;
						s.min_frame_duration_ns =
						    (x.min_frame_duration_ns == 0 || y.min_frame_duration_ns == 0)
						        ? 0
						        : std::max(x.min_frame_duration_ns, y.min_frame_duration_ns);
						dst.push_back(s);
					}
				}
			}
		}
	}
	if (mm != nullptr) {
		ACameraMetadata_free(mm);
	}
	if (sm != nullptr) {
		ACameraMetadata_free(sm);
	}

	// The front pair is the head tracker's lens: no session change under it (no
	// reconfigure, no JPEG output on the tracking lens): its modes are cuts of
	// the default capture only, and a still there is the next stream pair.
	leia_scam_mode_policy pol{};
	pol.max_stream_w = kStreamMaxDefaultW;
	pol.max_stream_h = kStreamMaxDefaultH;
	parse_size(prop_str("debug.dxr.leia.scam_max_stream", ""), &pol.max_stream_w, &pol.max_stream_h);
	pol.max_still_w = kStillMaxDefaultW;
	pol.max_still_h = 0;
	parse_size(prop_str("debug.dxr.leia.scam_max_still", ""), &pol.max_still_w, &pol.max_still_h);
	pol.reconfigure_stream = !p.front;
	pol.still_output = !p.front && prop_bool("debug.dxr.leia.scam_still", true);
	pol.default_rate = 0.0f; // filled at enumerate time from the measured rates
	pol.own_rate = 0.0f;
	pol.max_stream_frame_ns = kStreamFrameNs;
	const leia_scam_eye_geom def = default_geom(p);
	if (prop_bool("debug.dxr.leia.scam_modes", true)) {
		p.n_modes = (uint32_t)leia_scam_build_modes(p.array_w, p.array_h, &def, sizes.data(), sizes.size(),
		                                            jpegs.data(), jpegs.size(), &pol, p.modes, LEIA_SCAM_MODES_MAX);
	} else {
		p.n_modes = (uint32_t)leia_scam_build_modes(p.array_w, p.array_h, &def, nullptr, 0, nullptr, 0, &pol,
		                                            p.modes, 1);
	}
	p.still_out = -1;
#ifdef XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_STILL
	// The session carries the JPEG outputs only when a still can be asked for.
	for (uint32_t i = 0; i < p.n_modes; i++) {
		if (p.modes[i].source == LEIA_SCAM_SRC_STILL_OUTPUT) {
			p.still_out = (int)i;
		}
	}
#endif

	// Controls: the logical camera's characteristics (AF, AE and the lens are
	// controlled through it); the main lens stands in for a missing lens key.
	leia_scam_hal_caps h{};
	p.n_af_modes = 0;
	ACameraMetadata *lm = nullptr;
	if (ACameraManager_getCameraCharacteristics(m, p.logical_id, &lm) == ACAMERA_OK && lm != nullptr) {
		ACameraMetadata_const_entry e{};
		if (ACameraMetadata_getConstEntry(lm, ACAMERA_CONTROL_AF_AVAILABLE_MODES, &e) == ACAMERA_OK) {
			for (uint32_t i = 0; i < e.count && p.n_af_modes < sizeof(p.af_modes); i++) {
				p.af_modes[p.n_af_modes++] = e.data.u8[i];
			}
		}
		const char *lens_ids[2] = {p.logical_id, p.main_id};
		for (const char *id : lens_ids) {
			ACameraMetadata *x = nullptr;
			if (id == p.logical_id) {
				x = lm;
			} else if (ACameraManager_getCameraCharacteristics(m, id, &x) != ACAMERA_OK) {
				x = nullptr;
			}
			if (x == nullptr) {
				continue;
			}
			if (!h.have_min_focus_distance &&
			    ACameraMetadata_getConstEntry(x, ACAMERA_LENS_INFO_MINIMUM_FOCUS_DISTANCE, &e) == ACAMERA_OK &&
			    e.count > 0) {
				h.min_focus_distance = e.data.f[0];
				h.have_min_focus_distance = true;
				uint8_t cal = 0;
				if (get_u8(x, ACAMERA_LENS_INFO_FOCUS_DISTANCE_CALIBRATION, &cal)) {
					h.focus_distance_calibration = cal;
				}
			}
			if (x != lm) {
				ACameraMetadata_free(x);
			}
		}
		uint8_t sync = 0;
		p.sync_type = get_u8(lm, ACAMERA_LOGICAL_MULTI_CAMERA_SENSOR_SYNC_TYPE, &sync) ? (int)sync : -1;
		std::vector<int32_t> v;
		if (get_i32(lm, ACAMERA_REQUEST_AVAILABLE_CAPABILITIES, v)) {
			h.manual_sensor = std::find(v.begin(), v.end(), (int32_t)ACAMERA_REQUEST_AVAILABLE_CAPABILITIES_MANUAL_SENSOR) !=
			                  v.end();
		}
		if (get_i32(lm, ACAMERA_CONTROL_MAX_REGIONS, v) && v.size() >= 3) {
			h.max_regions_ae = v[0];
			h.max_regions_af = v[2];
		}
		if (get_i32(lm, ACAMERA_CONTROL_AE_COMPENSATION_RANGE, v) && v.size() >= 2) {
			h.ae_comp_min = v[0];
			h.ae_comp_max = v[1];
		}
		if (ACameraMetadata_getConstEntry(lm, ACAMERA_CONTROL_AE_COMPENSATION_STEP, &e) == ACAMERA_OK && e.count > 0) {
			h.ae_comp_step_num = e.data.r[0].numerator;
			h.ae_comp_step_den = e.data.r[0].denominator;
		}
		if (get_i32(lm, ACAMERA_SENSOR_INFO_ACTIVE_ARRAY_SIZE, v) && v.size() >= 4) {
			p.log_aw = (uint32_t)v[2];
			p.log_ah = (uint32_t)v[3];
		}
		ACameraMetadata_free(lm);
	}
	if (p.log_aw == 0) {
		p.log_aw = p.array_w; // a logical camera without its own array uses its main lens's
		p.log_ah = p.array_h;
	}
	p.hal = h;
	p.hal.af_modes = nullptr;
	const leia_scam_hal_caps hc = hal_caps_of(p);
	p.hal_af = prop_bool("debug.dxr.leia.scam_hal_af", false);
	leia_scam_control_caps_from_hal(&hc, p.hal_af, p.front, prop_bool("debug.dxr.leia.scam_front_controls", false),
	                                &p.ctl_caps);
	p.default_focus_d = kDefaultFocusD;
	{
		const std::string d = prop_str("debug.dxr.leia.scam_default_focus_d", "");
		const double v = d.empty() ? -1.0 : atof(d.c_str());
		if (v >= 0.0 && v <= 50.0) {
			p.default_focus_d = (float)v;
		}
	}
	p.fixed_focus = h.have_min_focus_distance && h.min_focus_distance <= 0.0f;

	std::string ml;
	for (uint32_t i = 0; i < p.n_modes; i++) {
		const leia_scam_mode &md = p.modes[i];
		const bool same = md.geom.cap_w == p.cap_w && md.geom.cap_h == p.cap_h;
		char buf[160];
		(void)same;
		snprintf(buf, sizeof(buf), "%s%ux%u %s%s (%s %ux%u%s)", i == 0 ? "" : ", ", md.eye_w, md.eye_h,
		         (md.flags & LEIA_SCAM_MODE_STREAM) ? "stream" : "",
		         (md.flags & LEIA_SCAM_MODE_STILL) ? ((md.flags & LEIA_SCAM_MODE_STREAM) ? "+still" : "still") : "",
		         md.source == LEIA_SCAM_SRC_DEFAULT_CAPTURE ? "default capture"
		         : md.source == LEIA_SCAM_SRC_OWN_CAPTURE   ? "own capture"
		                                                    : "JPEG output",
		         md.geom.cap_w, md.geom.cap_h, md.geom.crop_w != md.geom.cap_w ? ", columns cropped" : "");
		ml += buf;
	}
	const leia_scam_control_caps &cc = p.ctl_caps;
	SCAM_LOG_W("leia stereo camera (android): %s pair v8: sensor sync %s; %u mode(s): %s; %zu YUV / %zu JPEG "
	           "size(s) on both lenses; controls 0x%x (focus modes 0x%x, %s, default %.2f D, min focus %.2f D %s%s, EV %.2f..%.2f "
	           "step %.3f)%s",
	           p.front ? "front" : "rear",
	           p.sync_type == kSensorSyncCalibrated    ? "CALIBRATED"
	           : p.sync_type == kSensorSyncApproximate ? "APPROXIMATE"
	                                                   : "not declared",
	           p.n_modes, ml.c_str(), sizes.size(), jpegs.size(), cc.supported_controls,
	           cc.supported_focus_modes,
	           p.hal_af ? "HAL AF (debug.dxr.leia.scam_hal_af=1)"
	                    : "AF off, one logical distance drives both lenses",
	           p.default_focus_d, h.min_focus_distance,
	           h.focus_distance_calibration == 2   ? "calibrated"
	           : h.focus_distance_calibration == 1 ? "approximate"
	                                               : "uncalibrated",
	           p.fixed_focus ? ", fixed focus" : "", cc.exposure_compensation_min_ev, cc.exposure_compensation_max_ev,
	           cc.exposure_compensation_step_ev,
	           p.front ? "; tracking-shared: only cuts of the default capture (no reconfigure, no JPEG output on "
	                     "the tracking lens), exposure controls only with debug.dxr.leia.scam_front_controls=1"
	                   : "");
}

bool
left_is_sub(const pair_desc &p);

//! The factory block in the convention the HAL's lens poses chose (pose_orient).
leia_scam_factory_calib
oriented_factory(const pair_desc &p)
{
	leia_scam_factory_calib f = p.factory;
	if (p.pose_orient == 1 && !p.factory_explicit) {
		leia_scam_factory_swap_convention(&f);
	}
	return f;
}

/*!
 * Read the factory block of @p p (its logical id and both lenses) and derive
 * everything from it. While the block is not readable yet (#505) the read
 * is only recorded in p.block_retry and nothing else changes; once the
 * verdict is final the pair is described, logged and listed.
 */
void
describe_pair_locked(ACameraManager *m, pair_desc &p)
{
	uint32_t want_w = 1280, want_h = 720;
	parse_size(prop_str("debug.dxr.leia.scam_size", ""), &want_w, &want_h);
	const std::string swap = prop_str("debug.dxr.leia.scam_swap", "auto");
	std::vector<uint32_t> ref_sizes;

	// Factory block: on the logical id and on the main lens only.
	const char *suffix = p.front ? "eeprom3d_front" : "eeprom3d_rear";
	const std::string full = prop_str("debug.dxr.leia.scam_calib_key_prefix", kCalibKeyPrefix) + suffix;
	// The physical lenses are read explicitly by their own ids: the HAL
	// publishes the block on the main lens (tablets: front = lens 1, rear =
	// lens 0), and the logical id does not always carry it.
	const std::string a = p.lens_a, b = p.lens_b;
	std::vector<uint8_t> blk;
	std::string key, why;
	leia_scam_block_read reads[3];
	reads[0] = read_vendor_block(p.logical_id, full.c_str(), suffix, blk, &key, &why);
	bool have = reads[0] == LEIA_SCAM_BLOCK_READ_FOUND;
	std::vector<uint8_t> tmp;
	std::string lens_key;
	reads[1] = read_vendor_block(a.c_str(), full.c_str(), suffix, tmp, &lens_key, &why);
	const bool a_has = reads[1] == LEIA_SCAM_BLOCK_READ_FOUND;
	reads[2] = a_has ? LEIA_SCAM_BLOCK_READ_ABSENT
	                 : read_vendor_block(b.c_str(), full.c_str(), suffix, tmp, &lens_key, &why);
	const bool b_has = !a_has && reads[2] == LEIA_SCAM_BLOCK_READ_FOUND;
	const std::string main_id = b_has ? b : a, sub_id = b_has ? a : b;
	if (!have && (a_has || b_has)) {
		blk = tmp;
		key = lens_key;
		have = true;
	}
	const leia_scam_block_read combined = leia_scam_block_read_combine(reads, 3);
	const leia_scam_block_verdict verdict =
	    leia_scam_block_retry_step(&p.block_retry, combined, clock_ns(CLOCK_MONOTONIC));
	if (verdict == LEIA_SCAM_BLOCK_PENDING) {
		// #505: not readable yet. Nothing is derived (or listed) from an empty
		// read: the pair stays unlisted until the block is read, or the retry
		// gives up, and only then is it described.
		if (p.block_deferred_reason != (int)combined) {
			p.block_deferred_reason = (int)combined;
			if (combined == LEIA_SCAM_BLOCK_READ_NO_PERMISSION) {
				SCAM_LOG_W("leia stereo camera (android): %s pair (logical %s): factory block read deferred: "
				           "this process lacks android.permission.CAMERA, so the camera service hides the "
				           "vendor key %s from its characteristics; the pair is not listed until the "
				           "permission is granted (checked on every enumerate), then it appears CALIBRATED",
				           p.front ? "front" : "rear", p.logical_id, full.c_str());
			} else if (combined == LEIA_SCAM_BLOCK_READ_NO_JNI) {
				SCAM_LOG_W("leia stereo camera (android): %s pair (logical %s): factory block read deferred: "
				           "CNSDK host context not ready (leia_cnsdk_get_jni has no JavaVM / Context yet); "
				           "the pair is not listed until it is read, retrying every %lld ms for up to %lld s",
				           p.front ? "front" : "rear", p.logical_id,
				           (long long)(LEIA_SCAM_BLOCK_RETRY_PERIOD_NS / kNsPerMs),
				           (long long)(LEIA_SCAM_BLOCK_NO_JNI_LIMIT_NS / (1000 * kNsPerMs)));
			} else {
				SCAM_LOG_W("leia stereo camera (android): %s pair (logical %s): factory block read deferred: %s; "
				           "the pair is not listed until it is read, %u attempts at most",
				           p.front ? "front" : "rear", p.logical_id, why.c_str(), LEIA_SCAM_BLOCK_MAX_FAILED);
			}
		}
		return;
	}
	if (verdict == LEIA_SCAM_BLOCK_NONE) {
		why = "absent: the characteristics of logical " + std::string(p.logical_id) + ", lens " + a + " and lens " +
		      b + " were read and none has " + full;
	} else if (verdict == LEIA_SCAM_BLOCK_GAVE_UP) {
		char buf[200];
		snprintf(buf, sizeof(buf), "never readable after %u attempts over %.1f s: ", p.block_retry.attempts,
		         (double)(clock_ns(CLOCK_MONOTONIC) - p.block_retry.first_ns) / 1e9);
		why = buf + (combined == LEIA_SCAM_BLOCK_READ_NO_JNI ? std::string("no CNSDK host context (JavaVM / Context)")
		                                                     : why);
	}
	snprintf(p.main_id, sizeof(p.main_id), "%s", main_id.c_str());
	snprintf(p.sub_id, sizeof(p.sub_id), "%s", sub_id.c_str());

	ACameraMetadata *mm = nullptr;
	if (ACameraManager_getCameraCharacteristics(m, p.main_id, &mm) == ACAMERA_OK && mm != nullptr) {
		std::vector<int32_t> arr;
		if (get_i32(mm, ACAMERA_SENSOR_INFO_ACTIVE_ARRAY_SIZE, arr) && arr.size() >= 4) {
			// NDK layout: xmin, ymin, width, height.
			p.array_w = (uint32_t)arr[2];
			p.array_h = (uint32_t)arr[3];
		}
		p.crop_w = want_w;
		p.crop_h = want_h;
		p.eye_w = want_w;
		p.eye_h = want_h;
		p.cap_w = want_w;
		p.cap_h = want_h;
		const uint32_t w43 = want_w, h43 = (want_w * 3 / 4) & ~1u;
		ACameraMetadata *sm = nullptr;
		bool sub_ok = false;
		if (ACameraManager_getCameraCharacteristics(m, p.sub_id, &sm) == ACAMERA_OK && sm != nullptr) {
			sub_ok = stream_supported(sm, AIMAGE_FORMAT_YUV_420_888, w43, h43);
			ACameraMetadata_free(sm);
		}
		if (h43 >= want_h && stream_supported(mm, AIMAGE_FORMAT_YUV_420_888, w43, h43) && sub_ok) {
			p.cap_h = h43;
		} else if (!stream_supported(mm, AIMAGE_FORMAT_YUV_420_888, want_w, want_h)) {
			SCAM_LOG_W("leia stereo camera (android): %ux%u not listed for lens %s; trying it anyway",
			           want_w, want_h, p.main_id);
		}
		std::vector<int32_t> so;
		if (get_i32(mm, ACAMERA_SENSOR_ORIENTATION, so)) {
			p.sensor_orientation = so[0];
			p.have_sensor_orientation = true;
		}
		// Candidate calibration reference sizes: every listed YUV / JPEG output.
		std::vector<int32_t> cfg;
		if (get_i32(mm, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, cfg)) {
			for (size_t i = 0; i + 3 < cfg.size(); i += 4) {
				if ((cfg[i] == AIMAGE_FORMAT_YUV_420_888 || cfg[i] == AIMAGE_FORMAT_JPEG) &&
				    cfg[i + 3] == ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT && cfg[i + 1] > 0 &&
				    cfg[i + 2] > 0) {
					ref_sizes.push_back((uint32_t)cfg[i + 1]);
					ref_sizes.push_back((uint32_t)cfg[i + 2]);
				}
			}
		}
		ACameraMetadata_free(mm);
	}

	leia_scam_factory_calib raw{};
	double ref_off = 0.0;
	if (have && leia_scam_factory_calib_parse(blk.data(), blk.size(), &raw) && p.array_w > 0) {
		// 1. The size the block is expressed at, then the block at the array.
		const std::string ref = prop_str("debug.dxr.leia.scam_calib_ref", "auto");
		ref_off = leia_scam_pick_calib_reference(&raw, p.array_w, p.array_h, ref_sizes.data(),
		                                         ref_sizes.size() / 2, &p.ref_w, &p.ref_h);
		if (ref == "array") {
			p.ref_w = p.array_w;
			p.ref_h = p.array_h;
		} else if (ref != "auto") {
			parse_size(ref, &p.ref_w, &p.ref_h);
		}
		leia_scam_factory_to_array(&raw, p.ref_w, p.ref_h, p.array_w, p.array_h, &p.factory);
		// 2. Lenses stacked along the sensor's y axis: turn each eye so the
		// pair is side by side, by the sensor orientation (upright in the
		// device's natural orientation).
		if (leia_scam_factory_is_vertical(&p.factory)) {
			p.rot = (p.sensor_orientation == 90 || p.sensor_orientation == 270) ? (uint32_t)p.sensor_orientation
			                                                                    : 90u;
		}
	}
	{
		const std::string r = prop_str("debug.dxr.leia.scam_rotate", "auto");
		if (r == "0" || r == "90" || r == "180" || r == "270") {
			p.rot = (uint32_t)atoi(r.c_str());
		}
	}
	if (p.rot == 90 || p.rot == 270) {
		p.eye_w = p.crop_h;
		p.eye_h = p.crop_w;
	}
	// 3. Eye order: the HAL's own lens poses say which lens is on the camera's
	// left. A block written in the other convention (x_main = R x_sub + T, as
	// on a phone-class front module) disagrees with them and is swapped here,
	// before anything is derived from it. Poses that do not reproduce the
	// block's baseline are not this pair's geometry and decide nothing (an
	// Android 12 tablet publishes 10.1 mm, on the wrong side, for a 15.0 mm
	// pair). No usable poses: the block decides alone.
	{
		uint8_t ref_m = 0, ref_s = 0;
		p.have_pose = read_lens_pose(p.main_id, p.pose_main, &ref_m) &&
		              read_lens_pose(p.sub_id, p.pose_sub, &ref_s) && ref_m == ref_s;
		p.pose_ref = ref_m;
	}
	if (p.ref_w != 0 && p.have_pose && p.have_sensor_orientation &&
	    prop_bool("debug.dxr.leia.scam_pose", true)) {
		leia_scam_factory_calib probe = p.factory;
		int block_side = 0;
		p.pose_orient = leia_scam_factory_orient_by_pose(&probe, p.pose_main, p.pose_sub, p.front,
		                                                 p.sensor_orientation, p.rot, &p.pose_eval, &block_side);
		const leia_scam_pose_eval &e = p.pose_eval;
		const char *verdict = p.pose_orient == 1   ? "they disagree with the block: reading it as x_main = R x_sub + T"
		                      : p.pose_orient == 0 ? "they agree with the block"
		                      : e.why == LEIA_SCAM_POSE_LENGTH
		                          ? "they decide NOTHING: not this pair's geometry (length off the calibrated baseline)"
		                      : e.why == LEIA_SCAM_POSE_OFF_AXIS   ? "they decide NOTHING: offset not along the published x axis"
		                      : e.why == LEIA_SCAM_POSE_NOT_PUBLISHED ? "they decide NOTHING: not published"
		                                                              : "they decide NOTHING";
		SCAM_LOG_W("leia stereo camera (android): %s pair eye order from the HAL's lens poses (reference %s): "
		           "main %s at (%.1f, %.1f, %.1f) mm, sub %s at (%.1f, %.1f, %.1f) mm; sub - main in the published "
		           "frame (%s, then turned %d deg cw = turn %u - sensor orientation %d) = (%+.1f, %+.1f) mm, axis "
		           "x, |sub - main| %.1f mm = %.0f %% of the calibrated baseline %.1f mm (must be %.0f..%.0f %%) "
		           "-> poses put sub at %s, the block at %s x; %s",
		           p.front ? "front" : "rear", p.pose_ref == ACAMERA_LENS_POSE_REFERENCE_GYROSCOPE ? "GYROSCOPE"
		                                                                                         : "PRIMARY_CAMERA",
		           p.main_id, p.pose_main[0] * 1e3, p.pose_main[1] * 1e3, p.pose_main[2] * 1e3, p.sub_id,
		           p.pose_sub[0] * 1e3, p.pose_sub[1] * 1e3, p.pose_sub[2] * 1e3,
		           p.front ? "front: x mirrored, y down" : "rear: y down", e.turn_deg, p.rot, p.sensor_orientation,
		           e.offset_mm[0], e.offset_mm[1], e.length_mm, e.ratio * 100.0,
		           leia_scam_factory_baseline_mm(&p.factory), (1.0 - LEIA_SCAM_POSE_BASELINE_TOL) * 100.0,
		           (1.0 + LEIA_SCAM_POSE_BASELINE_TOL) * 100.0,
		           e.side > 0 ? "+x" : e.side < 0 ? "-x" : "(no decision)", block_side > 0 ? "+" : "-", verdict);
	}
	if (p.ref_w != 0) {
		const leia_scam_factory_calib of = oriented_factory(p);
		p.calibrated = leia_scam_stream_calib_from_factory(&of, p.array_w, p.array_h, p.cap_w, p.cap_h,
		                                                   p.crop_w, p.crop_h, p.rot, &p.stream);
		p.block_hash = leia_scam_block_hash(blk.data(), blk.size());
		p.have_block = true;
		leia_scam_sha256(blk.data(), blk.size(), p.block_sha256);
		memcpy(p.factory_R, p.factory.R, sizeof(p.factory_R));
		p.block_factory = p.factory;
	}
	if (swap == "0" || swap == "1") {
		p.swap_override = true;
		p.swap_value = swap == "1";
	}
	const bool eff_sub = left_is_sub(p);
	const char *order_src = p.swap_override ? "forced by debug.dxr.leia.scam_swap"
	                        : !p.calibrated  ? "assumed, no calibration"
	                        : p.pose_orient == 1 ? "HAL lens poses; block convention swapped"
	                        : p.pose_orient == 0 ? "HAL lens poses agree with the block"
	                        : p.have_pose && p.pose_eval.why == LEIA_SCAM_POSE_LENGTH
	                            ? "factory block; HAL lens poses ignored, their length is not the calibrated baseline"
	                            : "factory block; no usable lens poses";
	SCAM_LOG_W(
	    "leia stereo camera (android): %s pair = logical %s, main lens %s, sub lens %s, array %ux%u, eye "
	    "%ux%u (captured %ux%u, cropped %ux%u, turned %u deg cw, sensor orientation %d), factory block %s "
	    "(%zu bytes, %s, expressed at %ux%u, principal points %.1f %% off its centre) -> %s, baseline %.2f mm, "
	    "SBS left = %s lens %s (%s)",
	    p.front ? "front" : "rear", p.logical_id, p.main_id, p.sub_id, p.array_w, p.array_h, p.eye_w, p.eye_h,
	    p.cap_w, p.cap_h, p.crop_w, p.crop_h, p.rot, p.sensor_orientation, have ? "found" : "MISSING",
	    blk.size(), have ? key.c_str() : suffix, p.ref_w, p.ref_h, ref_off * 100.0,
	    p.calibrated ? "CALIBRATED" : "raw only",
	    p.calibrated ? leia_scam_factory_baseline_mm(&p.factory) : 0.0,
	    eff_sub ? "sub" : "main", eff_sub ? p.sub_id : p.main_id, order_src);
#ifdef LEIA_SCAM_V8
	describe_v8_locked(m, p); // built against pre-v8 headers: one mode, no controls, as before
#endif
	p.block_why = have ? std::string() : why;
	// The served display config record, the calibration app's user rotation,
	// or the factory block (logs the source that won and why the higher ones
	// were skipped). Without a block only a served mirror record can calibrate.
	apply_user_calib_locked(p);
}

//! Is any pair still waiting for its factory block (#505)?
bool
any_pending_locked()
{
	return std::any_of(g_pairs.begin(), g_pairs.end(),
	                   [](const pair_desc &q) { return q.block_retry.verdict == LEIA_SCAM_BLOCK_PENDING; });
}

/*!
 * #505: read the factory block again for every pair still pending, when its
 * retry is due. Runs on every enumerate (the runtime re-enumerates at most
 * once a second on a client's enumerate and every ~2 s while one listens for
 * camera events), open, get_calibration and tracking-lens query.
 *
 * The runtime keeps a camera's FIRST description (flags included) until the
 * service restarts, and a camera's device_identity carries the block's hash,
 * so a pair is never listed raw and later upgraded: while any pair is pending
 * none is listed (indices stay stable), and once all are final they appear as
 * NEW cameras, which makes the runtime fetch their calibration and send
 * XrEventDataStereoCamerasChangedDXR to every listening client.
 */
void
retry_pending_locked()
{
	if (!any_pending_locked()) {
		return;
	}
	ACameraManager *m = mgr();
	const int64_t now = clock_ns(CLOCK_MONOTONIC);
	for (pair_desc &p : g_pairs) {
		if (m != nullptr && leia_scam_block_retry_due(&p.block_retry, now)) {
			describe_pair_locked(m, p);
		}
	}
	if (any_pending_locked()) {
		return;
	}
	std::string v;
	for (const pair_desc &q : g_pairs) {
		char buf[160];
		snprintf(buf, sizeof(buf), "%s%s pair %s after %u read(s)", v.empty() ? "" : ", ", q.front ? "front" : "rear",
		         q.block_retry.verdict == LEIA_SCAM_BLOCK_HAVE   ? "CALIBRATED from the factory block"
		         : q.block_retry.verdict == LEIA_SCAM_BLOCK_NONE ? "raw only (no factory block)"
		                                                         : "raw only (factory block never readable)",
		         q.block_retry.attempts);
		v += buf;
	}
	SCAM_LOG_W("leia stereo camera (android): factory block retry finished: %s; listing the cameras now",
	           v.c_str());
	publish_calib_gens_locked();
}

void
scan_locked()
{
	if (g_scanned) {
		retry_pending_locked();
		return;
	}
	g_scanned = true;
	if (!prop_bool("debug.dxr.leia.scam", true)) {
		SCAM_LOG_W("leia stereo camera (android): disabled by debug.dxr.leia.scam=0");
		return;
	}
	ACameraManager *m = mgr();
	if (m == nullptr) {
		return;
	}

	// The logical pairs are hidden from the camera id list on these devices,
	// so probe ids directly (cheap: an absent id fails at once).
	for (int id = 0; id < 16; id++) {
		char ids[16];
		snprintf(ids, sizeof(ids), "%d", id);
		ACameraMetadata *meta = nullptr;
		if (ACameraManager_getCameraCharacteristics(m, ids, &meta) != ACAMERA_OK || meta == nullptr) {
			continue;
		}
		size_t nphys = 0;
		const char *const *phys = nullptr;
		if (!ACameraMetadata_isLogicalMultiCamera(meta, &nphys, &phys) || nphys != 2) {
			ACameraMetadata_free(meta);
			continue;
		}
		uint8_t facing = 0xff;
		get_u8(meta, ACAMERA_LENS_FACING, &facing);
		pair_desc p;
		snprintf(p.logical_id, sizeof(p.logical_id), "%s", ids);
		p.front = facing == ACAMERA_LENS_FACING_FRONT;
		if (!p.front && facing != ACAMERA_LENS_FACING_BACK) {
			ACameraMetadata_free(meta);
			continue;
		}
		snprintf(p.lens_a, sizeof(p.lens_a), "%s", phys[0]);
		snprintf(p.lens_b, sizeof(p.lens_b), "%s", phys[1]);
		ACameraMetadata_free(meta);
		if ((p.front && !g_pairs.empty() && g_pairs[0].front) ||
		    (!p.front && std::any_of(g_pairs.begin(), g_pairs.end(), [](const pair_desc &q) { return !q.front; }))) {
			continue; // one pair per facing
		}
		if (!p.front && !prop_bool("debug.dxr.leia.scam_rear", true)) {
			continue;
		}
		describe_pair_locked(m, p);
		if (p.front) {
			g_pairs.insert(g_pairs.begin(), p);
		} else {
			g_pairs.push_back(p);
		}
	}
	if (g_pairs.empty()) {
		SCAM_LOG_W("leia stereo camera (android): no logical stereo pair found");
	}
	publish_calib_gens_locked();
	g_user_calib_read_ns = clock_ns(CLOCK_MONOTONIC);
}

/*!
 * Re-read the user calibration on enumerate (at most once a second), so a
 * record the calibration app saved after the scan takes effect without a
 * restart. A camera already open keeps the calibration it was opened with.
 */
void
refresh_user_calib_locked()
{
	const int64_t now = clock_ns(CLOCK_MONOTONIC);
	if (now - g_user_calib_read_ns < kUserCalibRereadNs) {
		return;
	}
	g_user_calib_read_ns = now;
	for (pair_desc &p : g_pairs) {
		apply_user_calib_locked(p);
	}
	publish_calib_gens_locked();
}

/*
 * The direct display-config read's triggers: the first listing (synchronous,
 * bounded), then a worker that re-reads on request — every camera open (the
 * fallback that works with every calibration app, including the ones that
 * send no broadcast) and every DISPLAY_CONFIG_CHANGED broadcast — and
 * re-applies the pairs' calibration, which moves a pair's generation only when
 * what it publishes changed.
 */
std::mutex g_dcfg_init_mu;
bool g_dcfg_first_done = false;
std::mutex g_dcfg_req_mu;
std::condition_variable g_dcfg_req_cv;
bool g_dcfg_req = false;
std::string g_dcfg_req_reason;

void
dcfg_request(const std::string &reason)
{
	std::lock_guard<std::mutex> lk(g_dcfg_req_mu);
	g_dcfg_req_reason = g_dcfg_req ? g_dcfg_req_reason + " + " + reason : reason;
	g_dcfg_req = true;
	g_dcfg_req_cv.notify_one();
}

//! The receiver's thread: the calibration app wrote the display config.
void
dcfg_on_change(const char *what)
{
	const std::string w = what != nullptr && what[0] != '\0' ? what : "?";
	SCAM_LOG_W("leia stereo camera (android): DISPLAY_CONFIG_CHANGED (what=%s): re-reading the display config",
	           w.c_str());
	dcfg_request("DISPLAY_CONFIG_CHANGED what=" + w);
}

void
dcfg_worker()
{
	for (;;) {
		std::string reason;
		{
			std::unique_lock<std::mutex> lk(g_dcfg_req_mu);
			g_dcfg_req_cv.wait(lk, [] { return g_dcfg_req; });
			reason = g_dcfg_req_reason;
			g_dcfg_req = false;
		}
		dcfg_refresh(kDcfgReadMs, reason.c_str());
		std::lock_guard<std::mutex> lk(g_mu);
		if (!g_scanned || any_pending_locked()) {
			continue; // the first listing applies it
		}
		size_t moved = 0;
		for (pair_desc &p : g_pairs) {
			const uint32_t before = p.calib_gen;
			apply_user_calib_locked(p);
			moved += p.calib_gen != before ? 1 : 0;
		}
		publish_calib_gens_locked();
		if (moved == 0) {
			SCAM_LOG_W("leia stereo camera (android): display config re-read (%s): calibration of every pair "
			           "unchanged; generations stay",
			           reason.c_str());
		}
	}
}

/*!
 * Before the pairs are first listed: read the display config from the
 * display-config service, bounded by kDcfgFirstReadMs (a timeout lists them
 * with what else applies and the source line says why), register the
 * DISPLAY_CONFIG_CHANGED receiver and start the re-read worker. Retried on the
 * next call while the host's JavaVM / Context is not published yet (the pairs
 * are not listed before that either, #505). No lock held.
 */
void
dcfg_first()
{
	std::lock_guard<std::mutex> lk(g_dcfg_init_mu);
	if (g_dcfg_first_done) {
		return;
	}
	if (!prop_bool("debug.dxr.leia.scam_served_calib", true)) {
		g_dcfg_first_done = true;
		return;
	}
	void *vm = nullptr, *ctx = nullptr;
	if (!leia_cnsdk_get_jni(&vm, &ctx) || vm == nullptr || ctx == nullptr) {
		return;
	}
	g_dcfg_first_done = true;
	dcfg_refresh(kDcfgFirstReadMs, "before the first listing");
	std::string why;
	if (leia_dcfg_watch(dcfg_on_change, why)) {
		SCAM_LOG_W("leia stereo camera (android): listening for com.leiainc.calibrationapp.DISPLAY_CONFIG_CHANGED; "
		           "the display config is also re-read on every camera open");
	} else {
		SCAM_LOG_W("leia stereo camera (android): no DISPLAY_CONFIG_CHANGED receiver (%s); the display config is "
		           "re-read on every camera open only",
		           why.c_str());
	}
	// The worker (and the receiver's native callback) live as long as the
	// process: keep this .so mapped even if the runtime ever unloads it.
	Dl_info info;
	if (dladdr((void *)&dcfg_worker, &info) != 0 && info.dli_fname != nullptr) {
		dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_NODELETE);
	}
	std::thread(dcfg_worker).detach();
}

//! Which lens is the SBS left eye.
bool
left_is_sub(const pair_desc &p)
{
	if (p.swap_override) {
		return p.swap_value;
	}
	return p.calibrated ? p.stream.left_is_sub : true;
}

/*!
 * One WARN per open with the calibration in use, for checking against the
 * served record: the source reported to the runtime (FACTORY / MEASURED /
 * UNKNOWN), the selection's own source ("rotation source=..."), the lens ids in the
 * factory block's order (lens0 = main, lens1 = sub), R and T (x_lens1 =
 * R x_lens0 + T, T in mm, after any pose-based convention swap), the
 * baseline, the size the intrinsics are stated at, the published eye size,
 * and which lens is the SBS left eye.
 */
void
log_calibration_in_use(const pair_desc &p, bool lsub)
{
	std::string src = p.user_calib_state;
	for (const char *pre : {"rotation ", "source="}) {
		if (src.rfind(pre, 0) == 0) {
			src.erase(0, strlen(pre));
		}
	}
	if (!p.calibrated) {
		SCAM_LOG_W("leia stereo camera (android): %s pair calibration at open: reported source %s; rotation "
		           "source=%s; lensIds [%s, %s] (lens0 = camera %s, lens1 = camera %s); RAW only, no R / T in use",
		           p.front ? "front" : "rear", calib_source_name(p.calib_source), src.empty() ? "none" : src.c_str(),
		           p.main_id, p.sub_id, p.main_id, p.sub_id);
		return;
	}
	const leia_scam_factory_calib f = oriented_factory(p);
	// Both lenses' intrinsics at the size they are stated at (the pipeline at a
	// capture of that size, no crop, no turn: a served record's own numbers).
	const uint32_t rw = p.calib_ref_w != 0 ? p.calib_ref_w : p.array_w, rh = p.calib_ref_h != 0 ? p.calib_ref_h : p.array_h;
	leia_scam_stream_calib at{};
	leia_scam_stream_calib_from_factory(&f, p.array_w, p.array_h, rw, rh, rw, rh, 0, &at);
	const double *k0 = at.k[at.left_is_sub ? 1 : 0], *k1 = at.k[at.left_is_sub ? 0 : 1];
	SCAM_LOG_W("leia stereo camera (android): %s pair calibration at open: reported source %s; rotation source=%s; "
	           "lensIds [%s, %s] (lens0 = camera %s, lens1 = camera %s); R_1_from_0 [[%.6f, %.6f, %.6f], [%.6f, %.6f, %.6f], [%.6f, "
	           "%.6f, %.6f]]; T_mm_1_from_0 [%.3f, %.3f, %.3f]; baseline %.3f mm; intrinsics at %ux%u (%s): lens0 "
	           "fx %.2f fy %.2f cx %.2f cy %.2f, lens1 fx %.2f fy %.2f cx %.2f cy %.2f; published %ux%u per eye; "
	           "SBS left = camera %s",
	           p.front ? "front" : "rear", calib_source_name(p.calib_source), src.c_str(), p.main_id, p.sub_id,
	           p.main_id, p.sub_id, f.R[0][0], f.R[0][1],
	           f.R[0][2], f.R[1][0], f.R[1][1], f.R[1][2], f.R[2][0], f.R[2][1], f.R[2][2], f.T[0], f.T[1], f.T[2],
	           leia_scam_factory_baseline_mm(&f), rw, rh, p.calib_ref_what, k0[0], k0[1], k0[2], k0[3], k1[0], k1[1],
	           k1[2], k1[3], p.eye_w, p.eye_h, lsub ? p.sub_id : p.main_id);
}

} // namespace

/*!
 * The still's large buffers (the two JPEGs, the RGBA scratch, the NV12 pair):
 * bytes that are never initialised or destroyed one by one. A
 * std::vector<uint8_t> value-initialises on resize and destroys element by
 * element on clear, and in a Debug plug-in (-O0) that is a call per byte. On
 * the tablet (4096x3072 per eye) sizing the NV12 pair took 517 ms, each eye's
 * RGBA scratch 470-560 ms to size and 315-350 ms to free (inside the "decode"
 * time and the join), and freeing the pair at release_still 300 ms: about
 * 1.4 s of a 2.3 s still. new[] / delete[] of uint8_t do none of that in any
 * build type (a still now takes ~0.45 s, of which ~0.32 s is the HAL's JPEGs).
 */
class scam_bytes
{
public:
	uint8_t *
	data() noexcept
	{
		return p_.get();
	}
	const uint8_t *
	data() const noexcept
	{
		return p_.get();
	}
	size_t
	size() const noexcept
	{
		return n_;
	}
	bool
	empty() const noexcept
	{
		return n_ == 0;
	}
	//! Exactly @p n bytes, contents unspecified (kept when the size does not change). False: no memory (now empty).
	bool
	resize_uninit(size_t n)
	{
		if (n == n_) {
			return true;
		}
		reset();
		if (n == 0) {
			return true;
		}
		p_.reset(new (std::nothrow) uint8_t[n]);
		if (!p_) {
			return false;
		}
		n_ = n;
		return true;
	}
	//! A copy of @p n bytes at @p src. False: no memory (now empty).
	bool
	assign(const uint8_t *src, size_t n)
	{
		if (!resize_uninit(n)) {
			return false;
		}
		if (n != 0) {
			memcpy(p_.get(), src, n);
		}
		return true;
	}
	void
	reset() noexcept
	{
		p_.reset();
		n_ = 0;
	}
	void
	swap(scam_bytes &o) noexcept
	{
		p_.swap(o.p_);
		std::swap(n_, o.n_);
	}

private:
	std::unique_ptr<uint8_t[]> p_;
	size_t n_{0};
};

/*
 *
 * Open camera.
 *
 */

struct sbs_buf
{
	std::vector<uint8_t> data;
	uint64_t seq{0};
	int64_t time_mono_ns{0};
	//! Per-eye size of THIS buffer (a mode switch changes it while the runtime
	//! may still hold an older buffer).
	uint32_t eye_w{0}, eye_h{0};
	//! The pair's sensor timestamp (BOOTTIME, the capture-result key) and each
	//! eye's own start of exposure on CLOCK_MONOTONIC.
	int64_t ts_boot{0};
	int64_t eye_mono_ns[2]{};
	int64_t eye_ts_boot[2]{}; //!< each eye's own IMAGE stamp (BOOTTIME)
	//! Published before the lens-phase lock decided (early preview): not known to be in phase.
	bool unlocked{false};
	//! Frame motion (stereo_camera_get_frame_motion): the pairing of this pair.
	int shift{0};           //!< right eye's request = left's + shift
	int64_t period_ns{0};
	bool stamps_shared{false}; //!< one image stamp per request (the eyes' stamps are requests, not exposures)
	bool saturated{false};  //!< the pairing was at its bound and the gap needed more
	bool separate{false};   //!< the two lenses ran as separate sessions: each eye's stamp is its own lens's start
};

struct pending_img
{
	AImage *img{nullptr};
	int64_t ts{0};
	//! GPU delivery: the image's acquire fence (AImageReader_acquireNextImageAsync), ours; -1 = none.
	int fence{-1};
	//! Ordinal pairing: already published, kept as a stamp only (img NULL) so
	//! the requests stay counted right; never paired again.
	bool used{false};
};

/*!
 * GPU delivery (spec v9 §9c): a matched pair that is not packed. Whoever holds
 * this owns both images and both acquire fences: the published slot
 * (gpu_ready), the handed-out slot (gpu_held), then the runtime once it took
 * the pair (the ledger keeps the images, the fences went with the frame).
 */
struct gpu_pair
{
	bool valid{false};
	AImage *img[2]{nullptr, nullptr};
	int fence[2]{-1, -1};
	uint64_t set_id{0}; //!< the buffer set (= pair of readers) the images came from
	uint64_t seq{0};
	int64_t ts_boot{0};         //!< left image stamp (the capture-result key)
	int64_t eye_ts_boot[2]{};   //!< each eye's own image stamp
	uint32_t eye_w{0}, eye_h{0}; //!< the eye CPU delivery would publish
	leia_scam_eye_geom geom{};   //!< the stream geometry it was captured in (crop, turn)
	bool unlocked{false};        //!< published before the lens-phase lock decided (early preview)
};

//! One capture's metadata (spec v8 capture result), keyed by sensor timestamp.
struct hal_rec
{
	int64_t ts{0}; //!< logical result's SENSOR_TIMESTAMP (BOOTTIME), 0 = empty slot
	bool have_logical{false}, have_left{false}, have_right{false};
	//! The result of a still request (excluded from the stream's lookups and
	//! from the per-eye-time and skew statistics).
	bool from_still{false};
	int64_t arrive_boot{0}; //!< when the result reached us (BOOTTIME)
	//! Separate sessions (sep_active): the eye whose own session reported it
	//! (0 = left: logical + left are its result; 1 = right: right is). -1 = a
	//! request of the logical camera (both lenses in one result).
	int8_t lens{-1};
	leia_scam_hal_result logical{}, left{}, right{};
};
constexpr size_t kResultRing = 16;

/*!
 * The Camera2 request template's own values for every tag the controls touch,
 * so a cleared control bit puts back exactly the source's default (spec v8
 * §9b: "a field whose bit is clear means the source's own default").
 */
struct req_defaults
{
	bool have_af_mode{false};
	uint8_t af_mode{0};
	bool have_ae_comp{false};
	int32_t ae_comp{0};
	bool have_focus_distance{false};
	float focus_distance{0.0f};
	std::vector<int32_t> af_regions, ae_regions; //!< empty = the template had none
};

//! Still state machine (spec v8 §5.7). Written under pair_mu.
enum class still_state
{
	IDLE,      //!< nothing requested (or released)
	BUSY,      //!< the worker is getting it
	GRAB,      //!< armed: the next stream pair is packed as the still (default capture)
	WAIT_JPEG, //!< a still request went out; collecting both lenses' JPEGs
	CAPTURED,  //!< the pair is here; the worker finishes it
	READY,     //!< poll_still hands it over
	FAILED,    //!< poll_still reports FAILED once
	DELIVERED, //!< handed over, until release_still
};

struct xrt_plugin_stereo_camera
{
	pair_desc desc;
	bool lsub{true};
	bool track{false};
	//! Tracking is handed to the in-app runtime only while the camera is open
	//! (begun right before openCamera, ended on a failed start, a source loss
	//! or close), so a camera that cannot open never leaves the cores untracked.
	bool handed{false};
	//! The last openCamera was refused by policy (ACAMERA_ERROR_CAMERA_DISABLED):
	//! the next start opens the device first and hands tracking over after.
	bool open_refused{false};
	//! Holds the open while the runtime says camera access is not allowed yet
	//! (the platform has not applied the state the consumer's binding gives the
	//! runtime). Camera thread (wait_frame) only, and the first start.
	struct leia_cag gate{};
	//! The answer read right before the attempt in progress (LEIA_CAG_*).
	int gate_answer{LEIA_CAG_UNKNOWN};
	//! SBS eye (0 = left, 1 = right) whose lens feeds the tracker, and its id.
	//! Which SBS eye carries trk_lens. Atomic: the feeder can re-pick the lens
	//! (pick_tracking_lens) while the reader threads read it.
	std::atomic<int> trk_eye{1};
	//! The lens was chosen without knowing the cores' tracking camera (no core
	//! had read its config yet): the feeder re-asks until one knows.
	bool trk_lens_guessed{false};
	char trk_lens[16]{};
	struct leia_cnsdk_ext_intrinsics trk_intr{};
	// The RUNNING stream mode's geometry (spec v8: set_mode changes it; the
	// readers read it under pair_mu, so it is written under pair_mu too).
	uint32_t w{0}, h{0};           //!< per-eye output (after the turn)
	uint32_t crop_w{0}, crop_h{0}; //!< per-eye crop of the capture (before the turn)
	uint32_t rot{0};               //!< clockwise turn of each eye
	uint32_t cap_w{0}, cap_h{0};   //!< per-lens capture of the stream mode
	uint32_t mode_index{0};
	//! What the capture session streams right now (= cap_w x cap_h except while
	//! a still runs on its own session). Under pair_mu.
	uint32_t sess_cap_w{0}, sess_cap_h{0};
	//! The capture session is configured lazily (spec v8 §9b): on the first
	//! wait_frame or set_mode, so a set_mode right after open costs nothing.
	bool started{false};

	// Spec v8 controls (camera thread; applied under cam_mu).
	leia_scam_controls ctl{};
	uint32_t trigger_seen{0};
	//! Without HAL AF: the distance the request carries now (LOCKED keeps it).
	float cmd_focus_d{0.0f};
	leia_scam_eye_times_tracker eye_times{};
	// The JPEG still outputs (rear) and the still request, beside the stream's.
	AImageReader *rd_jl{nullptr}, *rd_jr{nullptr};
	ACaptureSessionOutput *out_jl{nullptr}, *out_jr{nullptr};
	ACameraOutputTarget *stgt_l{nullptr}, *stgt_r{nullptr}, *stgt_jl{nullptr}, *stgt_jr{nullptr};
	ACaptureRequest *still_req{nullptr};
	req_defaults still_tmpl;
	req_defaults tmpl;
	//! The metering rectangle last applied (valid when ctl asks for a point).
	bool region_ok{false};
	int32_t region[5]{};
	ACameraCaptureSession_logicalCamera_captureCallbacks cap_cb{};
	ACameraCaptureSession_logicalCamera_captureCallbacks still_cb{}; //!< the still request's (from_still)
	std::mutex res_mu;
	hal_rec res_ring[kResultRing];
	size_t res_next{0};
	char left_id[16]{}; //!< physical id of the SBS left eye's lens
	char sep_right_id[16]{}; //!< physical id of the right eye's lens (separate sessions)

	// Spec v8 still (state under pair_mu).
	still_state still{still_state::IDLE};
	std::thread still_thread;
	std::condition_variable still_cv;
	leia_scam_eye_geom still_geom{};
	scam_bytes jpeg[2]; //!< the still's JPEG per eye (WAIT_JPEG -> CAPTURED)
	int64_t jpeg_ts[2]{};
	scam_bytes still_buf;
	uint32_t still_w{0}, still_h{0}; //!< per eye
	int64_t still_ts_boot{0};
	int64_t still_eye_mono[2]{};
	uint64_t still_request{0};
	bool still_lossy{false}; //!< the still came through the JPEG outputs
	leia_scam_capture_state still_res{};
	bool still_have_res{false};

	// Camera objects (camera thread = whoever runs (re)open; the HAL calls back
	// on its own threads).
	std::mutex cam_mu;
	ACameraDevice *dev{nullptr};
	ACameraCaptureSession *session{nullptr};
	ACaptureSessionOutputContainer *outputs{nullptr};
	ACaptureSessionOutput *out_l{nullptr}, *out_r{nullptr};
	ACameraOutputTarget *tgt_l{nullptr}, *tgt_r{nullptr};
	ACaptureRequest *req{nullptr};
	AImageReader *rd_l{nullptr}, *rd_r{nullptr};
	ACameraDevice_StateCallbacks dev_cb{};
	ACameraCaptureSession_stateCallbacks ses_cb{};
	/*
	 * Separate sessions (leia_scam_separate.h): a front pair whose sync is not
	 * CALIBRATED opens its two lenses as cameras of their own, one session
	 * each. Then dev / session / outputs / req are the LEFT lens's (its plain
	 * output out_l, target tgt_l) and these the RIGHT lens's (out_r, tgt_r).
	 * debug.dxr.leia.scam_front_separate=0 keeps the logical camera.
	 */
	bool sep_cfg{false};               //!< the switch, and the pair qualifies (open)
	bool sep_fell_back{false};         //!< a lens could not be used alone: the logical camera for the rest of the open
	std::atomic<bool> sep_active{false}; //!< the running session is the separate route
	ACameraDevice *dev_r{nullptr};
	ACameraCaptureSession *session_r{nullptr};
	ACaptureSessionOutputContainer *outputs_r{nullptr};
	ACaptureRequest *req_r{nullptr};
	ACameraCaptureSession_stateCallbacks ses_cb_r{};
	ACameraCaptureSession_captureCallbacks sep_cb[2]{}; //!< each lens session's results (eye 0, eye 1)
	/*
	 * Exposure following (separate sessions): the tracking lens leads with its
	 * own AE / AWB; the other lens's request carries the leader's exposure,
	 * sensitivity and colour gains (AE and AWB off) when it lists the manual
	 * controls. debug.dxr.leia.scam_front_separate_follow=0: both run their own.
	 * res_mu: what the leader reported and what the follower carries.
	 */
	bool sep_follow_cfg{true};
	bool sep_follow_ok{false}; //!< the follower lens lists MANUAL_SENSOR + MANUAL_POST_PROCESSING
	leia_scam_sep_ae sep_ae_now{}, sep_ae_applied{};
	std::atomic<bool> sep_ae_due{false};
	int64_t sep_ae_last_ns{0};       //!< camera thread: the follower's request last re-issued
	uint32_t sep_ae_updates{0};      //!< res_mu: follower updates this status window
	uint32_t sep_ae_failed{0};       //!< res_mu: failed re-issues this status window
	std::atomic<bool> device_failed{false};
	std::atomic<int> device_error{0};

	// Pairing (reader threads).
	std::mutex pair_mu;
	std::deque<pending_img> pend[2]; // [0] = left eye, [1] = right eye
	sbs_buf bufs[3];
	int ready{-1}, held{-1}, packing{-1};
	uint64_t seq{0};
	std::condition_variable cv;
	std::atomic<int64_t> last_pair_ns{0};
	std::atomic<uint64_t> pairs{0}, drops{0}, singles{0};

	/*
	 * GPU delivery (runtime XR_DXR_stereo_camera v9 §5.10, §9c; the rear pair in
	 * stage 1). A pair is not packed: both images stay alive and their
	 * AHardwareBuffers go to the runtime by reference. Lifetime rules: see the
	 * INVARIANT in leia_stereo_camera_android_gpu.h and free_session_objs.
	 */
	//! kDeliveryCpu / kDeliveryGpu. Camera thread only (set_delivery, build_session_locked).
	uint32_t delivery{kDeliveryCpu};
	//! The installed readers' buffer set (0 = CPU readers, or none). Under pair_mu.
	uint64_t gpu_set_id{0};
	//! The published pair nobody fetched, and the pair wait_frame handed out
	//! (until take_gpu_frame or release_frame). Under pair_mu.
	gpu_pair gpu_ready, gpu_held;
	//! The frame wait_frame last returned, for get_capture_result, until
	//! release_frame (a taken GPU frame's metadata stays readable). Under pair_mu.
	bool held_meta{false};
	int64_t held_ts_boot{0}, held_eye_ts_boot[2]{};
	bool held_unlocked{false}; //!< that frame went out before the lens-phase lock decided (early preview)
	//! The frames the runtime took, their sets, tokens and buffer ids. gpu_mu is a
	//! leaf lock: taken after pair_mu when both are needed, never the other way.
	std::mutex gpu_mu;
	leia_scam_gpu_ledger gpu{};
	//! A release made a set dead: free its readers on the camera thread (reap_gpu_sets).
	std::atomic<bool> gpu_reap_due{false};
	std::atomic<uint64_t> gpu_taken{0}, gpu_released{0}, gpu_refused{0}, gpu_bad_release{0}, gpu_sets{0};
	// Pairing diagnostics (pair_mu): tolerance, frame period, rejected
	// candidates and images dropped unpaired per lens (0 = left, 1 = right),
	// and right - left IMAGE stamp of every pair.
	int64_t pair_tol_cfg_ns{0};
	int64_t frame_period_ns{0};
	int64_t last_img_ts[2]{};
	uint64_t rejected{0}, unpaired[2]{};
	leia_scam_skew_window img_dt{};
	// Capture-result diagnostics (res_mu): right - left PHYSICAL result stamp,
	// and per lens IMAGE stamp - PHYSICAL stamp of the same pair.
	leia_scam_skew_window phys_dt{};
	leia_scam_skew_window img_vs_phys[2]{};
	// Lens phase lock (leia_scam_phase_*; state under res_mu).
	leia_scam_phase_cfg phase_cfg{};
	leia_scam_phase_lock phase{};
	bool phase_enabled{true};
	bool phase_device_level{false}; //!< restart = re-open the device (else only the capture session)
	int64_t phase_t0{0};
	std::atomic<int> phase_shift{0};          //!< right eye taken this many frames after the left
	/*!
	 * The session's pairing decision after the lock (leia_scam_follow_*,
	 * res_mu): the re-lock follows the gap on every stream request and re-picks
	 * the shift when it moved past half a period; bit-identical per-lens stamps
	 * are no sample, and while they last the shift is 0 (the request's pairing).
	 * debug.dxr.leia.scam_phase_relock=0 = decide once;
	 * debug.dxr.leia.scam_phase_copy_pin=0 = identical stamps count as a gap of 0.
	 */
	bool phase_relock{true};
	bool phase_copy_pin{true};
	leia_scam_follow follow{};
	leia_scam_relock_log relock_log{}; //!< WARN rate limit of shift changes, per open
	leia_scam_relock_log stamps_log{}; //!< WARN rate limit of mid-session stamp kind changes, per open
	//! Image-stamp cadence of the stream (res_mu): a stamp that moved to another clock. Log only.
	leia_scam_cadence cadence{};
	/*
	 * Phase 2: the capture-gap estimate (leia_scam_gap_engine, a front pair
	 * that declares approximate sync, CPU delivery, a REALTIME timestamp
	 * source, a gyroscope). Props: debug.dxr.leia.scam_phase_gap_estimate
	 * (default 1; 0 = phase 1), scam_phase_max_shift (the pairing's bound in
	 * frames, default 3; 1 = phase 1's), scam_pair_ordinal (default 1),
	 * scam_track_gap_correct (default 1).
	 */
	bool gap_est_cfg{false};       //!< the prop, and the pair qualifies (front, approximate sync, REALTIME)
	int phase_max_shift{1};        //!< the bound the pairing runs with (1 = phase 1)
	bool pair_ordinal_cfg{true};
	bool trk_gap_correct{false};
	size_t pend_depth{kPendingPerEye}; //!< pending images per eye (pair_mu): bound + 2 when the bound is over 1
	leia_scam_gap_engine *gap{nullptr};
	bool gyro_clock_ok{false};     //!< the camera's stamps are on the gyroscope's clock (REALTIME)
	std::atomic<bool> gap_gpu_logged{false};
	std::atomic<bool> gap_nogyro_logged{false};
	std::atomic<bool> gap_tap{false}; //!< the CPU packer offers samples (engine running)
	leia_scam_owner owner{};       //!< res_mu: whose clock the shared stamp is
	std::atomic<int> owner_eye{-1};
	std::atomic<bool> phase_saturated{false};
	std::atomic<bool> img_stamps_shared{false}; //!< both eyes' images of a request carry one stamp (seen this session)
	uint64_t ordinal_pairs{0}, ordinal_gaps{0}; //!< pair_mu, this 10 s
	bool frame_motion_cfg{false}; //!< debug.dxr.leia.scam_frame_motion (default 1), and the pair qualifies
	//! Log throttles (res_mu).
	int64_t gap_disagree_log_ns{0};
	uint32_t gap_disagree_unlogged{0};
	uint64_t trk_gap_unknown{0}, trk_gap_corrected{0}; //!< trk_mu
	int64_t trk_gap_log_ns{0};                         //!< trk_mu
	uint32_t gap_state_logged{0};                      //!< bit per state already WARNed this open (camera thread)
	// The pairing's side of a shift change (pair_mu): the shift and the two
	// eyes' image stamps of the last published pair. A pair under a new shift
	// is published only when both stamps are past those (else dropped, counted).
	int pair_shift_last{0};
	int64_t pair_last_ts[2]{};
	//! Separate sessions (pair_mu): the pairing of the two free-running streams,
	//! each lens's own period, images per lens, the status line's window.
	leia_scam_sep_follow sep_follow{};
	int64_t sep_period[2]{};
	uint64_t sep_imgs[2]{};
	uint64_t sep_steps_logged{0};
	int64_t sep_status_ns{0};
	uint64_t sep_status_imgs[2]{}, sep_status_pairs{0}, sep_status_drops{0}, sep_status_unpaired{0};
	//! Both routes (pair_mu): mean Y / U / V of each eye's centre, about once a second, for the mismatch.
	int64_t luma_ns{0};
	double luma_sum[2][3]{}; //!< [eye][Y, U, V]
	uint32_t luma_n{0};
	uint64_t relock_pair_drops{0};
	std::atomic<bool> phase_hold{false};      //!< hold pairs back (WAITING) while locking a start
	/*!
	 * Early preview (debug.dxr.leia.scam_early_preview, default on): a start
	 * publishes its pairs as they come instead of holding them back until the
	 * lock decided, so the viewfinder is up one lock (and every restart)
	 * earlier. Such a pair is not known to be in phase: it reports its two
	 * lenses' own start-of-exposure times whenever they differ
	 * (capture_state_of), and whatever needs the lock waits for it
	 * (wait_phase_settled: the still worker).
	 */
	bool early_preview{true};
	//! The lock of the running session has not decided yet, or a restart it asked for is due / under way.
	std::atomic<bool> phase_settling{false};
	std::atomic<bool> phase_reopen_due{false};
	std::atomic<uint32_t> phase_restarts_done{0}; //!< lens-phase restarts carried out (the still worker waits on it)
	std::atomic<int64_t> period_atomic{0};
	bool phase_restarting{false}; //!< start_locked runs for a lens-phase restart
	std::atomic<uint32_t> phase_pairs_held{0}; //!< pairs held back (early preview: published) before the lock decided
	std::atomic<uint32_t> phase_early_pairs{0}; //!< pairs published before the lock decided, since the stream start
	uint32_t phase_results{0};                 //!< stream results seen this session (res_mu)
	int open_attempts{0};
	// Start timeline (spec v8 diagnostics): when the stream asked for frames
	// (ensure_started), the first open attempt, the first refusal, the open
	// that got through, the first published pair.
	int64_t stream_start_ns{0};
	int64_t first_attempt_ns{0};
	int64_t first_refusal_ns{0};
	int64_t opened_ok_ns{0};
	int refusals{0};
	uint64_t access_gen_seen{0}, avail_gen_seen{0};
	const char *retry_trigger{"first open"};
	const char *retry_trigger_used{"first open"}; //!< the trigger of the attempt in progress
	std::atomic<bool> first_pair_logged{false};
	/*
	 * Hand-off of a published pair. The reader threads pack under pair_mu and
	 * take it again for the next image at once when images are queued (a
	 * start's backlog, a busy moment); a std::mutex is not fair, so the
	 * runtime's thread, woken for the pair, could wait behind several more
	 * packs (measured 76-98 ms on the rear pair's first pair, half of the
	 * starts). A reader thread gives it a moment first: pair_unfetched is a
	 * published pair nobody took yet, consumer_waiting the runtime inside
	 * wait_frame without one.
	 */
	std::atomic<bool> pair_unfetched{false};
	std::atomic<bool> consumer_waiting{false};
	std::atomic<bool> first_handoff_logged{false}; //!< the first pair's hand-off to the runtime was logged
	std::atomic<int64_t> first_pair_ns{0};         //!< CLOCK_MONOTONIC of the first published pair
	// Still watch: medians before a still, and the window after it.
	std::atomic<bool> still_watch{false};
	uint64_t still_watch_id{0};
	bool pre_img_have{false}, pre_phys_have{false};
	int64_t pre_img_med{0}, pre_phys_med{0};
	leia_scam_skew_window post_img_dt{}, post_phys_dt{};
	int64_t rate_t0{0};
	int rate_n{0};
	//! Per eye: each reader thread uses only its own, so a lens re-pick that
	//! moves the tracking frame to the other reader never shares a buffer.
	std::vector<uint8_t> trk_scratch[2];

	// Tracking feed.
	std::mutex trk_mu;
	std::condition_variable trk_cv;
	std::vector<uint8_t> trk_slot;
	int64_t trk_ts_boot{0};
	int64_t trk_arrive_boot{0}; //!< when that frame was pushed (BOOTTIME)
	/*
	 * The recorder of the fed frames (leia_stereo_camera_android_rec.h), for
	 * the mirror latency rig; NULL unless debug.cnsdk.record + .cam.stats ask
	 * for it. Under rec_mu: the feeder writes frames, the HAL thread capture
	 * results, the camera thread (re)opens it with each session.
	 */
	std::mutex rec_mu;
	leia_scam_rec *rec{nullptr};
	//! The session's manual exposure when a recording asked for one (0 = none), for its header.
	int64_t rec_manual_ns{0};
	int32_t rec_manual_iso{0};
	bool rec_manual_ok{false}, rec_awb_ok{false};
	bool trk_have{false};
	std::thread trk_thread;
	std::atomic<bool> trk_quit{false};
	std::atomic<uint64_t> trk_in{0}, trk_fed{0};
	std::atomic<int64_t> trk_busy_ns{0};
	/*
	 * Timing of the fed tracking frame (tracking_feeder's 10 s report). The
	 * stamp is the image's sensor timestamp (BOOTTIME, start of exposure).
	 * Under trk_mu: the frame's arrival in the reader callback, the start and
	 * the end of the feed call, each as time after the stamp.
	 */
	leia_scam_skew_window lat_trk_arrive{}, lat_trk_feed{}, lat_trk_done{};
	//! The tracking lens's newest capture result (HAL thread writes): exposure
	//! time and rolling-shutter skew of its sensor mode; 0 = not reported yet.
	std::atomic<int64_t> trk_exposure_ns{0}, trk_rs_skew_ns{0};
	//! How the fed stamp is made (stamp_for_tracker): true = moved to the middle
	//! of the exposure and of the readout; false = the raw sensor stamp.
	bool trk_stamp_mid{true};
	//! What the tracker itself adds to a stamp that comes without capture
	//! timing (kTrackAssumedOffsetNs; debug.dxr.leia.scam_track_assumed_ms).
	int64_t trk_assumed_ns{0};
	std::atomic<int64_t> trk_shift_ns{0}; //!< the shift last applied (report)
	//! The cores take a fed frame with its capture timing (feed_tracker).
	std::atomic<bool> trk_timed{false}, trk_timed_logged{false};
	/*
	 * Which stamp a fed frame carries (resolve_track_stamp).
	 *
	 * The IMAGE stamp of the tracking lens's buffer is the logical camera's
	 * (the logical result's SENSOR_TIMESTAMP), not that sensor's: on the NP02J
	 * it sits 0, 1.0, 7.8 or 10.06 ms from the lens's own start of exposure
	 * depending on the session at 60 fps, and drifts over -18..+5 ms within one
	 * 30 fps session. The lens's PHYSICAL capture result carries the stamp of
	 * the sensor that exposed the frame, and that is what the tracker gets
	 * (trk_stamp_phys; debug.dxr.leia.scam_track_stamp=image|raw = the image's).
	 *
	 * The result is paired to the image by the image stamp (= the logical
	 * result's, the key of res_ring) and can come after the image: the feeder
	 * holds the frame for it, up to trk_wait_ns after the image arrived. When
	 * results are usually later than kTrackLagEstimateNs (trk_estimate, decided
	 * from the measured lag, never silently), or one misses the bound, the
	 * frame goes in at once with image stamp - the last known (image -
	 * physical) offset of this session instead. That estimate is used only
	 * while the offset has been STABLE (trk_drift, leia_track_stamp_policy.h):
	 * while it moved by more than 0.5 ms within the last second, or is not
	 * yet proven stable, the feeder waits for the result itself, same bound.
	 */
	bool trk_stamp_phys{true};
	int64_t trk_wait_ns{0};       //!< the bound of the hold
	bool trk_wait_auto{true};     //!< false = debug.dxr.leia.scam_track_stamp_wait_ms fixed it
	std::condition_variable res_cv; //!< with res_mu: a stream result went into res_ring
	//! Frames stamped by estimate, newest kTrackEstRing (res_mu): image stamp ->
	//! the stamp fed, so the recorder's X row of that frame joins its F/A rows.
	struct
	{
		int64_t img_ts, fed;
	} trk_est[8]{};
	size_t trk_est_next{0};
	std::atomic<bool> trk_estimate{false}; //!< results come too late to wait for: estimate
	//! The session's last (image - physical) stamp of the tracking lens.
	std::atomic<int64_t> trk_off_ns{0};
	std::atomic<bool> trk_off_have{false};
	// Under trk_mu. Images of the tracking lens, newest 16: for the lag of
	// their results. Reset with each session (trk_stamp_session_reset).
	struct
	{
		int64_t ts, arrive;
		bool counted;
	} trk_imgs[16]{};
	size_t trk_img_next{0};
	leia_scam_skew_window trk_lag{};      //!< result arrival - image arrival (10 s window; < 0 = result first)
	leia_scam_skew_window trk_lag_dec{};  //!< the same, newest samples, for the wait / estimate decision
	uint32_t trk_lag_dec_n{0};
	leia_scam_skew_window trk_hold{};     //!< how long the feeder held a frame for its result
	leia_scam_skew_window trk_off{};      //!< image - physical stamp per result (10 s window)
	leia_scam_skew_window trk_off_step{}; //!< its change from one result to the next = the estimator's error
	leia_scam_skew_window trk_off_sess{}; //!< the session's first results, for its one WARN
	int64_t trk_off_prev{0}, trk_off_logged{0};
	bool trk_off_prev_have{false}, trk_off_logged_have{false};
	int64_t trk_off_log_ns{0};
	uint32_t trk_off_moves{0};
	uint32_t trk_sess_results{0}, trk_sess_nostamp{0};
	bool trk_sess_logged{false};
	uint32_t trk_sess_dropped{0}; //!< frames dropped for want of any stamp, this session
	//! Frames of the 10 s window by how they were stamped (trk_mu).
	uint32_t trk_n_exact{0}, trk_n_held{0}, trk_n_est{0}, trk_n_timeout{0}, trk_n_image{0};
	//! The same window by path (leia_tsp_path), and the waits made only because the offset was not stable.
	uint32_t trk_n_path[LEIA_TSP_PATH_COUNT]{};
	uint32_t trk_n_drift_wait{0};
	//! The offsets of the newest results, for "has it been stable" (trk_mu; CLOCK_MONOTONIC).
	leia_tsp_drift trk_drift{};
	/*
	 * The front pair's capture rate (pick_front_fps): 60 where the HAL lists
	 * the capture at 60 fps, else 30. At 60 the sensors run their binned mode
	 * (8.3 ms exposure at most, 7.8 ms readout on the tablet, against 33 ms /
	 * 31 ms in the full-array 30 fps mode), a frame reaches us ~40 ms after
	 * its stamp instead of 90-130 ms, and the tracker gets twice the samples.
	 *
	 * The rate falls back to 30 only on evidence against the rate itself
	 * (fast_fps_why), and then for this open of the stream:
	 *  - the camera rejects the session configuration or the repeating
	 *    request at that rate as such (invalid parameter, stream configuration
	 *    failed, unsupported);
	 *  - two sessions IN A ROW at that rate deliver no image: stalled with the
	 *    device still there, a device ERROR before the first image, or another
	 *    failure to start. One such session proves nothing (a camera service
	 *    restart looks like it): the reopen asks for the fast rate again.
	 * A refused open ("disabled by policy"), a DISCONNECTED device (an
	 * eviction, also when it fails createCaptureSession / setRepeatingRequest)
	 * and any loss after images flowed say nothing about the rate and never
	 * change it. Every camera open (flip, resume, a new consumer) starts at
	 * the fast rate again; a mode switch and a still keep the running rate.
	 */
	//! The front pair's rate; on the rear pair only a forced one (else rear_fps_for decides per capture).
	int fast_fps{30};
	bool fast_fps_listed{false}; //!< the HAL lists the capture at 60 fps
	bool fast_fps_forced{false}; //!< debug.dxr.leia.scam_front_fps set the rate
	enum class fps_why { NONE, SESSION_REJECTED, REPEAT_REJECTED, NO_IMAGE_TWICE };
	fps_why fast_fps_why{fps_why::NONE};
	int fast_fps_strikes{0};        //!< consecutive sessions at the fast rate without an image
	int sess_fps{30};                //!< the rate the running session asked for
	/*
	 * The rear pair's capture rate (pick_rear_fps). Its sensors list a 2x2
	 * binned mode of the whole array (the tablet: 2104x1560 at 59 fps beside
	 * 4208x3120 at 30): half the read-out time (16.4 ms against 32.5 ms), and
	 * a frame reaches us ~50-65 ms after its stamp instead of 70-130 ms. The
	 * HAL chooses the sensor mode from the requested rate alone (any rate from
	 * 36 up to the binned mode's listed rate keeps the binned mode), so the
	 * stream asks for 45 fps (LEIA_SCAM_REAR_DEFAULT_FPS, not the listed 59:
	 * at 59 the tablet's three sensors starve the head tracker's lens) whenever
	 * that mode covers the capture, and a still from the JPEG outputs asks for
	 * the full array's rate (full_fps) so that its pixels are real
	 * (build_session_locked). The fast_fps_* fallback rules above apply to it
	 * unchanged. debug.dxr.leia.scam_rear_fps=auto|30|<n> overrides it (30 = the
	 * full array, 59 = the binned mode's listed rate).
	 */
	std::vector<int32_t> sensor_modes[2]; //!< the HAL's sensor mode table of the main / sub lens (rear)
	int full_fps{0};                      //!< the full-array mode's rate by those tables (0 = not listed)
	int still_fps{30};                    //!< the rate the still request carries
	int rear_fps_logged{0};               //!< the rear rate last logged (one line per change)
	bool rear_fallback_logged{false};
	//! The sensor read-out time (rolling-shutter skew) of the last stream / still result.
	std::atomic<int64_t> stream_readout_ns{0}, still_readout_ns{0};
	//! The last still result's R - L physical start-of-exposure gap (INT64_MIN = not reported).
	std::atomic<int64_t> still_gap_ns{INT64_MIN};
	//! The newest result of a still request, whole (res_mu; res_cv tells the still worker).
	hal_rec still_rec{};
	/*
	 * A JPEG still takes both eyes from ONE request, so nothing can re-pair
	 * it: its R - L start of exposure is checked from its own capture result
	 * before it is reported ready. Over the lens-phase threshold it is taken
	 * again, at most still_retries times; then the attempt with the smallest
	 * gap is delivered with a WARN. debug.dxr.leia.scam_still_retries (0 = off).
	 */
	int still_retries{2};
	//! Requests at the still's rate sent ahead of the JPEG request in the same
	//! burst (stream outputs only): debug.dxr.leia.scam_still_preroll, 0 = none.
	int still_preroll{0};
	/*
	 * White balance of a still taken across a sensor mode switch. The HAL's
	 * AWB starts over at the switch and needs many frames to settle: such a
	 * still came out much warmer than one from a full-array stream (R/B 2.77
	 * against 1.78 on the same scene; 2.13 after four pre-roll frames). So the
	 * still carries the STREAM's converged colour gains and transform (the
	 * stream's last capture result), with AWB off for that one request: it is
	 * balanced like the viewfinder. debug.dxr.leia.scam_still_wb=auto leaves
	 * it to the HAL.
	 */
	bool still_wb_stream{true};
	bool wb_have{false};                    //!< res_mu: the stream's last gains / transform
	float wb_gains[4]{};
	ACameraMetadata_rational wb_xform[9]{};
	//! The longest time between two published pairs since the last still began (the viewfinder's pause).
	std::atomic<int64_t> still_pub_gap_ns{0};
	//! After a still moved the stream's lens phase: 0 = leave it, 1 = measure and re-pair
	//! again (default), 2 = also restart to re-roll it (debug.dxr.leia.scam_still_rephase).
	int still_rephase{1};
	//! The sensor timing each lens last reported ([still request][right eye]),
	//! so a change of sensor mode is logged once (under res_mu).
	struct lens_timing
	{
		bool have{false};
		int32_t crop[4]{};
		int64_t frame_ns{0}, skew_ns{0};
	} sens_seen[2][2];
	std::atomic<uint64_t> sess_images{0}; //!< lens images received since the session was built
	std::atomic<bool> device_disconnected{false}; //!< onDisconnected (eviction, policy), not an error
	//! The tracking lens's last reported SCALER_CROP_REGION (HAL thread; logged on change).
	int32_t trk_crop[4]{-2, -2, -2, -2};
	/*
	 * Latency of the stream (report_pairing's 10 s line), as time after the
	 * pair's sensor stamp. Under pair_mu: each lens's image arrival, the pair
	 * published (packed), the pack's own cost, the pair handed to the runtime.
	 */
	leia_scam_skew_window lat_arrive[2]{}, lat_publish{}, lat_pack{}, lat_handoff{};

	// Watchdog / lifecycle.
	std::atomic<bool> closing{false};
	int64_t opened_ns{0};
	int64_t down_since_ns{0};
	int64_t next_reopen_ns{0};
	int64_t backoff_ns{0};
	int reopens{0};
	//! Consecutive opens the device was lost within kEarlyFailNs of (a HAL that
	//! aborts on the open looks exactly like this).
	int early_fails{0};
	//! Terminal: wait_frame reports ERROR and nothing reopens.
	bool gave_up{false};
	int64_t stats_ns{0};
	uint64_t stats_pairs{0};
};

namespace {

//! Plane access for one YUV_420_888 image (leia_stereo_camera_android_pack.h).
using yuv_view = leia_scam_yuv_view;

bool
yuv_view_of(AImage *img, yuv_view *out)
{
	AImage_getWidth(img, &out->w);
	AImage_getHeight(img, &out->h);
	uint8_t *p = nullptr;
	int len = 0;
	if (AImage_getPlaneData(img, 0, &p, &len) != AMEDIA_OK) {
		return false;
	}
	out->y = p;
	AImage_getPlaneRowStride(img, 0, &out->y_stride);
	if (AImage_getPlaneData(img, 1, &p, &len) != AMEDIA_OK) {
		return false;
	}
	out->u = p;
	if (AImage_getPlaneData(img, 2, &p, &len) != AMEDIA_OK) {
		return false;
	}
	out->v = p;
	AImage_getPlaneRowStride(img, 1, &out->uv_stride);
	AImage_getPlanePixelStride(img, 1, &out->uv_pixel);
	return true;
}

// pack_eye / pack_eye_turned: leia_stereo_camera_android_pack.h (shared with the GPU frames' geometry test).

/*!
 * The tracking frame from the main lens's capture: its centre 4:3 region
 * scaled to 640x480 (2x2 box for an exact 1280x960 capture, which is the
 * whole sensor field of view; nearest otherwise).
 */
void
crop_track_from_eye(const yuv_view &v, uint8_t *dst)
{
	if (v.w == 2 * (int32_t)kTrackW && v.h == 2 * (int32_t)kTrackH) {
		for (uint32_t y = 0; y < kTrackH; y++) {
			const uint8_t *r0 = v.y + (size_t)(2 * y) * v.y_stride, *r1 = r0 + v.y_stride;
			uint8_t *d = dst + (size_t)y * kTrackW;
			for (uint32_t x = 0; x < kTrackW; x++) {
				d[x] = (uint8_t)((r0[2 * x] + r0[2 * x + 1] + r1[2 * x] + r1[2 * x + 1] + 2) >> 2);
			}
		}
		return;
	}
	const int32_t cw = std::min<int32_t>(v.w, v.h * 4 / 3), chh = std::min<int32_t>(v.h, cw * 3 / 4);
	const int32_t x0 = (v.w - cw) / 2, y0 = (v.h - chh) / 2;
	for (uint32_t y = 0; y < kTrackH; y++) {
		const uint8_t *row = v.y + (size_t)(y0 + (int32_t)(y * (uint32_t)chh / kTrackH)) * v.y_stride + x0;
		uint8_t *d = dst + (size_t)y * kTrackW;
		for (uint32_t x = 0; x < kTrackW; x++) {
			d[x] = row[x * (uint32_t)cw / kTrackW];
		}
	}
}

//! Results usually later than this after their image: the feeder stops waiting for them and estimates.
constexpr int64_t kTrackLagEstimateNs = 3 * kNsPerMs;
//! ... and waits again once they are back under this.
constexpr int64_t kTrackLagWaitNs = 2500 * 1000;
//! The longest a frame is held for its capture result, counted from its arrival.
constexpr int64_t kTrackWaitDefaultNs = 8 * kNsPerMs;
//! The offset moved by more than this since the last line about it: say so (at most every 10 s).
constexpr int64_t kTrackOffMoveNs = 500 * 1000;

//! A result of @p r's kind for eye @p lens (-1 = any): the separate sessions' results are each one lens's.
bool
rec_of_lens(const hal_rec &r, int lens)
{
	return lens < 0 || r.lens < 0 || r.lens == lens;
}

/*!
 * Under res_mu: the stream result whose logical stamp is the image stamp @p ts
 * (separate sessions: the result of eye @p lens's own session, whose stamp is
 * its image's; the two lenses' stamps can be within the tolerance).
 */
const hal_rec *
find_stream_result_locked(const xrt_plugin_stereo_camera *c, int64_t ts, int lens = -1)
{
	for (const hal_rec &r : c->res_ring) {
		if (r.ts != 0 && !r.from_still && rec_of_lens(r, lens) && std::llabs(r.ts - ts) <= kPairToleranceNs) {
			return &r;
		}
	}
	return nullptr;
}

/*!
 * One sample of "the capture result came this long after its image" for the
 * tracking lens, whichever of the two came last calls: the image
 * (@p result_arrive_boot 0: looked up) or the result. Each image is counted
 * once. Every 30 samples the median decides whether the feeder waits for the
 * result or estimates the stamp (hysteresis kTrackLagWaitNs..kTrackLagEstimateNs).
 */
void
track_result_lag(xrt_plugin_stereo_camera *c, int64_t img_ts, int64_t result_arrive_boot)
{
	if (!c->track) {
		return;
	}
	if (result_arrive_boot == 0) {
		std::lock_guard<std::mutex> lk(c->res_mu);
		const hal_rec *r = find_stream_result_locked(c, img_ts);
		if (r == nullptr || r->arrive_boot == 0) {
			return;
		}
		result_arrive_boot = r->arrive_boot;
	}
	std::lock_guard<std::mutex> lk(c->trk_mu);
	for (auto &e : c->trk_imgs) {
		if (e.ts == 0 || e.counted || std::llabs(e.ts - img_ts) > kPairToleranceNs) {
			continue;
		}
		e.counted = true;
		const int64_t lag = result_arrive_boot - e.arrive;
		leia_scam_skew_push(&c->trk_lag, lag);
		leia_scam_skew_push(&c->trk_lag_dec, lag);
		if (++c->trk_lag_dec_n >= 30) {
			int64_t lo = 0, med = 0, hi = 0;
			leia_scam_skew_summary(&c->trk_lag_dec, &lo, &med, &hi);
			c->trk_lag_dec_n = 0;
			leia_scam_skew_reset(&c->trk_lag_dec);
			const bool was = c->trk_estimate.load();
			const bool now = was ? med > kTrackLagWaitNs : med > kTrackLagEstimateNs;
			if (c->trk_wait_auto && now != was && c->trk_stamp_phys) {
				c->trk_estimate.store(now);
				SCAM_LOG_W("leia stereo camera (android): tracking stamp: lens %s capture results come %.2f/%.2f/%.2f "
				           "ms (min/med/max of 30) after their image: %s",
				           c->trk_lens, (double)lo / 1e6, (double)med / 1e6, (double)hi / 1e6,
				           now ? "too late to wait for (over 3 ms): while the (image - physical) offset is stable a "
				                 "frame without its result goes in at once, stamped image stamp - the last known "
				                 "offset; while it moves the frame still waits"
				               : "the feeder holds each frame for its result again");
			}
		}
		return;
	}
}

void
push_tracking(xrt_plugin_stereo_camera *c, const uint8_t *y, int32_t stride, int64_t ts_boot, bool already_tight)
{
	{
		std::lock_guard<std::mutex> lk(c->trk_mu);
		c->trk_slot.resize((size_t)kTrackW * kTrackH);
		if (already_tight) {
			memcpy(c->trk_slot.data(), y, c->trk_slot.size());
		} else {
			for (uint32_t r = 0; r < kTrackH; r++) {
				memcpy(c->trk_slot.data() + (size_t)r * kTrackW, y + (size_t)r * stride, kTrackW);
			}
		}
		c->trk_ts_boot = ts_boot;
		c->trk_have = true; // latest wins: an unconsumed older frame is overwritten
		c->trk_arrive_boot = clock_ns(CLOCK_BOOTTIME);
		leia_scam_skew_push(&c->lat_trk_arrive, c->trk_arrive_boot - ts_boot);
		auto &e = c->trk_imgs[c->trk_img_next];
		e.ts = ts_boot;
		e.arrive = c->trk_arrive_boot;
		e.counted = false;
		c->trk_img_next = (c->trk_img_next + 1) % (sizeof(c->trk_imgs) / sizeof(c->trk_imgs[0]));
	}
	c->trk_in++;
	c->trk_cv.notify_one();
	// Its capture result may already be here: the lag is then negative.
	track_result_lag(c, ts_boot, 0);
}

//! One eye of @p g's geometry (crop, then turn) into an SBS NV12 buffer of eye width @p ew at column @p x0.
void
pack_eye_geom(const yuv_view &v, uint8_t *dst, const leia_scam_eye_geom &g, uint32_t ew, uint32_t eh, uint32_t x0)
{
	leia_scam_pack_eye_geom(&v, dst, &g, ew, eh, x0);
}

/*!
 * Under pair_mu: the armed still (spec v8 §5.7) from this pair, when the pair
 * is of the still's capture (a still of the default capture is the next
 * stream pair, cropped as the still asks): pack it into still_buf and wake
 * the worker.
 */
void
grab_still_locked(xrt_plugin_stereo_camera *c, const yuv_view &vl, const yuv_view &vr, int64_t ts_l, int64_t ts_r)
{
	if (c->still != still_state::GRAB || (uint32_t)vl.w != c->still_geom.cap_w ||
	    (uint32_t)vl.h != c->still_geom.cap_h || (uint32_t)vr.w != c->still_geom.cap_w ||
	    (uint32_t)vr.h != c->still_geom.cap_h) {
		return;
	}
	uint32_t ew, eh;
	leia_scam_eye_size(&c->still_geom, &ew, &eh);
	const size_t need = (size_t)2 * ew * eh * 3 / 2;
	if (c->still_buf.size() != need) {
		if (!c->still_buf.resize_uninit(need)) {
			return; // no memory: the worker times out (FAILED)
		}
		memset(c->still_buf.data(), 128, need);
	}
	pack_eye_geom(vl, c->still_buf.data(), c->still_geom, ew, eh, 0);
	pack_eye_geom(vr, c->still_buf.data(), c->still_geom, ew, eh, ew);
	const int64_t off = boot_minus_mono_ns();
	c->still_w = ew;
	c->still_h = eh;
	c->still_ts_boot = ts_l;
	c->still_eye_mono[0] = ts_l - off;
	c->still_eye_mono[1] = ts_r - off;
	c->still = still_state::CAPTURED;
	c->still_cv.notify_all();
}

//! Under pair_mu: a pair was published (either delivery; @p unlocked: before the lens-phase lock decided): first-pair log, watchdog, measured rate, wake wait_frame.
void
note_published_locked(xrt_plugin_stereo_camera *c, bool unlocked)
{
	c->pair_unfetched.store(true);
	c->pairs++;
	if (!c->first_pair_logged.exchange(true)) {
		const int64_t t = clock_ns(CLOCK_MONOTONIC);
		c->first_pair_ns.store(t);
		auto ms = [](int64_t a, int64_t b) { return a != 0 && b != 0 ? (double)(b - a) / 1e6 : -1.0; };
		SCAM_LOG_W("leia stereo camera (android): first pair published %.0f ms after the stream start (first open "
		           "attempt at %.0f ms, open through at %.0f ms, %d open attempt(s); %s %.0f ms into the last "
		           "session)",
		           ms(c->stream_start_ns, t), ms(c->stream_start_ns, c->first_attempt_ns),
		           ms(c->stream_start_ns, c->opened_ok_ns), c->open_attempts,
		           unlocked ? "BEFORE the lens-phase lock (early preview; debug.dxr.leia.scam_early_preview=0 waits "
		                      "for it),"
		                    : "lens-phase lock",
		           ms(c->phase_t0, t));
	}
	const int64_t now = clock_ns(CLOCK_MONOTONIC);
	{
		const int64_t prev = c->last_pair_ns.load();
		if (prev != 0 && now - prev > c->still_pub_gap_ns.load(std::memory_order_relaxed)) {
			c->still_pub_gap_ns.store(now - prev, std::memory_order_relaxed);
		}
	}
	c->last_pair_ns.store(now);
	if (c->rate_n == 0) {
		c->rate_t0 = now;
	}
	if (++c->rate_n == kRateWindow + 1) {
		const float rate = (float)kRateWindow * 1e9f / (float)(now - c->rate_t0);
		// Per capture (spec v8 modes report the rate of THEIR capture): the
		// default's, or the one further stream capture's.
		const bool def_cap = c->cap_w == c->desc.cap_w && c->cap_h == c->desc.cap_h;
		float &mine = def_cap ? c->desc.measured_rate : c->desc.measured_own_rate;
		if (mine <= 0.0f) {
			SCAM_LOG_W("leia stereo camera (android): measured pair rate %.2f Hz over %d pairs (%ux%u per lens)",
			           rate, kRateWindow, c->cap_w, c->cap_h);
		}
		mine = rate;
		{
			std::lock_guard<std::mutex> g(g_mu);
			for (auto &p : g_pairs) {
				if (strcmp(p.logical_id, c->desc.logical_id) == 0) {
					(def_cap ? p.measured_rate : p.measured_own_rate) = rate;
				}
			}
		}
		c->rate_n = 0;
	}
	c->cv.notify_all();
}

//! Mean Y, U, V of every 16th pixel of the centre half of @p v, into @p out.
void
yuv_centre(const yuv_view &v, double out[3])
{
	const int32_t x0 = v.w / 4, x1 = v.w - v.w / 4, y0 = v.h / 4, y1 = v.h - v.h / 4;
	const int32_t ps = v.uv_pixel > 0 ? v.uv_pixel : 1;
	uint64_t sum[3] = {0, 0, 0}, n = 0;
	for (int32_t y = y0; y < y1; y += 16) {
		const uint8_t *row = v.y + (size_t)y * v.y_stride;
		const size_t uv_row = (size_t)(y / 2) * v.uv_stride;
		for (int32_t x = x0; x < x1; x += 16) {
			sum[0] += row[x];
			sum[1] += v.u[uv_row + (size_t)(x / 2) * ps];
			sum[2] += v.v[uv_row + (size_t)(x / 2) * ps];
			n++;
		}
	}
	for (int k = 0; k < 3; k++) {
		out[k] = n > 0 ? (double)sum[k] / (double)n : 0.0;
	}
}

/*!
 * Under pair_mu, both routes: about once a second, each eye's mean centre
 * luma, for the exposure / white-balance mismatch in the status line.
 */
void
luma_sample_locked(xrt_plugin_stereo_camera *c, const yuv_view &vl, const yuv_view &vr)
{
	const int64_t now = clock_ns(CLOCK_MONOTONIC);
	if (now - c->luma_ns < 1000 * kNsPerMs) {
		return;
	}
	c->luma_ns = now;
	double l[3], r[3];
	yuv_centre(vl, l);
	yuv_centre(vr, r);
	for (int k = 0; k < 3; k++) {
		c->luma_sum[0][k] += l[k];
		c->luma_sum[1][k] += r[k];
	}
	c->luma_n++;
}

//! Under pair_mu: pack the matched pair (left, right) and publish it.
void
pack_pair_locked(xrt_plugin_stereo_camera *c, AImage *l, AImage *r, int64_t ts_l, int64_t ts_r, int shift)
{
	const int64_t ts_boot = ts_l;
	yuv_view vl{}, vr{};
	if (!yuv_view_of(l, &vl) || !yuv_view_of(r, &vr)) {
		c->drops++;
		return;
	}
	grab_still_locked(c, vl, vr, ts_l, ts_r);
	if (c->phase_hold.load(std::memory_order_relaxed)) {
		// Locking the lens phase of a start: nothing is published, so the
		// camera stays WAITING and consumers see one clean start.
		c->last_pair_ns.store(clock_ns(CLOCK_MONOTONIC));
		c->phase_pairs_held++;
		return;
	}
	// Early preview: the pair goes out although the lock has not decided.
	const bool unlocked = c->phase_settling.load(std::memory_order_relaxed);
	if (unlocked) {
		c->phase_pairs_held++;
		c->phase_early_pairs++;
	}
	if ((uint32_t)vl.w != c->cap_w || (uint32_t)vl.h != c->cap_h || (uint32_t)vr.w != c->cap_w ||
	    (uint32_t)vr.h != c->cap_h) {
		// The tail of a session switch (an image of the previous capture size):
		// not a frame of the running stream mode.
		return;
	}
	int slot = -1;
	for (int i = 0; i < 3; i++) {
		if (i != c->held && i != c->ready) {
			slot = i;
			break;
		}
	}
	if (slot < 0) {
		slot = c->ready; // runtime holds one, the other is stale: overwrite it
		c->ready = -1;
		c->drops++;
	}
	sbs_buf &b = c->bufs[slot];
	const size_t need = (size_t)2 * c->w * c->h * 3 / 2;
	if (b.data.size() != need) {
		b.data.assign(need, 0);
		memset(b.data.data() + (size_t)2 * c->w * c->h, 128, need - (size_t)2 * c->w * c->h);
	}
	leia_scam_eye_geom g{c->cap_w, c->cap_h, c->crop_w, c->crop_h, c->rot};
	const int64_t pack_t0 = clock_ns(CLOCK_BOOTTIME);
	pack_eye_geom(vl, b.data.data(), g, c->w, c->h, 0);
	pack_eye_geom(vr, b.data.data(), g, c->w, c->h, c->w);
	{
		const int64_t pack_t1 = clock_ns(CLOCK_BOOTTIME);
		leia_scam_skew_push(&c->lat_pack, pack_t1 - pack_t0);
		leia_scam_skew_push(&c->lat_publish, pack_t1 - ts_boot);
	}
	b.seq = ++c->seq;
	const int64_t off = boot_minus_mono_ns();
	b.time_mono_ns = ts_boot - off;
	b.eye_w = c->w;
	b.eye_h = c->h;
	b.ts_boot = ts_boot;
	b.eye_mono_ns[0] = ts_l - off;
	b.eye_mono_ns[1] = ts_r - off;
	b.eye_ts_boot[0] = ts_l;
	b.eye_ts_boot[1] = ts_r;
	b.unlocked = unlocked;
	b.shift = shift;
	b.period_ns = c->frame_period_ns;
	b.stamps_shared = c->img_stamps_shared.load(std::memory_order_relaxed);
	b.saturated = c->phase_saturated.load(std::memory_order_relaxed);
	b.separate = c->sep_active.load(std::memory_order_relaxed);
	luma_sample_locked(c, vl, vr);
	if (c->gap_tap.load(std::memory_order_relaxed) && leia_scam_gap_engine_want_sample(c->gap)) {
		// Phase 2: the capture-gap estimator's sample (about every 80 ms): two
		// small bands of the Y planes, copied for the worker; nothing else here.
		leia_scam_gap_engine_sample gs{};
		gs.y[0] = vl.y;
		gs.y[1] = vr.y;
		gs.stride[0] = vl.y_stride;
		gs.stride[1] = vr.y_stride;
		gs.w = vl.w;
		gs.h = vl.h;
		gs.shared_ns = ts_l;
		gs.period_ns = c->frame_period_ns;
		if (b.stamps_shared) {
			// Request stamps: the eyes are k requests apart, whatever the stamps' spacing.
			gs.dt_ns = (int64_t)shift * c->frame_period_ns;
			gs.owner = c->owner_eye.load(std::memory_order_relaxed);
		} else {
			// Each eye's own stamp: the left eye's stamp is its own start.
			gs.dt_ns = ts_r - ts_l;
			gs.owner = 0;
		}
		leia_scam_gap_engine_offer(c->gap, &gs);
	}
	leia_scam_skew_push(&c->img_dt, ts_r - ts_l);
	if (c->still_watch) {
		leia_scam_skew_push(&c->post_img_dt, ts_r - ts_l);
	}
	if (c->ready >= 0) {
		c->drops++; // previous never fetched: latest wins
	}
	c->ready = slot;
	note_published_locked(c, unlocked);
}

//! Close an fd we own (-1 = none).
void
close_fence(int fd)
{
	if (fd >= 0) {
		::close(fd);
	}
}

//! An image (with its acquire fence) goes back to its reader. Its reader must still exist.
void
drop_image(AImage *img, int fence)
{
	close_fence(fence);
	if (img != nullptr) {
		AImage_delete(img);
	}
}

//! A GPU pair the runtime never took goes back to its readers (both images, both fences).
void
drop_gpu_pair(gpu_pair &p)
{
	if (p.valid) {
		for (int e = 0; e < 2; e++) {
			drop_image(p.img[e], p.fence[e]);
		}
	}
	p = gpu_pair{};
}

/*!
 * Under pair_mu, GPU delivery: publish the matched pair (left @p l, right
 * @p r, with their acquire fences) by reference, latest-wins, instead of
 * packing it. Takes both images and both fences.
 */
void
publish_gpu_pair_locked(xrt_plugin_stereo_camera *c, AImage *l, int lf, AImage *r, int rf, int64_t ts_l, int64_t ts_r)
{
	if (c->phase_hold.load(std::memory_order_relaxed)) {
		// Locking the lens phase of a start: nothing is published (see pack_pair_locked).
		c->last_pair_ns.store(clock_ns(CLOCK_MONOTONIC));
		c->phase_pairs_held++;
		drop_image(l, lf);
		drop_image(r, rf);
		return;
	}
	// Early preview: the pair goes out although the lock has not decided (as pack_pair_locked).
	const bool unlocked = c->phase_settling.load(std::memory_order_relaxed);
	if (unlocked) {
		c->phase_pairs_held++;
		c->phase_early_pairs++;
	}
	int32_t lw = 0, lh = 0, rw = 0, rh = 0;
	AImage_getWidth(l, &lw);
	AImage_getHeight(l, &lh);
	AImage_getWidth(r, &rw);
	AImage_getHeight(r, &rh);
	if ((uint32_t)lw != c->cap_w || (uint32_t)lh != c->cap_h || (uint32_t)rw != c->cap_w || (uint32_t)rh != c->cap_h) {
		drop_image(l, lf); // the tail of a session switch: not a frame of the running stream mode
		drop_image(r, rf);
		return;
	}
	if (c->gpu_ready.valid) {
		drop_gpu_pair(c->gpu_ready); // previous never fetched: latest wins
		c->drops++;
	}
	gpu_pair &p = c->gpu_ready;
	p.valid = true;
	p.img[0] = l;
	p.img[1] = r;
	p.fence[0] = lf;
	p.fence[1] = rf;
	p.set_id = c->gpu_set_id;
	p.seq = ++c->seq;
	p.ts_boot = ts_l;
	p.eye_ts_boot[0] = ts_l;
	p.eye_ts_boot[1] = ts_r;
	p.eye_w = c->w;
	p.eye_h = c->h;
	p.geom = leia_scam_eye_geom{c->cap_w, c->cap_h, c->crop_w, c->crop_h, c->rot};
	p.unlocked = unlocked;
	leia_scam_skew_push(&c->lat_publish, clock_ns(CLOCK_BOOTTIME) - ts_l);
	leia_scam_skew_push(&c->img_dt, ts_r - ts_l);
	if (c->still_watch) {
		leia_scam_skew_push(&c->post_img_dt, ts_r - ts_l);
	}
	note_published_locked(c, unlocked);
}

/*!
 * Under pair_mu, separate sessions (CPU delivery): image @p img of eye @p eye
 * at its own lens's stamp @p ts. The two lenses free-run, each on its own
 * session: the image pairs with the other lens's queued image nearest the gap
 * being followed (leia_scam_sep_follow_*), within half a period; a pair goes
 * out only when both its eyes are newer than the last pair's. No lens-phase
 * lock, no shift, no ordinal counting: the stamps are each lens's own.
 */
void
on_eye_sep_locked(xrt_plugin_stereo_camera *c, AImage *img, int64_t ts, int eye, int64_t arrived_boot)
{
	auto &mine = c->pend[eye];
	auto &other = c->pend[1 - eye];
	leia_scam_skew_push(&c->lat_arrive[eye], arrived_boot - ts);
	if (c->last_img_ts[eye] != 0 && ts > c->last_img_ts[eye]) {
		c->sep_period[eye] = leia_scam_sep_period_update(c->sep_period[eye], ts - c->last_img_ts[eye]);
	}
	c->last_img_ts[eye] = ts;
	if (c->sep_period[eye] > 0) {
		c->frame_period_ns = c->sep_period[eye];
		c->period_atomic.store(c->frame_period_ns, std::memory_order_relaxed);
	}
	const int64_t period = c->frame_period_ns;
	int64_t target = 0, tol = 0;
	leia_scam_sep_follow_target(&c->sep_follow, ts, eye == 0, period, c->pair_tol_cfg_ns, &target, &tol);
	int64_t cand[LEIA_SCAM_PAIR_ORDINAL_MAX];
	size_t nc = 0;
	for (const pending_img &q : other) {
		if (nc < sizeof(cand) / sizeof(cand[0])) {
			cand[nc++] = q.ts;
		}
	}
	const int pick = leia_scam_pair_pick(cand, nc, target, tol);
	if (pick < 0) {
		if (!other.empty() && other.back().ts > target + tol) {
			c->rejected++; // the partner can no longer come: the other lens is already past it
		}
		mine.push_back({img, ts, -1});
		for (int side = 0; side < 2; side++) {
			auto &q = c->pend[side];
			while (q.size() > c->pend_depth) {
				c->singles++;
				c->unpaired[side]++;
				drop_image(q.front().img, q.front().fence);
				q.pop_front();
			}
		}
		return;
	}
	const pending_img &partner = other[(size_t)pick];
	const int64_t pts = partner.ts;
	AImage *l = eye == 0 ? img : partner.img;
	AImage *r = eye == 0 ? partner.img : img;
	const int64_t lt = eye == 0 ? ts : pts, rt = eye == 0 ? pts : ts;
	// When the followed gap moves by a period, the pair it first picks can
	// reuse an eye: it does not go out (a consumer never sees an eye repeat or
	// go back).
	if (lt > c->pair_last_ts[0] && rt > c->pair_last_ts[1]) {
		pack_pair_locked(c, l, r, lt, rt, 0);
		c->pair_last_ts[0] = lt;
		c->pair_last_ts[1] = rt;
		const int step = leia_scam_sep_follow_feed(&c->sep_follow, lt, rt, period);
		if (step != 0) {
			uint32_t unlogged = 0;
			if (leia_scam_relock_log_due(&c->relock_log, clock_ns(CLOCK_MONOTONIC), &unlogged)) {
				SCAM_LOG_W("leia stereo camera (android): separate sessions: the lenses drifted past half a frame: "
				           "the right eye now pairs one frame %s (R-L followed %.3f ms, last pair %.3f ms, period "
				           "%.3f ms; %u step(s) this session, %u earlier one(s) not logged)",
				           step > 0 ? "later" : "earlier", (double)c->sep_follow.gap_ns / 1e6,
				           (double)c->sep_follow.last_gap_ns / 1e6, (double)period / 1e6, c->sep_follow.steps,
				           unlogged);
			}
		}
	} else {
		c->relock_pair_drops++;
	}
	drop_image(img, -1);
	// The partner and everything older on each side, each against its own image of the pair.
	const int64_t cut[2] = {lt, rt};
	for (int side = 0; side < 2; side++) {
		auto &q = c->pend[side];
		while (!q.empty() && q.front().ts <= cut[side]) {
			if (!(side == 1 - eye && q.front().ts == pts)) {
				c->unpaired[side]++;
			}
			drop_image(q.front().img, q.front().fence);
			q.pop_front();
		}
	}
}

/*!
 * A lens image arrived on reader @p reader (eye @p eye). @p gpu: a GPU-delivery
 * reader (its images go to the runtime by reference, with their acquire fence,
 * and nothing here reads their pixels); else a CPU one (acquired synchronously,
 * packed).
 */
void
on_eye(xrt_plugin_stereo_camera *c, AImageReader *reader, int eye, bool gpu)
{
	for (;;) {
		AImage *img = nullptr;
		int fence = -1;
		const media_status_t ms = gpu ? AImageReader_acquireNextImageAsync(reader, &img, &fence)
		                               : AImageReader_acquireNextImage(reader, &img);
		if (ms != AMEDIA_OK || img == nullptr) {
			close_fence(fence);
			return;
		}
		int64_t ts = 0;
		AImage_getTimestamp(img, &ts);
		const int64_t arrived_boot = clock_ns(CLOCK_BOOTTIME);
		c->sess_images.fetch_add(1, std::memory_order_relaxed);
		// The tracking frame comes from EVERY main-lens image, before and
		// independent of pairing: CNSDK resets its predictor on a >70 ms gap,
		// so one lost pair must never become a lost tracking frame. Only this
		// reader's thread touches trk_scratch[eye].
		// The tracker's intrinsics are those of the default capture's 4:3 cut;
		// a capture of another aspect (never on the front pair today, which
		// only runs its default capture) would feed it a different field.
		if (!gpu && c->track && eye == c->trk_eye.load(std::memory_order_relaxed) && !c->closing.load()) {
			yuv_view vm{};
			if (yuv_view_of(img, &vm) && (uint64_t)vm.w * c->desc.cap_h == (uint64_t)vm.h * c->desc.cap_w) {
				std::vector<uint8_t> &scratch = c->trk_scratch[eye];
				scratch.resize((size_t)kTrackW * kTrackH);
				crop_track_from_eye(vm, scratch.data());
				push_tracking(c, scratch.data(), kTrackW, ts, true);
			}
		}
		// A pair is out and the runtime is waiting for it: let it take pair_mu
		// before this thread packs under it again (at most 3 ms).
		for (int i = 0; i < 30 && c->pair_unfetched.load(std::memory_order_relaxed) &&
		                c->consumer_waiting.load(std::memory_order_relaxed);
		     i++) {
			std::this_thread::sleep_for(std::chrono::microseconds(100));
		}
		std::lock_guard<std::mutex> lk(c->pair_mu);
		// A reader of a session that was just replaced (spec v8 mode switch or
		// still): its images are no longer this source's.
		if (c->closing.load() || reader != (eye == 0 ? c->rd_l : c->rd_r)) {
			drop_image(img, fence);
			continue;
		}
		c->sep_imgs[eye]++; // both routes: the status line's per-lens rate
		if (!gpu && c->sep_active.load(std::memory_order_relaxed)) {
			on_eye_sep_locked(c, img, ts, eye, arrived_boot);
			continue;
		}
		auto &mine = c->pend[eye];
		auto &other = c->pend[1 - eye];
		leia_scam_skew_push(&c->lat_arrive[eye], arrived_boot - ts);
		// The frame period from this lens's own consecutive stamps, so the
		// tolerance can never span two frames (leia_scam_pair_tolerance_ns).
		if (c->last_img_ts[eye] != 0 && ts > c->last_img_ts[eye] && ts - c->last_img_ts[eye] < 200 * kNsPerMs) {
			c->frame_period_ns = ts - c->last_img_ts[eye];
		}
		c->last_img_ts[eye] = ts;
		c->period_atomic.store(c->frame_period_ns, std::memory_order_relaxed);
		const int64_t tol = leia_scam_pair_tolerance_ns(c->pair_tol_cfg_ns, c->frame_period_ns);
		// Lens phase (leia_scam_phase_*): with a shift of n frames the left
		// image at t pairs with the right image at t + n P, the frame nearest
		// in real exposure time. The image stamps are synthesized and periodic.
		const int shift = c->phase_shift.load(std::memory_order_relaxed);
		const int64_t target = leia_scam_phase_partner_ts(ts, eye == 0, shift, c->frame_period_ns);
		int64_t cand[LEIA_SCAM_PAIR_ORDINAL_MAX];
		size_t nc = 0;
		for (const pending_img &q : other) {
			if (nc < sizeof(cand) / sizeof(cand[0])) {
				cand[nc++] = q.ts;
			}
			if (q.ts == ts && !c->img_stamps_shared.load(std::memory_order_relaxed)) {
				// Both eyes' images of a request carry ONE stamp: a request is its
				// stamp from here (this session), whatever the stamps' spacing.
				c->img_stamps_shared.store(true);
			}
		}
		// Phase 2 (debug.dxr.leia.scam_pair_ordinal): with one stamp per request
		// and a shift, request n + k is the k-th distinct stamp after n. Stamp
		// arithmetic (t + k P within the tolerance) fails where that stamp
		// moves to the other lens's clock or steps; ordinal counting does not.
		// The new image joins its queue first; the freshest complete pair goes.
		const bool ordinal = !gpu && c->pair_ordinal_cfg && shift != 0 &&
		                     c->img_stamps_shared.load(std::memory_order_relaxed);
		if (!ordinal) {
			// Stamp-only entries count requests for the ordinal picker only.
			for (int side = 0; side < 2; side++) {
				auto &q = c->pend[side];
				for (auto qi = q.begin(); qi != q.end();) {
					qi = qi->used ? q.erase(qi) : qi + 1;
				}
			}
			nc = 0;
			for (const pending_img &q : other) {
				if (nc < sizeof(cand) / sizeof(cand[0])) {
					cand[nc++] = q.ts;
				}
			}
		}
		int pick = -1;
		bool own_queued = false;
		if (ordinal) {
			mine.push_back({img, ts, fence});
			own_queued = true;
			int64_t ql[LEIA_SCAM_PAIR_ORDINAL_MAX], qr[LEIA_SCAM_PAIR_ORDINAL_MAX];
			size_t nl = 0, nr = 0;
			for (const pending_img &q : c->pend[0]) {
				if (nl < LEIA_SCAM_PAIR_ORDINAL_MAX) {
					ql[nl++] = q.ts;
				}
			}
			for (const pending_img &q : c->pend[1]) {
				if (nr < LEIA_SCAM_PAIR_ORDINAL_MAX) {
					qr[nr++] = q.ts;
				}
			}
			size_t il = 0, ir = 0;
			if (leia_scam_pair_pick_ordinal(ql, nl, qr, nr, shift, &il, &ir) && !c->pend[0][il].used &&
			    !c->pend[1][ir].used) {
				c->ordinal_pairs++;
				c->ordinal_gaps += leia_scam_pair_stamp_gaps(ql, nl, qr, nr, c->frame_period_ns);
				pending_img &pl = c->pend[0][il];
				pending_img &pr = c->pend[1][ir];
				const bool in_order2 =
				    shift == c->pair_shift_last || (pl.ts > c->pair_last_ts[0] && pr.ts > c->pair_last_ts[1]);
				if (in_order2) {
					pack_pair_locked(c, pl.img, pr.img, pl.ts, pr.ts, shift);
					c->pair_shift_last = shift;
					c->pair_last_ts[0] = pl.ts;
					c->pair_last_ts[1] = pr.ts;
				} else {
					c->relock_pair_drops++;
				}
				// Both images are done; their stamps stay to count requests.
				drop_image(pl.img, pl.fence);
				drop_image(pr.img, pr.fence);
				pl.img = pr.img = nullptr;
				pl.fence = pr.fence = -1;
				pl.used = pr.used = true;
				// Everything up to the pair's OLDER image goes on both sides; the
				// newer eye's older stamps stay (they number the next requests).
				const int64_t cut = std::min(pl.ts, pr.ts);
				for (int side = 0; side < 2; side++) {
					auto &q = c->pend[side];
					while (!q.empty() && q.front().ts <= cut) {
						if (!q.front().used) {
							c->unpaired[side]++;
						}
						drop_image(q.front().img, q.front().fence);
						q.pop_front();
					}
				}
			}
		} else {
			pick = leia_scam_pair_pick(cand, nc, target, tol);
		}
		if (pick >= 0) {
			auto it = other.begin() + pick;
			const int64_t pts = it->ts;
			AImage *l = eye == 0 ? img : it->img;
			AImage *r = eye == 0 ? it->img : img;
			const int64_t lt = eye == 0 ? ts : pts, rt = eye == 0 ? pts : ts;
			// The first pair under a new shift (the lock's decision or a
			// re-lock) goes out only when both its eyes are newer than the
			// last pair's: a consumer never sees an eye repeat or go back.
			// The per-side cut below already makes that so; this keeps it so.
			const bool in_order =
			    shift == c->pair_shift_last || (lt > c->pair_last_ts[0] && rt > c->pair_last_ts[1]);
			if (!in_order) {
				c->relock_pair_drops++;
				const int pf = it->fence;
				AImage *pi = it->img;
				other.erase(it);
				drop_image(pi, pf);
				drop_image(img, fence);
			} else if (gpu) {
				// Both images go out with the pair: the partner leaves its queue here.
				const int pf = it->fence;
				other.erase(it);
				publish_gpu_pair_locked(c, l, eye == 0 ? fence : pf, r, eye == 0 ? pf : fence, lt, rt);
			} else {
				pack_pair_locked(c, l, r, lt, rt, shift);
				AImage_delete(img);
			}
			if (in_order) {
				c->pair_shift_last = shift;
				c->pair_last_ts[0] = lt;
				c->pair_last_ts[1] = rt;
			}
			// Drop the partner and everything older on its own side (each side
			// against its own image of the pair: with a shift they differ); an
			// older image that never paired counts as dropped unpaired.
			const int64_t cut[2] = {lt, rt};
			for (int side = 0; side < 2; side++) {
				auto &q = c->pend[side];
				while (!q.empty() && q.front().ts <= cut[side]) {
					if (!(side == 1 - eye && q.front().ts == pts)) {
						c->unpaired[side]++;
					}
					drop_image(q.front().img, q.front().fence);
					q.pop_front();
				}
			}
			continue;
		}
		if (!ordinal && !other.empty() && other.back().ts > target + tol) {
			// Rejected = the partner can no longer come: the other lens already
			// delivered images past it (with a shift of +1 the left image simply
			// waits for the next right one, which is not a rejection).
			c->rejected++;
		}
		if (!own_queued) {
			mine.push_back({img, ts, fence});
		}
		for (int side = 0; side < 2; side++) {
			auto &q = c->pend[side];
			while (q.size() > c->pend_depth) {
				if (!q.front().used) {
					c->singles++;
					c->unpaired[side]++;
				}
				drop_image(q.front().img, q.front().fence);
				q.pop_front();
			}
		}
	}
}

void
on_eye_l(void *ctx, AImageReader *r)
{
	auto *c = (xrt_plugin_stereo_camera *)ctx;
	on_eye(c, r, 0, false);
}

void
on_eye_r(void *ctx, AImageReader *r)
{
	auto *c = (xrt_plugin_stereo_camera *)ctx;
	on_eye(c, r, 1, false);
}

//! The listeners of GPU-delivery readers (build_session_locked picks them with the readers).
void
on_eye_gpu_l(void *ctx, AImageReader *r)
{
	on_eye((xrt_plugin_stereo_camera *)ctx, r, 0, true);
}

void
on_eye_gpu_r(void *ctx, AImageReader *r)
{
	on_eye((xrt_plugin_stereo_camera *)ctx, r, 1, true);
}

/*!
 * Chooses the lens that feeds the in-app tracker and the intrinsics handed to
 * the cores with it (c->trk_lens, trk_eye, trk_intr, trk_lens_guessed). Run at
 * open, and again from the feeder once a core knows its tracking camera when
 * open had to guess (tracking_feeder). Returns true when the choice changed.
 */
/*!
 * The rate the front pair is asked for. 60 when BOTH lenses list the pair's
 * capture size at 60 fps in the HAL's custom high-frame-rate table
 * (org.quic.camera2.customhfrfps.info.CustomHFRFpsTable: w, h, fps, batch per
 * entry; the tablet lists 1280x960 and 1280x720 at 60), else 30: the standard
 * AE_AVAILABLE_TARGET_FPS_RANGES stop at 30 on that HAL although the session
 * runs at 60 (measured: 58-60 pairs/s, the binned sensor mode).
 * debug.dxr.leia.scam_front_fps=30|60|N overrides it ("auto" = this rule).
 */
int
pick_front_fps(const pair_desc &d, bool *out_listed, bool *out_forced)
{
	const std::string want = prop_str("debug.dxr.leia.scam_front_fps", "auto");
	const int forced = atoi(want.c_str());
	bool both = true;
	for (const char *id : {d.main_id, d.sub_id}) {
		std::vector<int32_t> tbl;
		bool listed = false;
		if (read_vendor_i32(id, "org.quic.camera2.customhfrfps.info.CustomHFRFpsTable", tbl)) {
			for (size_t i = 0; i + 3 < tbl.size(); i += 4) {
				listed = listed || ((uint32_t)tbl[i] == d.cap_w && (uint32_t)tbl[i + 1] == d.cap_h && tbl[i + 2] == 60);
			}
		}
		both = both && listed;
	}
	*out_listed = both;
	*out_forced = forced >= 10 && forced <= 120;
	if (*out_forced) {
		SCAM_LOG_W("leia stereo camera (android): front pair rate %d fps (forced by debug.dxr.leia.scam_front_fps; "
		           "%ux%u per lens %s at 60 fps by both lenses' HAL tables)",
		           forced, d.cap_w, d.cap_h, both ? "is listed" : "is not listed");
		return forced;
	}
	SCAM_LOG_W("leia stereo camera (android): front pair rate %d fps (%ux%u per lens %s at 60 fps by both lenses' "
	           "HAL tables)",
	           both ? 60 : 30, d.cap_w, d.cap_h, both ? "is listed" : "is not listed");
	return both ? 60 : 30;
}

/*!
 * Camera open, rear pair: read both lenses' sensor mode tables (the rate is
 * chosen per capture size by rear_fps_for) and say what they offer.
 */
void
pick_rear_fps(xrt_plugin_stereo_camera *c)
{
	const pair_desc &d = c->desc;
	const char *ids[2] = {d.main_id, d.sub_id};
	for (int i = 0; i < 2; i++) {
		c->sensor_modes[i].clear();
		read_vendor_i32(ids[i], "org.quic.camera2.sensormode.info.SensorModeTable", c->sensor_modes[i]);
	}
	const int forced = atoi(prop_str("debug.dxr.leia.scam_rear_fps", "auto").c_str());
	c->fast_fps_forced = forced >= 10 && forced <= 120;
	c->fast_fps = c->fast_fps_forced ? forced : 0;
	int full[2] = {0, 0};
	const int a = leia_scam_pick_fast_rate(c->sensor_modes[0].data(), c->sensor_modes[0].size(), d.array_w, d.array_h,
	                                       d.cap_w, d.cap_h, &full[0]);
	const int b = leia_scam_pick_fast_rate(c->sensor_modes[1].data(), c->sensor_modes[1].size(), d.array_w, d.array_h,
	                                       d.cap_w, d.cap_h, &full[1]);
	c->fast_fps_listed = a > 30 && a == b;
	c->full_fps = full[0] == full[1] ? full[0] : 0;
	c->rear_fps_logged = 0;
	SCAM_LOG_W("leia stereo camera (android): rear pair rate: the lenses' sensor mode tables %s (full array at %d "
	           "fps)%s",
	           c->fast_fps_listed ? "list a faster whole-field mode" : "list no faster whole-field mode both share",
	           c->full_fps, c->fast_fps_forced ? "; rate forced by debug.dxr.leia.scam_rear_fps" : "");
	if (c->fast_fps_listed) {
		SCAM_LOG_W("leia stereo camera (android): rear pair rate: binned mode listed at %d fps at the default capture "
		           "%ux%u; the stream asks for %d (LEIA_SCAM_REAR_DEFAULT_FPS: the head tracker's lens keeps its rate)",
		           a, d.cap_w, d.cap_h, leia_scam_rear_default_rate(a));
	}
}

//! The rate a rear session of @p cap_w x @p cap_h per lens asks for (30 = the full array).
int
rear_fps_for(const xrt_plugin_stereo_camera *c, uint32_t cap_w, uint32_t cap_h)
{
	if (c->fast_fps_forced) {
		return c->fast_fps;
	}
	const pair_desc &d = c->desc;
	const int a = leia_scam_pick_fast_rate(c->sensor_modes[0].data(), c->sensor_modes[0].size(), d.array_w, d.array_h,
	                                       cap_w, cap_h, nullptr);
	const int b = leia_scam_pick_fast_rate(c->sensor_modes[1].data(), c->sensor_modes[1].size(), d.array_w, d.array_h,
	                                       cap_w, cap_h, nullptr);
	// Not the binned mode's listed rate (59 on the tablet) but 45: on an Android
	// 13 tablet with the head tracker's own lens streaming at 90 fps, the three
	// sensors sustain about 180 frames/s in total. Rear asked at 59 delivers ~49,
	// with the tracker starved to ~73 and the app rendering 35-37 fps; rear at 45
	// delivers 45 with the tracker at 87-90 and render 52-58
	// (LEIA_SCAM_REAR_DEFAULT_FPS, leia_stereo_camera_android_modes.h). Any rate
	// from 36 up to the listed one keeps the binned whole-field mode.
	return leia_scam_rear_default_rate(a == b ? a : 0);
}

bool
pick_tracking_lens(xrt_plugin_stereo_camera *c)
{
	const std::string prev = c->trk_lens;
	// Which lens feeds the tracker: the one the vendor device config names
	// as the tracking camera (its pose is what the in-app engine applies),
	// else the factory block's main lens. A Lume Pad 2's config names none
	// and its service tracks from the main lens; a nubia Pad 3D II's service
	// tracks from the sub lens. debug.dxr.leia.scam_track_lens=<id> forces it.
	char cfg_id[16] = {0};
	std::string forced = prop_str("debug.dxr.leia.scam_track_lens", "");
	const bool have_cfg = leia_cnsdk_get_tracking_camera_id(cfg_id, sizeof(cfg_id));
	// The cores' tracking camera when they know it for sure (CNSDK's own
	// accessor, or the factory main lens matched in the device config;
	// face_tracking_worker), else the factory main lens. Never the device
	// config's cameras[0]: a phone-class config lists camera 0 first while
	// its trackingCameras[0] is camera 1.
	const char *want = !forced.empty() ? forced.c_str() : (have_cfg ? cfg_id : c->desc.main_id);
	const bool use_sub = strcmp(want, c->desc.sub_id) == 0;
	snprintf(c->trk_lens, sizeof(c->trk_lens), "%s", use_sub ? c->desc.sub_id : c->desc.main_id);
	// SBS left eye = sub when lsub; the tracking eye is the one showing trk_lens.
	c->trk_eye.store((use_sub == c->lsub) ? 0 : 1);
	SCAM_LOG_W("leia stereo camera (android): tracking lens %s (%s)", c->trk_lens,
	           !forced.empty() ? "forced by debug.dxr.leia.scam_track_lens"
	           : have_cfg      ? "the cores' tracking camera"
	                           : "factory main lens; no core knows the tracking camera yet");
	leia_scam_lens tl{};
	leia_scam_lens_for_stream(use_sub ? &c->desc.factory.sub : &c->desc.factory.main, c->desc.array_w,
	                          c->desc.array_h, c->desc.cap_w, c->desc.cap_h, &tl);
	{
		const double cw = std::min<double>(c->desc.cap_w, c->desc.cap_h * 4.0 / 3.0);
		const double ch = std::min<double>(c->desc.cap_h, cw * 0.75);
		const double s = (double)kTrackW / cw;
		tl.fx *= s;
		tl.fy *= s;
		tl.cx = (tl.cx - (c->desc.cap_w - cw) / 2.0) * s;
		tl.cy = (tl.cy - (c->desc.cap_h - ch) / 2.0) * s;
	}
	struct leia_cnsdk_ext_intrinsics ei;
	memset(&ei, 0, sizeof(ei));
	ei.width = (int32_t)kTrackW;
	ei.height = (int32_t)kTrackH;
	ei.fx = (float)tl.fx;
	ei.fy = (float)tl.fy;
	ei.cx = (float)tl.cx;
	ei.cy = (float)tl.cy;
	for (int i = 0; i < 8; i++) {
		ei.d[i] = tl.d[i];
	}
	ei.mirrored = true;
	ei.valid = c->desc.calibrated;
	// The head tracker's configured intrinsics describe ITS capture (e.g.
	// 640x480 at 90 fps), which on some modules is a narrower cut of the
	// sensor than our 640x480: the cores prefer those values, re-expressed
	// for our field, over the factory block's (leia_cnsdk_ext_tracking_feed).
	// The field ratio comes from the HAL's sensor-mode table when it has one
	// (leia_scam_track_fov_ratio), else 1 (Camera2: every stream sees the
	// same field); debug.dxr.leia.scam_track_fov_ratio overrides it.
	{
		const uint32_t trk_fps = (uint32_t)std::max(1, atoi(prop_str("debug.dxr.leia.scam_track_fps", "90").c_str()));
		std::vector<int32_t> tbl;
		leia_scam_sensor_mode modes[8];
		size_t nm = 0;
		if (read_vendor_i32(c->trk_lens, "org.quic.camera2.sensormode.info.SensorModeTable", tbl)) {
			nm = leia_scam_parse_sensor_modes(tbl.data(), tbl.size(), modes, 8);
		}
		double r = leia_scam_track_fov_ratio(c->desc.array_w, c->desc.array_h, modes, nm, c->desc.cap_w, c->desc.cap_h,
		                                     (uint32_t)c->fast_fps, kTrackW, kTrackH, trk_fps);
		const char *src = "sensor-mode table";
		if (r > 0.0 && c->desc.cap_w * 3 > c->desc.cap_h * 4) {
			r *= (double)c->desc.cap_h * 4.0 / (3.0 * (double)c->desc.cap_w); // our 4:3 cut of a wider capture
		}
		if (!(r > 0.0)) {
			r = 1.0;
			src = "no sensor-mode table: same field assumed";
		}
		const std::string ov = prop_str("debug.dxr.leia.scam_track_fov_ratio", "");
		const double ovr = ov.empty() ? 0.0 : atof(ov.c_str());
		if (ovr > 0.1 && ovr < 10.0) {
			r = ovr;
			src = "forced by debug.dxr.leia.scam_track_fov_ratio";
		}
		ei.fov_ratio = r;
		snprintf(ei.lens, sizeof(ei.lens), "%s", c->trk_lens);
		SCAM_LOG_W("leia stereo camera (android): tracking frame field = %.4f x the tracker's own %ux%u@%u "
		           "capture (%s; %zu sensor mode(s); our %ux%u@%d cut to 640x480); block-derived fx %.1f",
		           r, kTrackW, kTrackH, trk_fps, src, nm, c->desc.cap_w, c->desc.cap_h, c->fast_fps, tl.fx);
	}
	c->trk_intr = ei; // handed over by start_locked, around the actual open
	c->trk_lens_guessed = forced.empty() && !have_cfg;
	return prev != c->trk_lens;
}

//! Writes one fed tracking frame (exactly the bytes the sink got) as a binary
//! PGM, for checking orientation / aspect / luma against what the tracker expects.
void
dump_tracking_frame(xrt_plugin_stereo_camera *c, const std::string &path, const uint8_t *y)
{
	FILE *f = fopen(path.c_str(), "wb");
	if (f == nullptr) {
		SCAM_LOG_W("leia stereo camera (android): tracking frame dump: cannot write %s", path.c_str());
		return;
	}
	fprintf(f, "P5\n%u %u\n255\n", kTrackW, kTrackH);
	const size_t n = fwrite(y, 1, (size_t)kTrackW * kTrackH, f);
	fclose(f);
	SCAM_LOG_W("leia stereo camera (android): tracking frame dump: wrote %s (%zu bytes Y8 %ux%u, lens %s, "
	           "unturned sensor-native, as fed to the shared-camera sink)",
	           path.c_str(), n, kTrackW, kTrackH, c->trk_lens);
}

/*!
 * Hands tracking frames to CNSDK through the C API (leia_cnsdk_ext_tracking_feed
 * -> leia_shared_camera_sink_on_image) with a tight 640-stride Y8 buffer and
 * no rotation. That path never had the Java/JNI SharedCameraSink bugs fixed by
 * CNSDK #762 (padded strides, non-zero rotation), so nothing here changes when
 * the plug-in pins a CNSDK >= 0.10.88.
 *
 * This thread exists so that nothing the engine does can reach the camera:
 * the engine runs detection on the caller's thread, and its idle throttle
 * SLEEPS the caller 500 ms per skipped frame (CNSDK engine FrameThrottle,
 * active 5 s after start once no face was seen for 2 s). The capture callback
 * only overwrites the latest-frame slot (push_tracking), so a sleeping engine
 * costs tracking frames, never camera pairs. The 10 s rate WARN below is where
 * that shows: fed/s far under captured/s with stalls > 0 is the throttle.
 *
 * Dump: touch <external files dir>/dxr_track_dump_trigger (the host process's
 * /sdcard/Android/data/<pkg>/files) and the next fed frame is written beside it
 * as dxr_track_frame.pgm.
 */
std::string
skew_str(const leia_scam_skew_window &w);

/*!
 * The timestamp handed to the tracker for a frame whose sensor stamp is
 * @p ts_boot (start of exposure, BOOTTIME).
 *
 * CNSDK's predictor wants the time the eyes were actually sampled: stamp +
 * exposure / 2 + rolling-shutter skew x (eye row / rows). Its own camera hands
 * it the capture result for that; the shared-camera sink has no such field, so
 * for a fed frame it falls back to constants that amount to stamp + 8.5 ms
 * (kTrackAssumedOffsetNs). The stereo stream's lens runs
 * auto-exposure up to a whole frame period and its own sensor mode, so the
 * real offset is larger and changes with the light; the difference would go
 * straight into the prediction as a timing error. The stamp is therefore moved
 * by (exposure / 2 + skew / 2) - the assumed offset, so that what the predictor
 * computes is the middle of this frame's exposure at the image centre. The
 * eye's own row is not known here; the predictor's row term (its assumed skew
 * x (row / rows - 1/2)) stays, with the service camera's skew.
 *
 * Bounded to [-10, +60] ms; nothing reported yet = the raw stamp.
 *
 * A STOPGAP, used only while the loaded CNSDK has no timed sink call
 * (feed_tracker): with leia_shared_camera_sink_on_image_timed the frame
 * carries its exposure and skew and the stamp is never touched. Remove this
 * once every supported CNSDK has the call. debug.dxr.leia.scam_track_stamp=raw
 * turns it off (and feeds the image stamp); every other value leaves it on.
 */
int64_t
stamp_for_tracker(xrt_plugin_stereo_camera *c, int64_t ts_boot)
{
	const int64_t e = c->trk_exposure_ns.load(std::memory_order_relaxed);
	const int64_t k = c->trk_rs_skew_ns.load(std::memory_order_relaxed);
	int64_t shift = 0;
	if (c->trk_stamp_mid && e > 0) {
		shift = e / 2 + (k > 0 ? k / 2 : 0) - c->trk_assumed_ns;
		shift = std::max<int64_t>(-10 * kNsPerMs, std::min<int64_t>(60 * kNsPerMs, shift));
	}
	c->trk_shift_ns.store(shift, std::memory_order_relaxed);
	return ts_boot + shift;
}

[[maybe_unused]] bool
lookup_result(xrt_plugin_stereo_camera *c, int64_t ts, hal_rec *out, bool still = false, int lens = -1);

/*!
 * One frame to the tracker. With a CNSDK that has the timed sink call
 * (leia_cnsdk_ext_tracking_timed_available) the frame goes in with @p ts_boot
 * (resolve_track_stamp: the lens's own physical stamp, never shifted) and its
 * own capture timing, looked up by the image stamp @p ts_img: this frame's exposure
 * time and the rolling-shutter skew of the rows the tracker frame covers, from
 * its capture result when that is already here ("not reported" otherwise: the
 * tracker then keeps the last timing it saw). Without
 * it (every CNSDK released so far): the stamp shift of stamp_for_tracker, a
 * stopgap that goes away when the timed call ships.
 * Returns the stamp the tracker got, 0 when the frame was not handed over.
 */
/*!
 * The stamp a fed frame carries: the tracking lens's PHYSICAL capture-result
 * SENSOR_TIMESTAMP of the frame whose image stamp is @p ts_img (see
 * trk_stamp_phys), or the image stamp itself with
 * debug.dxr.leia.scam_track_stamp=image|raw.
 *
 * The result is looked up by the image stamp. Not here yet: the frame is held
 * for it until @p arrived_boot + trk_wait_ns, unless results have proved too
 * late to wait for (trk_estimate), an offset is known AND it has been stable
 * over the last second (leia_tsp_should_wait): an offset that is moving makes
 * the estimate wrong by as much as it moved, so the frame waits for its
 * result all the same. Not waited for, and after a hold that ran out: image
 * stamp - the session's last (image - physical) offset, remembered in trk_est
 * so the recorder's X row of the frame carries the same stamp. A HAL without
 * per-lens stamps: the image stamp. 0 = drop the frame (the first frames of a
 * session, before any result). @p out_path: how this frame got its stamp.
 */
int64_t
resolve_track_stamp(xrt_plugin_stereo_camera *c, int64_t ts_img, int64_t arrived_boot, leia_tsp_path *out_path)
{
	*out_path = LEIA_TSP_PATH_IMAGE;
	if (!c->trk_stamp_phys) {
		return ts_img;
	}
	if (c->sep_active.load()) {
		// Separate sessions: the tracking lens is a camera of its own, and its
		// image stamp IS its capture result's SENSOR_TIMESTAMP (that lens's own
		// start of exposure). Nothing to hold or estimate.
		(void)arrived_boot;
		std::lock_guard<std::mutex> lk(c->trk_mu);
		*out_path = LEIA_TSP_PATH_PHYSICAL;
		c->trk_n_path[*out_path]++;
		c->trk_n_exact++;
		return ts_img;
	}
	int64_t stamp = 0, held = 0;
	bool timeout = false, estimated = false, no_result = false;
	bool waited = false, for_drift = false, have_off = false;
	leia_tsp_gap_verdict gap_verdict = LEIA_TSP_GAP_REAL;
	int64_t gap_off = 0;
	leia_tsp_offset_state off_state = LEIA_TSP_OFFSET_UNPROVEN;
	{
		// Before res_mu: the two are never held together.
		std::lock_guard<std::mutex> lk(c->trk_mu);
		off_state = leia_tsp_state(&c->trk_drift, clock_ns(CLOCK_MONOTONIC), nullptr);
	}
#ifdef LEIA_SCAM_V8
	{
		const bool right = strcmp(c->trk_lens, c->left_id) != 0;
		auto phys_of = [&](const hal_rec *r) -> int64_t {
			if (r == nullptr) {
				return 0;
			}
			const leia_scam_hal_result &hr = right ? r->right : r->left;
			return (right ? r->have_right : r->have_left) && hr.have_timestamp ? hr.timestamp : -1;
		};
		std::unique_lock<std::mutex> lk(c->res_mu);
		int64_t p = phys_of(find_stream_result_locked(c, ts_img));
		// A bound fixed by debug.dxr.leia.scam_track_stamp_wait_ms is taken as
		// given: only the automatic "results are late, estimate" is overridden.
		if (p == 0 && leia_tsp_should_wait(c->trk_estimate.load(), c->trk_off_have.load(),
		                                   c->trk_wait_auto ? off_state : LEIA_TSP_OFFSET_STABLE, &for_drift)) {
			const int64_t t0 = clock_ns(CLOCK_BOOTTIME);
			const int64_t left = arrived_boot + c->trk_wait_ns - t0;
			waited = true;
			if (left > 0) {
				c->res_cv.wait_for(lk, std::chrono::nanoseconds(left), [&] {
					p = phys_of(find_stream_result_locked(c, ts_img));
					return p != 0 || c->trk_quit.load();
				});
				held = clock_ns(CLOCK_BOOTTIME) - t0;
			}
			timeout = p == 0;
		}
		no_result = p == 0;
		have_off = c->trk_off_have.load();
		if (p > 0 && c->trk_gap_correct) {
			// Phase 2: the per-lens stamps of this request are COPIES of the
			// shared clock's lens: the tracking lens's own start is that stamp
			// plus the estimated gap (either sign, any size: never capped),
			// unless the tracking lens owns the clock. Owner or gap unknown:
			// left as it is, counted.
			const hal_rec *hr = find_stream_result_locked(c, ts_img);
			const bool copies = hr != nullptr && hr->have_left && hr->have_right && hr->left.have_timestamp &&
			                    hr->right.have_timestamp && hr->left.timestamp == hr->right.timestamp;
			int64_t off = 0;
			gap_verdict = leia_tsp_gap_offset(copies, right ? 1 : 0, c->owner_eye.load(), c->follow.est_usable,
			                                  c->follow.est_gap_ns, &off);
			if (gap_verdict == LEIA_TSP_GAP_CORRECT) {
				p += off;
				gap_off = off;
			}
		}
		if (p > 0) {
			stamp = p;
		} else if (have_off) {
			stamp = ts_img - c->trk_off_ns.load();
			estimated = true;
			auto &e = c->trk_est[c->trk_est_next];
			e.img_ts = ts_img;
			e.fed = stamp;
			c->trk_est_next = (c->trk_est_next + 1) % (sizeof(c->trk_est) / sizeof(c->trk_est[0]));
		}
	}
#else
	(void)arrived_boot;
#endif
	std::lock_guard<std::mutex> lk(c->trk_mu);
	if (held > 0) {
		leia_scam_skew_push(&c->trk_hold, held);
		c->trk_n_held++;
	}
	c->trk_n_timeout += timeout ? 1 : 0;
	c->trk_n_drift_wait += waited && for_drift ? 1 : 0;
	const bool dropped = stamp == 0 && no_result && c->trk_sess_dropped < 60;
	*out_path = leia_tsp_path_of(stamp != 0 && !estimated, waited, for_drift, have_off, dropped);
	if (gap_verdict == LEIA_TSP_GAP_CORRECT) {
		*out_path = LEIA_TSP_PATH_GAP_CORRECTED;
		c->trk_gap_corrected++;
	} else if (gap_verdict == LEIA_TSP_GAP_UNKNOWN) {
		c->trk_gap_unknown++;
		const int64_t now = clock_ns(CLOCK_MONOTONIC);
		if (now - c->trk_gap_log_ns >= 10LL * 1000 * 1000 * 1000) {
			c->trk_gap_log_ns = now;
			SCAM_LOG_W("leia stereo camera (android): tracking stamp: the per-lens stamps are copies and %s: the "
			           "fed stamp may be off by the capture gap (%llu such frame(s), %llu corrected, this open)",
			           c->owner_eye.load() < 0 ? "whose lens the shared stamp is is UNKNOWN (a clock event)"
			                                   : "the capture-gap estimate is UNKNOWN",
			           (unsigned long long)c->trk_gap_unknown, (unsigned long long)c->trk_gap_corrected);
		}
	}
	(void)gap_off;
	c->trk_n_path[*out_path]++;
	if (stamp == 0) {
		// Neither its result nor an offset. At the start of a session (the
		// results are a few frames behind) the frame is dropped: nothing may
		// reach the tracker with a stamp that is known to be wrong by a
		// session-dependent amount. Bounded, so a HAL whose results never come
		// still tracks, on the image stamp.
		if (no_result && c->trk_sess_dropped < 60) {
			c->trk_sess_dropped++;
			return 0;
		}
		c->trk_n_image++;
		return ts_img;
	}
	(estimated ? c->trk_n_est : c->trk_n_exact)++;
	return stamp;
}

int64_t
feed_tracker(xrt_plugin_stereo_camera *c, const uint8_t *y, int64_t ts_img, int64_t ts_boot)
{
	const bool timed = leia_cnsdk_ext_tracking_timed_available();
	if (timed != c->trk_timed.load() || !c->trk_timed_logged.exchange(true)) {
		c->trk_timed.store(timed);
		SCAM_LOG_W("leia stereo camera (android): fed tracking frames %s",
		           timed ? "carry their capture timing (leia_shared_camera_sink_on_image_timed): the unshifted "
		                   "sensor stamp, exposure and rolling-shutter skew per frame"
		                 : "carry a timestamp only (this CNSDK has no leia_shared_camera_sink_on_image_timed): the "
		                   "stamp is moved to the middle of the exposure and readout instead (stopgap, "
		                   "debug.dxr.leia.scam_track_stamp)");
	}
	if (!timed) {
		const int64_t stamp = stamp_for_tracker(c, ts_boot);
		leia_cnsdk_ext_tracking_feed(y, (int32_t)kTrackW, (int32_t)kTrackH, stamp);
		return stamp;
	}
	c->trk_shift_ns.store(0, std::memory_order_relaxed);
	// The very first frames of a stream wait for the first capture result
	// (they are dropped, not queued): before it the tracker would have no
	// timing at all for this camera. After that a frame never waits for its
	// own result: it goes in at once with "not reported" (-1) and the tracker
	// uses the last timing it saw.
	if (c->trk_exposure_ns.load(std::memory_order_relaxed) <= 0) {
		return 0;
	}
	struct leia_cnsdk_ext_capture_timing t = {};
	t.exposure_ns = -1;
	t.rolling_shutter_skew_ns = -1;
	bool have_result = false;
#ifdef LEIA_SCAM_V8
	hal_rec rec;
	const bool trk_left = strcmp(c->trk_lens, c->left_id) == 0;
	if (lookup_result(c, ts_img, &rec, false, c->sep_active.load() ? (trk_left ? 0 : 1) : -1)) {
		const leia_scam_hal_result &hr = trk_left ? rec.left : rec.right;
		if (hr.have_exposure && hr.exposure_ns > 0) {
			t.exposure_ns = hr.exposure_ns;
			have_result = true;
		}
	}
#endif
	if (!have_result) {
		leia_cnsdk_ext_tracking_feed_timed(y, (int32_t)kTrackW, (int32_t)kTrackH, ts_boot, &t);
		return ts_boot;
	}
	// The skew the HAL reports spans the rows the sensor read out for the
	// capture; the tracker frame is the capture's centre 4:3 cut (all of it
	// for a 4:3 capture), scaled: the same rows, or a centred part of them.
	const double cut_w = std::min<double>(c->desc.cap_w, c->desc.cap_h * 4.0 / 3.0);
	const double cut_h = std::min<double>(c->desc.cap_h, cut_w * 0.75);
	const double rows = c->desc.cap_h > 0 ? cut_h / (double)c->desc.cap_h : 1.0;
	t.rolling_shutter_skew_ns = (int64_t)((double)c->trk_rs_skew_ns.load(std::memory_order_relaxed) * rows);
	leia_cnsdk_ext_tracking_feed_timed(y, (int32_t)kTrackW, (int32_t)kTrackH, ts_boot, &t);
	return ts_boot;
}

//! What a recording of the fed frames says about the running session (rec_open_locked).
int32_t
lens_timestamp_source(const char *lens_id)
{
	int32_t src = -1;
	ACameraMetadata *m = nullptr;
	if (ACameraManager_getCameraCharacteristics(mgr(), lens_id, &m) == ACAMERA_OK && m != nullptr) {
		ACameraMetadata_const_entry e{};
		if (ACameraMetadata_getConstEntry(m, ACAMERA_SENSOR_INFO_TIMESTAMP_SOURCE, &e) == ACAMERA_OK && e.count > 0) {
			src = e.data.u8[0];
		}
		ACameraMetadata_free(m);
	}
	return src;
}

//! The lens lists MANUAL_SENSOR and MANUAL_POST_PROCESSING (exposure following needs both).
bool
lens_has_manual(const char *lens_id)
{
	bool sensor = false, post = false;
	ACameraMetadata *m = nullptr;
	if (ACameraManager_getCameraCharacteristics(mgr(), lens_id, &m) == ACAMERA_OK && m != nullptr) {
		ACameraMetadata_const_entry e{};
		if (ACameraMetadata_getConstEntry(m, ACAMERA_REQUEST_AVAILABLE_CAPABILITIES, &e) == ACAMERA_OK) {
			for (uint32_t i = 0; i < e.count; i++) {
				sensor = sensor || e.data.u8[i] == ACAMERA_REQUEST_AVAILABLE_CAPABILITIES_MANUAL_SENSOR;
				post = post || e.data.u8[i] == ACAMERA_REQUEST_AVAILABLE_CAPABILITIES_MANUAL_POST_PROCESSING;
			}
		}
		ACameraMetadata_free(m);
	}
	return sensor && post;
}

/*!
 * Start (or carry on, with the new session's header rows) the recording of
 * the fed frames when debug.cnsdk.record + debug.cnsdk.cam.stats ask for one.
 * Camera thread or feeder; takes rec_mu.
 */
void
rec_session(xrt_plugin_stereo_camera *c)
{
	if (!c->desc.front || !c->track) {
		return;
	}
	std::lock_guard<std::mutex> lk(c->rec_mu);
	if (c->rec != nullptr && !leia_scam_rec_alive(c->rec)) {
		leia_scam_rec_close(c->rec, "stop");
		c->rec = nullptr;
	}
	if (c->rec == nullptr && !leia_scam_rec_wanted()) {
		return;
	}
	leia_scam_rec_info i = {};
	i.lens_id = c->trk_lens;
	i.width = (int32_t)kTrackW;
	i.height = (int32_t)kTrackH;
	i.fps = c->sess_fps;
	i.capture_w = (int32_t)c->desc.cap_w;
	i.capture_h = (int32_t)c->desc.cap_h;
	i.timestamp_source = lens_timestamp_source(c->trk_lens);
	i.manual_exposure_ns = c->rec_manual_ns;
	i.manual_iso = c->rec_manual_iso;
	i.manual_request_ok = c->rec_manual_ok;
	i.awb_daylight = c->rec_awb_ok;
	i.timed_sink = leia_cnsdk_ext_tracking_timed_available();
	i.stamp_physical = c->trk_stamp_phys;
	if (c->rec == nullptr) {
		c->rec = leia_scam_rec_open(&i);
	} else {
		leia_scam_rec_session(c->rec, &i);
	}
}

void
tracking_feeder(xrt_plugin_stereo_camera *c)
{
	std::vector<uint8_t> local;
	leia_tfs stats;
	leia_tfs_init(&stats, clock_ns(CLOCK_MONOTONIC));
	{
		uint64_t polls = 0, faces = 0;
		leia_cnsdk_face_poll_counters(&polls, &faces);
		stats.captured_at = c->trk_in.load();
		stats.faces_at = faces;
		stats.polls_at = polls;
	}
	const std::string &dir = ext_files_dir();
	const std::string trigger = dir.empty() ? std::string() : dir + "/dxr_track_dump_trigger";
	int64_t next_trigger_check_ns = 0;
	int64_t next_lens_check_ns = 0;
	for (;;) {
		int64_t ts = 0, arrived = 0;
		bool have = false;
		{
			std::unique_lock<std::mutex> lk(c->trk_mu);
			// Bounded: the rate report must also come out when no frame does.
			c->trk_cv.wait_for(lk, std::chrono::milliseconds(1000),
			                   [c] { return c->trk_quit.load() || c->trk_have; });
			if (c->trk_quit.load()) {
				return;
			}
			if (c->trk_have) {
				local.swap(c->trk_slot);
				ts = c->trk_ts_boot;
				arrived = c->trk_arrive_boot;
				c->trk_have = false;
				have = true;
			}
		}
		if (have) {
			// The frame's own stamp first (it may be held for its capture result):
			// the hold is the camera's latency, not the engine's call.
			leia_tsp_path path = LEIA_TSP_PATH_IMAGE;
			const int64_t stamp = resolve_track_stamp(c, ts, arrived, &path);
			const int64_t t0 = clock_ns(CLOCK_MONOTONIC);
			const int64_t b0 = clock_ns(CLOCK_BOOTTIME);
			const int64_t fed_stamp = stamp != 0 ? feed_tracker(c, local.data(), ts, stamp) : 0;
			const int64_t t1 = clock_ns(CLOCK_MONOTONIC);
			if (fed_stamp != 0) {
				// The mirror rig's camera rows and thumbnail of this frame, after
				// the feed: what the recording costs never delays the tracker.
				std::lock_guard<std::mutex> lk(c->rec_mu);
				if (c->rec != nullptr && !leia_scam_rec_alive(c->rec)) {
					leia_scam_rec_close(c->rec, "stop");
					c->rec = nullptr;
				}
				if (c->rec != nullptr) {
					leia_scam_rec_frame(c->rec, local.data(), fed_stamp, arrived, arrived);
					leia_scam_rec_engine(c->rec, fed_stamp, b0, b0 + (t1 - t0), (int32_t)path);
				}
			}
			{
				std::lock_guard<std::mutex> lk(c->trk_mu);
				leia_scam_skew_push(&c->lat_trk_feed, b0 - stamp);
				leia_scam_skew_push(&c->lat_trk_done, b0 + (t1 - t0) - stamp);
			}
			leia_tfs_on_feed(&stats, t0, t1);
			c->trk_busy_ns += t1 - t0;
			c->trk_fed++;
			if (!trigger.empty() && t1 >= next_trigger_check_ns) {
				next_trigger_check_ns = t1 + 1000 * kNsPerMs;
				struct stat st;
				if (stat(trigger.c_str(), &st) == 0) {
					unlink(trigger.c_str());
					dump_tracking_frame(c, dir + "/dxr_track_frame.pgm", local.data());
				}
			}
		}
		// Open had to guess the tracking lens (the stream can open before this
		// process's core has read its device config): feed the lens the engine
		// is configured for (its pose and intrinsics) as soon as a core knows.
		const int64_t now = clock_ns(CLOCK_MONOTONIC);
		if (c->trk_lens_guessed && now >= next_lens_check_ns) {
			next_lens_check_ns = now + 1000 * kNsPerMs;
			char known[16] = {0};
			if (leia_cnsdk_get_tracking_camera_id(known, sizeof(known))) {
				std::lock_guard<std::mutex> lk(c->cam_mu);
				const std::string was = c->trk_lens;
				if (pick_tracking_lens(c)) {
					leia_cnsdk_ext_tracking_set_intrinsics(&c->trk_intr);
					SCAM_LOG_W("leia stereo camera (android): tracking lens %s -> %s once the cores knew their "
					           "tracking camera (\"%s\"); fed frames now come from lens %s",
					           was.c_str(), c->trk_lens, known, c->trk_lens);
				}
			}
		}
		uint64_t polls = 0, faces = 0;
		leia_cnsdk_face_poll_counters(&polls, &faces);
		leia_tfs_report r;
		if (leia_tfs_report_due(&stats, clock_ns(CLOCK_MONOTONIC), c->trk_in.load(), faces, polls, &r)) {
			SCAM_LOG_W("leia stereo camera (android): tracking feed %.1f captured/s -> %.1f fed/s to the sink "
			           "(call avg %.1f ms max %.0f ms, longest gap %.0f ms, %llu engine stall(s) >= 400 ms), "
			           "viewer %.1f/s of %.1f core polls/s (no-viewer hold not counted), lens %s",
			           r.captured_per_s, r.fed_per_s, r.avg_call_ms, r.max_call_ms, r.max_gap_ms,
			           (unsigned long long)r.stalls, r.faces_per_s, r.polls_per_s, c->trk_lens);
			// When the fed frame is, against its sensor stamp, and what stamp the
			// tracker got for it (stamp_for_tracker).
			std::string arrive, feed, done, lag, hold, off, step;
			uint32_t n_exact, n_held, n_est, n_timeout, n_image, n_drift_wait;
			uint32_t n_path[LEIA_TSP_PATH_COUNT];
			leia_tsp_offset_state off_state;
			int64_t off_spread = 0;
			{
				std::lock_guard<std::mutex> lk(c->trk_mu);
				arrive = skew_str(c->lat_trk_arrive);
				feed = skew_str(c->lat_trk_feed);
				done = skew_str(c->lat_trk_done);
				lag = skew_str(c->trk_lag);
				hold = skew_str(c->trk_hold);
				off = skew_str(c->trk_off);
				step = skew_str(c->trk_off_step);
				n_exact = c->trk_n_exact;
				n_held = c->trk_n_held;
				n_est = c->trk_n_est;
				n_timeout = c->trk_n_timeout;
				n_image = c->trk_n_image;
				n_drift_wait = c->trk_n_drift_wait;
				c->trk_n_exact = c->trk_n_held = c->trk_n_est = c->trk_n_timeout = c->trk_n_image = 0;
				c->trk_n_drift_wait = 0;
				for (int i = 0; i < LEIA_TSP_PATH_COUNT; i++) {
					n_path[i] = c->trk_n_path[i];
					c->trk_n_path[i] = 0;
				}
				off_state = leia_tsp_state(&c->trk_drift, clock_ns(CLOCK_MONOTONIC), &off_spread);
				leia_scam_skew_reset(&c->lat_trk_arrive);
				leia_scam_skew_reset(&c->lat_trk_feed);
				leia_scam_skew_reset(&c->lat_trk_done);
				leia_scam_skew_reset(&c->trk_lag);
				leia_scam_skew_reset(&c->trk_hold);
				leia_scam_skew_reset(&c->trk_off);
				leia_scam_skew_reset(&c->trk_off_step);
			}
			SCAM_LOG_W("leia stereo camera (android): tracking timing (10 s), min/med/max: frame arrives %s after its "
			           "IMAGE stamp, feed starts %s and returns %s after the stamp it was fed with (BOOTTIME, start of "
			           "exposure); lens %s exposure %.2f ms, rolling-shutter skew %.2f ms; stamp handed to the tracker = "
			           "%s %+.2f ms (%s)",
			           arrive.c_str(), feed.c_str(), done.c_str(), c->trk_lens,
			           (double)c->trk_exposure_ns.load() / 1e6, (double)c->trk_rs_skew_ns.load() / 1e6,
			           c->trk_stamp_phys ? "physical stamp" : "image stamp", (double)c->trk_shift_ns.load() / 1e6,
			           c->trk_timed.load()
			               ? "unshifted: the frame carries its capture timing"
			           : !c->trk_stamp_mid
			               ? "unshifted: debug.dxr.leia.scam_track_stamp=raw"
			               : c->trk_exposure_ns.load() > 0
			                     ? "middle of the exposure and of the readout, less what the tracker adds itself"
			                     : "unshifted: no capture result for the lens yet");
			// Where the stamp came from: the wait for the lens's own capture result.
			SCAM_LOG_W("leia stereo camera (android): tracking stamp (10 s, %d fps), source %s: capture result arrives "
			           "%s after its image (min/med/max; < 0 = before it); frames held for it %s, bound %.1f ms (%s); "
			           "of the fed frames %u carry the result's own stamp (%u of them held), %u an estimate, %u the "
			           "image stamp, %u hold(s) ran out; image - physical stamp %s, its change result to result %s",
			           c->sess_fps, c->trk_stamp_phys ? "PHYSICAL" : "IMAGE", lag.c_str(), hold.c_str(),
			           (double)c->trk_wait_ns / 1e6,
			           !c->trk_wait_auto          ? "debug.dxr.leia.scam_track_stamp_wait_ms"
			           : c->trk_estimate.load()  ? "results over 3 ms late: estimating while the offset is stable"
			                                     : "waiting",
			           n_exact, n_held, n_est, n_image, n_timeout, off.c_str(), step.c_str());
			// One count per frame: which path gave it its stamp.
			SCAM_LOG_W("leia stereo camera (android): tracking stamp paths (10 s): physical %u, held %u, estimated %u, "
			           "waited-because-drifting %u, wait-ran-out %u, image %u, dropped %u; %u wait(s) were made only "
			           "because the offset was not stable; the offset over the last second: %s (spread %.3f ms, moving = "
			           "over 0.5 ms)",
			           n_path[LEIA_TSP_PATH_PHYSICAL], n_path[LEIA_TSP_PATH_HELD], n_path[LEIA_TSP_PATH_ESTIMATED],
			           n_path[LEIA_TSP_PATH_WAITED_DRIFT], n_path[LEIA_TSP_PATH_TIMEOUT], n_path[LEIA_TSP_PATH_IMAGE],
			           n_path[LEIA_TSP_PATH_DROPPED], n_drift_wait,
			           off_state == LEIA_TSP_OFFSET_STABLE   ? "STABLE"
			           : off_state == LEIA_TSP_OFFSET_MOVING ? "MOVING"
			                                                 : "not proven stable",
			           (double)off_spread / 1e6);
		}
	}
}

const char *
fps_why_str(xrt_plugin_stereo_camera::fps_why w)
{
	using W = xrt_plugin_stereo_camera::fps_why;
	switch (w) {
	case W::SESSION_REJECTED: return "the camera rejected the session configuration at the fast rate";
	case W::REPEAT_REJECTED: return "the camera rejected the repeating request at the fast rate";
	case W::NO_IMAGE_TWICE: return "two sessions in a row at the fast rate delivered no image";
	default: return "none";
	}
}

/*!
 * A session at the fast rate ended without one image, for a reason that is
 * not the device being taken away (@p what). The first proves nothing and the
 * reopen asks for the fast rate again; the second in a row is the rate's
 * fault as far as anyone can tell. True = it now falls back to 30.
 */
bool
fast_fps_strike(xrt_plugin_stereo_camera *c, const char *what, int code)
{
	c->fast_fps_strikes++;
	if (c->fast_fps_strikes >= 2) {
		c->fast_fps_why = xrt_plugin_stereo_camera::fps_why::NO_IMAGE_TWICE;
		SCAM_LOG_W("leia stereo camera (android): %s pair falls back to 30 fps for this open: %s (%d fps; the "
		           "second: %s, code %d)",
		           c->desc.front ? "front" : "rear", fps_why_str(c->fast_fps_why), c->sess_fps, what, code);
		return true;
	}
	SCAM_LOG_W("leia stereo camera (android): %s pair session at %d fps ended without an image (%s, code %d): "
	           "one such session is not evidence against the rate, the next attempt asks for %d fps again (a "
	           "second in a row falls back to 30)",
	           c->desc.front ? "front" : "rear", c->sess_fps, what, code, c->sess_fps);
	return false;
}

//! The id of @p d for the logs (separate sessions: the lens's; else the logical camera's).
const char *
dev_id_of(const xrt_plugin_stereo_camera *c, const ACameraDevice *d)
{
	const char *id = d != nullptr ? ACameraDevice_getId(d) : nullptr;
	return id != nullptr ? id : c->desc.logical_id;
}

// Either lens's device lost on the separate route fails the pair: the watchdog
// tears both down and re-opens them (supervise).
void
dev_disconnected(void *ctx, ACameraDevice *d)
{
	auto *c = (xrt_plugin_stereo_camera *)ctx;
	c->device_disconnected = true;
	c->device_failed = true;
	SCAM_LOG_W("leia stereo camera (android): camera %s DISCONNECTED%s", dev_id_of(c, d),
	           c->sep_active.load() ? " (separate sessions: the pair's other lens goes down with it)" : "");
	c->cv.notify_all();
}

void
dev_error(void *ctx, ACameraDevice *d, int error)
{
	auto *c = (xrt_plugin_stereo_camera *)ctx;
	c->device_failed = true;
	c->device_error = error;
	SCAM_LOG_W("leia stereo camera (android): camera %s ERROR %d%s", dev_id_of(c, d), error,
	           c->sep_active.load() ? " (separate sessions: the pair's other lens goes down with it)" : "");
	c->cv.notify_all();
}

void
ses_noop(void *, ACameraCaptureSession *)
{}

/*
 *
 * Capture results (spec v8 §5.6): the logical camera's per-frame metadata and
 * the SBS left lens's physical result, kept in a small ring keyed by the
 * sensor timestamp; get_capture_result and the still look a pair up by it.
 *
 */

//! What @p m reports; @p ts gets its SENSOR_TIMESTAMP when non-NULL.
[[maybe_unused]] void
read_hal_result(const ACameraMetadata *m, leia_scam_hal_result *r, int64_t *ts)
{
	ACameraMetadata_const_entry e{};
	if (ts != nullptr && ACameraMetadata_getConstEntry(m, ACAMERA_SENSOR_TIMESTAMP, &e) == ACAMERA_OK && e.count > 0) {
		*ts = e.data.i64[0];
	}
	if (ACameraMetadata_getConstEntry(m, ACAMERA_CONTROL_AF_STATE, &e) == ACAMERA_OK && e.count > 0) {
		r->have_af_state = true;
		r->af_state = e.data.u8[0];
	}
	if (ACameraMetadata_getConstEntry(m, ACAMERA_LENS_FOCUS_DISTANCE, &e) == ACAMERA_OK && e.count > 0) {
		r->have_focus_distance = true;
		r->focus_distance = e.data.f[0];
	}
	if (ACameraMetadata_getConstEntry(m, ACAMERA_SENSOR_EXPOSURE_TIME, &e) == ACAMERA_OK && e.count > 0) {
		r->have_exposure = true;
		r->exposure_ns = e.data.i64[0];
	}
	if (ACameraMetadata_getConstEntry(m, ACAMERA_SENSOR_SENSITIVITY, &e) == ACAMERA_OK && e.count > 0) {
		r->have_iso = true;
		r->iso = e.data.i32[0];
	}
	if (ACameraMetadata_getConstEntry(m, ACAMERA_LENS_STATE, &e) == ACAMERA_OK && e.count > 0) {
		r->have_lens_state = true;
		r->lens_state = e.data.u8[0];
	}
	if (ts != nullptr && *ts != 0) {
		r->have_timestamp = true;
		r->timestamp = *ts;
	}
}

#ifdef LEIA_SCAM_V8
/*!
 * ACaptureSessionLogicalCamera completion (HAL thread): the logical result
 * (focus distance; AF state with HAL AF) and both lenses' physical results
 * (exposure, ISO, LENS_STATE, SENSOR_TIMESTAMP). Also counts whether the two
 * lenses' stamps are ever different (leia_scam_eye_times_tracker).
 */
/*!
 * Under res_mu, HAL thread: one stream request's result into the session's
 * pairing decision (leia_scam_follow_*): the lens-phase lock until it decided,
 * the re-lock after. On the lock's decision the pairing shift takes effect,
 * frames are released (or a restart is due), and one WARN says what happened
 * (plus one when the session's per-lens stamps are copies of one stamp). On a
 * re-lock change the shift goes to the pairing through phase_shift the same
 * way, with one WARN (rate-limited per open).
 */
//! Under res_mu: the phase-2 follower's events (estimate, saturation, cross-check), logged rate-limited.
void
phase_gap_events_locked(xrt_plugin_stereo_camera *c, uint32_t ev, double since_s, int64_t period)
{
	const leia_scam_follow &f = c->follow;
	const leia_scam_relock &r = f.relock;
	const int64_t now = clock_ns(CLOCK_MONOTONIC);
	if ((ev & (LEIA_SCAM_FOLLOW_EST_FOLLOW | LEIA_SCAM_FOLLOW_EST_LOST)) != 0) {
		uint32_t unlogged = 0;
		if (leia_scam_relock_log_due(&c->stamps_log, now, &unlogged)) {
			if ((ev & LEIA_SCAM_FOLLOW_EST_FOLLOW) != 0) {
				SCAM_LOG_W("leia stereo camera (android): lens phase: per-lens stamps are copies; the pairing now "
				           "FOLLOWS the capture-gap ESTIMATE (R-L %.3f ms, sigma %.3f ms, %.0f s into the session): "
				           "right eye %+d frame, residual %.3f ms (bound +-%d; %u follow(s) / %u loss(es) this "
				           "session, %u earlier line(s) not logged)",
				           (double)f.est_gap_ns / 1e6, (double)f.est_sigma_ns / 1e6, since_s, r.shift,
				           (double)(f.est_gap_ns + (int64_t)r.shift * period) / 1e6, c->phase_max_shift,
				           f.est_follows, f.est_losses, unlogged);
			} else {
				SCAM_LOG_W("leia stereo camera (android): lens phase: the capture-gap estimate turned UNKNOWN "
				           "(%.0f s into the session; too little rotation for too long, or no samples): pairing "
				           "RELEASED to the request (right eye %+d frame); %u loss(es) this session, %u earlier "
				           "line(s) not logged",
				           since_s, r.shift, f.est_losses, unlogged);
			}
		}
	}
	if ((ev & LEIA_SCAM_FOLLOW_SATURATED) != 0) {
		c->phase_saturated.store(true);
		SCAM_LOG_W("leia stereo camera (android): lens phase: the R-L gap (%.3f ms) needs more than the pairing's "
		           "bound of +-%d frame(s) (debug.dxr.leia.scam_phase_max_shift): the shift stays at %+d, residual "
		           "%.3f ms; frame motion reports the pairs as UNKNOWN until it fits (%.0f s into the session)",
		           (double)r.gap_ns / 1e6, c->phase_max_shift, r.shift,
		           (double)(r.gap_ns + (int64_t)r.shift * period) / 1e6, since_s);
	} else if ((ev & LEIA_SCAM_FOLLOW_UNSATURATED) != 0) {
		c->phase_saturated.store(false);
		SCAM_LOG_W("leia stereo camera (android): lens phase: the R-L gap (%.3f ms) fits the pairing's bound of "
		           "+-%d again (right eye %+d frame, %.0f s into the session)",
		           (double)r.gap_ns / 1e6, c->phase_max_shift, r.shift, since_s);
	}
	if ((ev & LEIA_SCAM_FOLLOW_EST_DISAGREE) != 0) {
		// Real stamps: the estimate is a cross-check only. One line per 10 s at most.
		if (now - c->gap_disagree_log_ns >= 10LL * 1000 * 1000 * 1000) {
			SCAM_LOG_W("leia stereo camera (android): capture-gap estimate DISAGREES with the per-lens stamps: "
			           "stamps R-L %.3f ms, estimate %.3f ms (sigma %.3f ms), difference %.3f ms; the stamps are "
			           "used (%u disagreement(s) this session, %u since the last line)",
			           (double)r.gap_ns / 1e6, (double)f.est_gap_ns / 1e6, (double)f.est_sigma_ns / 1e6,
			           (double)f.disagree_ns / 1e6, f.est_disagrees, c->gap_disagree_unlogged);
			c->gap_disagree_log_ns = now;
			c->gap_disagree_unlogged = 0;
		} else {
			c->gap_disagree_unlogged++;
		}
	}
}

void
phase_feed_locked(xrt_plugin_stereo_camera *c, const hal_rec &rec)
{
	const leia_scam_phase_action before = c->phase.state;
	if (before == LEIA_SCAM_PHASE_MEASURING) {
		c->phase_results++;
	} else if (!c->phase_enabled) {
		return;
	}
	const int64_t period = c->period_atomic.load(std::memory_order_relaxed);
	const bool have = rec.have_left && rec.have_right && rec.left.have_timestamp && rec.right.have_timestamp;
	const int64_t logical = rec.have_logical && rec.logical.have_timestamp ? rec.logical.timestamp : rec.ts;
	if (c->gap != nullptr && c->gap_est_cfg) {
		leia_scam_gap_report gr{};
		leia_scam_gap_engine_report(c->gap, &gr);
		leia_scam_follow_set_estimate(&c->follow, gr.state != LEIA_SCAM_GAP_UNKNOWN, gr.gap_ns, gr.sigma_ns);
	}
	if (have) {
		leia_scam_owner_feed(&c->owner, rec.ts, rec.left.timestamp, rec.right.timestamp);
		c->owner_eye.store(leia_scam_owner_get(&c->owner));
	}
	const uint32_t ev = leia_scam_follow_feed(&c->follow, &c->phase, have, logical, have ? rec.left.timestamp : 0,
	                                          have ? rec.right.timestamp : 0, period);
	const leia_scam_phase_lock &l = c->phase;
	const double since_s = (double)(clock_ns(CLOCK_MONOTONIC) - c->phase_t0) / 1e9;
	phase_gap_events_locked(c, ev, since_s, period);
	if ((ev & LEIA_SCAM_FOLLOW_DECIDED) == 0 && (ev & (LEIA_SCAM_FOLLOW_TO_COPY | LEIA_SCAM_FOLLOW_TO_REAL)) != 0) {
		// The stamps changed kind mid-session: one WARN per change (rate-limited per open).
		uint32_t unlogged = 0;
		if (leia_scam_relock_log_due(&c->stamps_log, clock_ns(CLOCK_MONOTONIC), &unlogged)) {
			if ((ev & LEIA_SCAM_FOLLOW_TO_COPY) != 0) {
				SCAM_LOG_W("leia stereo camera (android): lens phase: the per-lens result stamps turned into COPIES "
				           "of one stamp (%u identical in a row, %.0f s into the session; last measured R-L gap "
				           "%.3f ms): the gap is UNKNOWN from here; pairing RELEASED to the request (right eye %+d "
				           "-> +0 frame, not extrapolated); the tracking feed's stamps may be off by up to the gap "
				           "(%u change(s) of kind this session, %u earlier one(s) not logged)",
				           c->follow.copy_run, since_s, (double)c->follow.last_real_gap_ns / 1e6,
				           (ev & LEIA_SCAM_FOLLOW_SHIFT_CHANGED) != 0 ? c->follow.old_shift : 0,
				           c->follow.to_copy + c->follow.to_real, unlogged);
			} else {
				SCAM_LOG_W("leia stereo camera (android): lens phase: the per-lens result stamps DIFFER again (%.0f s "
				           "into the session, R-L %.3f ms): the gap is followed again from right eye %+d frame (%u "
				           "change(s) of kind this session, %u earlier one(s) not logged)",
				           since_s, (double)(rec.right.timestamp - rec.left.timestamp) / 1e6, l.shift,
				           c->follow.to_copy + c->follow.to_real, unlogged);
			}
		}
		if ((ev & LEIA_SCAM_FOLLOW_SHIFT_CHANGED) != 0 && (ev & LEIA_SCAM_FOLLOW_TO_COPY) != 0) {
			c->phase_shift.store(l.shift);
			return;
		}
	}
	if ((ev & LEIA_SCAM_FOLLOW_SHIFT_CHANGED) != 0) {
		const leia_scam_relock &r = c->follow.relock;
		const int64_t old_residual = r.gap_ns + (int64_t)c->follow.old_shift * period;
		c->phase_shift.store(r.shift);
		uint32_t unlogged = 0;
		if (leia_scam_relock_log_due(&c->relock_log, clock_ns(CLOCK_MONOTONIC), &unlogged)) {
			SCAM_LOG_W("leia stereo camera (android): lens phase RE-PAIRED: R-L gap now %.3f ms (median of %u "
			           "requests, %.0f s into the session), right eye %+d -> %+d frame, residual %.3f -> %.3f ms "
			           "(period %.3f ms; %u change(s) this session, %u earlier one(s) not logged)",
			           (double)r.gap_ns / 1e6, r.n, since_s, c->follow.old_shift, r.shift,
			           (double)old_residual / 1e6, (double)r.residual_ns / 1e6, (double)period / 1e6, r.switches,
			           unlogged);
		}
		return;
	}
	if ((ev & LEIA_SCAM_FOLLOW_DECIDED) == 0) {
		return;
	}
	const leia_scam_phase_action after = l.state;
	const double ms = (double)(clock_ns(CLOCK_MONOTONIC) - c->phase_t0) / 1e6;
	if (c->follow.kind == LEIA_SCAM_STAMPS_COPY) {
		SCAM_LOG_W("leia stereo camera (android): lens phase: the two lenses' result stamps are COPIES of one "
		           "stamp (%s; %u identical, %u real sample(s)), and the pair does not declare calibrated sensor "
		           "sync: the R-L capture gap is UNKNOWN; pairing %s; the tracking feed's stamps may be off by up "
		           "to that gap",
		           c->follow.copy_of_logical ? "= the shared image stamp" : "equal to each other, not to the image",
		           c->follow.copies, l.n,
		           c->phase_copy_pin && c->phase_relock
		               ? "PINNED to the request (right eye +0 frame) until the stamps differ again "
		                 "(debug.dxr.leia.scam_phase_copy_pin=0: identical stamps count as a gap of 0)"
		               : "on identical stamps as a gap of 0 (debug.dxr.leia.scam_phase_copy_pin=0 or "
		                 "scam_phase_relock=0)");
	} else if (c->follow.kind == LEIA_SCAM_STAMPS_SYNCED) {
		SCAM_LOG_W("leia stereo camera (android): lens phase: identical stamps on all %u samples on a pair that "
		           "declares calibrated sensor sync: the lenses start together",
		           l.n);
	}
	switch (after) {
	case LEIA_SCAM_PHASE_REOPEN:
		SCAM_LOG_W("leia stereo camera (android): lens phase: R-L gap %.3f ms over %u pairs (re-paired %+d frame -> "
		           "%.3f ms) exceeds %.2f ms; restart %u of %u (%s) to re-roll it",
		           (double)l.gap_ns / 1e6, l.n, l.shift, (double)l.residual_ns / 1e6,
		           (double)l.cfg.threshold_ns / 1e6, l.reopens, l.cfg.max_reopens,
		           c->phase_device_level ? "device" : "session");
		c->phase_reopen_due.store(true);
		break;
	case LEIA_SCAM_PHASE_UNKNOWN:
		SCAM_LOG_W("leia stereo camera (android): lens phase: the HAL publishes no per-lens stamps; pairs as "
		           "delivered, no lock (%.0f ms)",
		           ms);
		break;
	default:
		SCAM_LOG_W("leia stereo camera (android): lens phase %s: R-L gap %.3f ms, right eye %+d frame -> accepted "
		           "%.3f ms after %u restart(s) (threshold %.2f ms, best seen %.3f ms, %.0f ms this session); %s",
		           after == LEIA_SCAM_PHASE_LOCKED ? "LOCKED" : "ACCEPTED over the threshold",
		           (double)l.gap_ns / 1e6, l.shift, (double)l.residual_ns / 1e6, l.reopens,
		           (double)l.cfg.threshold_ns / 1e6, (double)l.best_abs_ns / 1e6, ms,
		           leia_scam_follow_active(&c->follow, &l)
		               ? "the shift now FOLLOWS the gap (nearest frame, hysteresis)"
		               : (!c->phase_relock ? "decided once (debug.dxr.leia.scam_phase_relock=0)"
		                                   : "not followed"));
		break;
	}
	c->phase_shift.store(after == LEIA_SCAM_PHASE_REOPEN ? 0 : l.shift);
	if (after != LEIA_SCAM_PHASE_REOPEN) {
		c->phase_hold.store(false);
		c->phase_settling.store(false);
	}
}

void
store_result_locked(xrt_plugin_stereo_camera *c, const hal_rec &rec);

//! What the fed frames are stamped with, for the log.
const char *
track_stamp_source_str(const xrt_plugin_stereo_camera *c)
{
	return c->trk_stamp_phys ? "the lens's PHYSICAL capture-result SENSOR_TIMESTAMP"
	                         : "the IMAGE stamp (debug.dxr.leia.scam_track_stamp)";
}

/*!
 * HAL thread, one stream result of the tracking lens: image stamp @p ts (the
 * logical result's) against the lens's own @p pts (0 = the HAL gave none).
 * Keeps the session's last offset for the estimate (resolve_track_stamp), its
 * statistics, the one WARN per session, and a line when the offset has moved
 * by more than kTrackOffMoveNs (at most every 10 s).
 */
void
track_offset(xrt_plugin_stereo_camera *c, int64_t ts, int64_t pts)
{
	std::lock_guard<std::mutex> lk(c->trk_mu);
	c->trk_sess_results++;
	if (pts == 0) {
		c->trk_sess_nostamp++;
	} else {
		const int64_t off = ts - pts;
		c->trk_off_ns.store(off);
		c->trk_off_have.store(true);
		leia_tsp_push(&c->trk_drift, clock_ns(CLOCK_MONOTONIC), off);
		leia_scam_skew_push(&c->trk_off, off);
		if (!c->trk_sess_logged) {
			leia_scam_skew_push(&c->trk_off_sess, off);
		}
		if (c->trk_off_prev_have) {
			leia_scam_skew_push(&c->trk_off_step, off - c->trk_off_prev);
		}
		c->trk_off_prev = off;
		c->trk_off_prev_have = true;
		if (!c->trk_off_logged_have) {
			c->trk_off_logged = off;
			c->trk_off_logged_have = true;
		} else if (std::llabs(off - c->trk_off_logged) > kTrackOffMoveNs) {
			c->trk_off_moves++;
			const int64_t now = clock_ns(CLOCK_MONOTONIC);
			if (now - c->trk_off_log_ns >= 10000 * kNsPerMs) {
				SCAM_LOG_W("leia stereo camera (android): tracking stamp: lens %s image - physical stamp moved %.3f -> "
				           "%.3f ms (%u move(s) over 0.5 ms since the last such line; %d fps)",
				           c->trk_lens, (double)c->trk_off_logged / 1e6, (double)off / 1e6, c->trk_off_moves,
				           c->sess_fps);
				c->trk_off_log_ns = now;
				c->trk_off_moves = 0;
			}
			c->trk_off_logged = off;
		}
	}
	if (!c->trk_sess_logged && c->trk_sess_results >= 60) {
		c->trk_sess_logged = true;
		int64_t lo = 0, med = 0, hi = 0;
		const std::string lag = skew_str(c->trk_lag);
		if (leia_scam_skew_summary(&c->trk_off_sess, &lo, &med, &hi)) {
			SCAM_LOG_W("leia stereo camera (android): TRACKING STAMP this session (%d fps, lens %s): fed frames carry "
			           "%s; image - physical stamp %.3f ms (min %.3f, max %.3f over the first %u results; %u without a "
			           "lens stamp); the result comes %s after its image (min/med/max); %s",
			           c->sess_fps, c->trk_lens, track_stamp_source_str(c), (double)med / 1e6, (double)lo / 1e6,
			           (double)hi / 1e6, c->trk_sess_results, c->trk_sess_nostamp, lag.c_str(),
			           !c->trk_stamp_phys          ? "no frame is held"
			           : c->trk_estimate.load()   ? "frames are held only while the offset moves: else stamp = image stamp - "
			                                        "the last known offset"
			                                      : "a frame is held for its result");
		} else {
			SCAM_LOG_W("leia stereo camera (android): TRACKING STAMP this session (%d fps, lens %s): the HAL gave no "
			           "physical stamp for the lens in %u results: fed frames carry the IMAGE stamp",
			           c->sess_fps, c->trk_lens, c->trk_sess_results);
		}
	}
}

//! Camera thread, a session is being built: forget the last session's offset, lag and counters.
void
track_stamp_session_reset(xrt_plugin_stereo_camera *c)
{
	{
		std::lock_guard<std::mutex> lk(c->res_mu);
		for (auto &e : c->trk_est) {
			e.img_ts = e.fed = 0;
		}
	}
	std::lock_guard<std::mutex> lk(c->trk_mu);
	c->trk_off_have.store(false);
	c->trk_estimate.store(!c->trk_wait_auto && c->trk_wait_ns <= 0);
	for (auto &e : c->trk_imgs) {
		e.ts = 0;
	}
	leia_tsp_reset(&c->trk_drift);
	leia_scam_skew_reset(&c->trk_lag);
	leia_scam_skew_reset(&c->trk_lag_dec);
	leia_scam_skew_reset(&c->trk_off);
	leia_scam_skew_reset(&c->trk_off_step);
	leia_scam_skew_reset(&c->trk_off_sess);
	c->trk_lag_dec_n = 0;
	c->trk_off_prev_have = c->trk_off_logged_have = false;
	c->trk_off_moves = 0;
	c->trk_sess_results = c->trk_sess_nostamp = c->trk_sess_dropped = 0;
	c->trk_sess_logged = false;
}

/*!
 * HAL thread, separate sessions: the leading lens's result @p m. What it
 * exposed with goes to the following lens's request (wait_frame applies it,
 * sep_ae_apply) when it moved by enough (leia_scam_sep_ae_changed).
 */
void
sep_ae_observe(xrt_plugin_stereo_camera *c, const ACameraMetadata *m)
{
	leia_scam_sep_ae a{};
	ACameraMetadata_const_entry e{};
	if (ACameraMetadata_getConstEntry(m, ACAMERA_SENSOR_EXPOSURE_TIME, &e) == ACAMERA_OK && e.count > 0) {
		a.have_exposure = true;
		a.exposure_ns = e.data.i64[0];
	}
	if (ACameraMetadata_getConstEntry(m, ACAMERA_SENSOR_SENSITIVITY, &e) == ACAMERA_OK && e.count > 0) {
		a.have_iso = true;
		a.iso = e.data.i32[0];
	}
	if (ACameraMetadata_getConstEntry(m, ACAMERA_COLOR_CORRECTION_GAINS, &e) == ACAMERA_OK && e.count >= 4) {
		a.have_gains = true;
		memcpy(a.gains, e.data.f, sizeof(a.gains));
	}
	if (ACameraMetadata_getConstEntry(m, ACAMERA_COLOR_CORRECTION_TRANSFORM, &e) == ACAMERA_OK && e.count >= 9) {
		a.have_xform = true;
		for (int i = 0; i < 9; i++) {
			a.xform[2 * i] = e.data.r[i].numerator;
			a.xform[2 * i + 1] = e.data.r[i].denominator;
		}
	}
	std::lock_guard<std::mutex> lk(c->res_mu);
	c->sep_ae_now = a;
	if (leia_scam_sep_ae_changed(&c->sep_ae_applied, &a)) {
		c->sep_ae_due.store(true);
	}
}

void
capture_completed(xrt_plugin_stereo_camera *c,
                  bool from_still,
                  const ACameraMetadata *result,
                  size_t n,
                  const char **ids,
                  const ACameraMetadata **phys,
                  int lens = -1)
{
	hal_rec rec;
	rec.from_still = from_still;
	rec.lens = (int8_t)lens;
	rec.arrive_boot = clock_ns(CLOCK_BOOTTIME);
	int64_t ts = 0;
	// The tracking lens's part of a stream result: its own stamp, and the
	// recorder's X row, written once the stamp the frame was fed with is known.
	bool trk_seen = false, x_row = false;
	int64_t trk_pts = 0;
	struct
	{
		int64_t exposure_ns, frame_ns, skew_ns;
		int32_t iso, crop[4], ae, flo, fhi;
	} x = {};
	// Each lens's sensor timing in this result (left, right), for the mode log below.
	struct sens_now
	{
		bool have{false}, log{false};
		int32_t crop[4]{-1, -1, -1, -1}, pixel_mode{-1};
		int64_t frame_ns{0}, skew_ns{0}, exposure_ns{0};
	} sens[2];
	if (result != nullptr) {
		rec.have_logical = true;
		read_hal_result(result, &rec.logical, &ts);
		if (!from_still && !c->desc.front && c->still_wb_stream) {
			ACameraMetadata_const_entry g{}, x{}, st{};
			// Only a converged (or locked) AWB is worth carrying.
			const bool settled = ACameraMetadata_getConstEntry(result, ACAMERA_CONTROL_AWB_STATE, &st) != ACAMERA_OK ||
			                     st.count == 0 || st.data.u8[0] == ACAMERA_CONTROL_AWB_STATE_CONVERGED ||
			                     st.data.u8[0] == ACAMERA_CONTROL_AWB_STATE_LOCKED;
			if (settled && ACameraMetadata_getConstEntry(result, ACAMERA_COLOR_CORRECTION_GAINS, &g) == ACAMERA_OK &&
			    g.count >= 4 &&
			    ACameraMetadata_getConstEntry(result, ACAMERA_COLOR_CORRECTION_TRANSFORM, &x) == ACAMERA_OK &&
			    x.count >= 9) {
				std::lock_guard<std::mutex> lk(c->res_mu);
				memcpy(c->wb_gains, g.data.f, sizeof(c->wb_gains));
				memcpy(c->wb_xform, x.data.r, sizeof(c->wb_xform));
				c->wb_have = true;
			}
		}
	}
	const bool logical_ts = ts != 0; // else ts falls back to a lens's own stamp below
	for (size_t i = 0; i < n && ids != nullptr && phys != nullptr; i++) {
		if (ids[i] == nullptr || phys[i] == nullptr) {
			continue;
		}
		const bool is_left = strcmp(ids[i], c->left_id) == 0;
		const bool is_right = !is_left && (strcmp(ids[i], c->desc.main_id) == 0 || strcmp(ids[i], c->desc.sub_id) == 0);
		if (!is_left && !is_right) {
			continue;
		}
		int64_t pts = 0;
		read_hal_result(phys[i], is_left ? &rec.left : &rec.right, &pts);
		(is_left ? rec.have_left : rec.have_right) = true;
		{
			sens_now &sn = sens[is_left ? 0 : 1];
			ACameraMetadata_const_entry v{};
			sn.have = true;
			sn.exposure_ns = (is_left ? rec.left : rec.right).exposure_ns;
			if (ACameraMetadata_getConstEntry(phys[i], ACAMERA_SCALER_CROP_REGION, &v) == ACAMERA_OK && v.count >= 4) {
				memcpy(sn.crop, v.data.i32, sizeof(sn.crop));
			}
			if (ACameraMetadata_getConstEntry(phys[i], ACAMERA_SENSOR_FRAME_DURATION, &v) == ACAMERA_OK && v.count > 0) {
				sn.frame_ns = v.data.i64[0];
			}
			if (ACameraMetadata_getConstEntry(phys[i], ACAMERA_SENSOR_ROLLING_SHUTTER_SKEW, &v) == ACAMERA_OK &&
			    v.count > 0) {
				sn.skew_ns = v.data.i64[0];
				(from_still ? c->still_readout_ns : c->stream_readout_ns).store(sn.skew_ns, std::memory_order_relaxed);
			}
			if (ACameraMetadata_getConstEntry(phys[i], ACAMERA_SENSOR_PIXEL_MODE, &v) == ACAMERA_OK && v.count > 0) {
				sn.pixel_mode = v.data.i32[0];
			}
		}
		if (!from_still && c->track && strcmp(ids[i], c->trk_lens) == 0) {
			// The tracking lens's exposure and readout time (stamp_for_tracker).
			const leia_scam_hal_result &hr = is_left ? rec.left : rec.right;
			if (hr.have_exposure && hr.exposure_ns > 0) {
				c->trk_exposure_ns.store(hr.exposure_ns, std::memory_order_relaxed);
			}
			ACameraMetadata_const_entry e{};
			if (ACameraMetadata_getConstEntry(phys[i], ACAMERA_SENSOR_ROLLING_SHUTTER_SKEW, &e) == ACAMERA_OK &&
			    e.count > 0 && e.data.i64[0] > 0) {
				c->trk_rs_skew_ns.store(e.data.i64[0], std::memory_order_relaxed);
			}
			trk_seen = true;
			trk_pts = pts;
			{
				// The mirror rig's X row: this frame's capture result (written below).
				bool recording;
				{
					std::lock_guard<std::mutex> rl(c->rec_mu);
					recording = c->rec != nullptr;
				}
				if (recording) {
					auto i64 = [&](uint32_t tag) -> int64_t {
						ACameraMetadata_const_entry v{};
						return ACameraMetadata_getConstEntry(phys[i], tag, &v) == ACAMERA_OK && v.count > 0
						           ? v.data.i64[0]
						           : -1;
					};
					ACameraMetadata_const_entry v{};
					x_row = true;
					x.exposure_ns = hr.have_exposure ? hr.exposure_ns : -1;
					x.frame_ns = i64(ACAMERA_SENSOR_FRAME_DURATION);
					x.skew_ns = i64(ACAMERA_SENSOR_ROLLING_SHUTTER_SKEW);
					x.iso = hr.have_iso ? hr.iso : -1;
					x.crop[0] = x.crop[1] = x.crop[2] = x.crop[3] = x.ae = x.flo = x.fhi = -1;
					if (ACameraMetadata_getConstEntry(phys[i], ACAMERA_SCALER_CROP_REGION, &v) == ACAMERA_OK &&
					    v.count >= 4) {
						memcpy(x.crop, v.data.i32, sizeof(x.crop));
					}
					if (ACameraMetadata_getConstEntry(phys[i], ACAMERA_CONTROL_AE_STATE, &v) == ACAMERA_OK && v.count > 0) {
						x.ae = v.data.u8[0];
					}
					if (ACameraMetadata_getConstEntry(phys[i], ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, &v) == ACAMERA_OK &&
					    v.count >= 2) {
						x.flo = v.data.i32[0];
						x.fhi = v.data.i32[1];
					}
				}
			}
			// Once per session, and again when it moves: the field the tracking
			// lens's stream covers (its crop region on the active array) and the
			// sensor timing of its mode. The tracker's intrinsics assume the whole
			// array (pick_tracking_lens): a mode that crops would need them mapped.
			int32_t crop[4] = {-1, -1, -1, -1};
			if (ACameraMetadata_getConstEntry(phys[i], ACAMERA_SCALER_CROP_REGION, &e) == ACAMERA_OK && e.count >= 4) {
				for (int k = 0; k < 4; k++) {
					crop[k] = e.data.i32[k];
				}
			}
			if (memcmp(crop, c->trk_crop, sizeof(crop)) != 0) {
				memcpy(c->trk_crop, crop, sizeof(crop));
				int64_t frame_ns = 0;
				int32_t pixel_mode = -1;
				if (ACameraMetadata_getConstEntry(phys[i], ACAMERA_SENSOR_FRAME_DURATION, &e) == ACAMERA_OK &&
				    e.count > 0) {
					frame_ns = e.data.i64[0];
				}
				if (ACameraMetadata_getConstEntry(phys[i], ACAMERA_SENSOR_PIXEL_MODE, &e) == ACAMERA_OK && e.count > 0) {
					pixel_mode = e.data.i32[0];
				}
				SCAM_LOG_W("leia stereo camera (android): tracking lens %s capture result: SCALER_CROP_REGION %d,%d "
				           "%dx%d of the %ux%u array (%s), frame duration %.2f ms, exposure %.2f ms, rolling-shutter "
				           "skew %.2f ms, SENSOR_PIXEL_MODE %d, stream %ux%u at %d fps",
				           c->trk_lens, crop[0], crop[1], crop[2], crop[3], c->desc.array_w, c->desc.array_h,
				           crop[2] == (int32_t)c->desc.array_w && crop[3] == (int32_t)c->desc.array_h
				               ? "the whole array"
				               : crop[2] < 0 ? "not reported" : "A CROP: the tracker's intrinsics assume the whole array",
				           (double)frame_ns / 1e6, (double)hr.exposure_ns / 1e6,
				           (double)c->trk_rs_skew_ns.load() / 1e6, pixel_mode, c->sess_cap_w, c->sess_cap_h,
				           c->sess_fps);
			}
		}
		if (ts == 0) {
			ts = pts;
		}
	}
	if (ts == 0) {
		return;
	}
	rec.ts = ts;
	if (trk_seen && logical_ts && lens < 0) {
		track_offset(c, ts, trk_pts);
	}
	if (lens >= 0 && !from_still && c->sep_follow_ok && lens == c->trk_eye.load(std::memory_order_relaxed) &&
	    n > 0 && phys != nullptr && phys[0] != nullptr) {
		sep_ae_observe(c, phys[0]);
	}
	int64_t x_key = c->trk_stamp_phys && trk_pts != 0 ? trk_pts : ts;
	{
		std::lock_guard<std::mutex> lk(c->res_mu);
		store_result_locked(c, rec);
		for (int k = 0; k < 2; k++) {
			// A lens's readout time or crop moved: its sensor mode changed.
			auto &seen = c->sens_seen[from_still ? 1 : 0][k];
			sens_now &sn = sens[k];
			const int64_t dskew = sn.skew_ns - seen.skew_ns;
			if (sn.have && (!seen.have || memcmp(seen.crop, sn.crop, sizeof(sn.crop)) != 0 || dskew > 500000 ||
			                dskew < -500000)) {
				seen.have = true;
				memcpy(seen.crop, sn.crop, sizeof(sn.crop));
				seen.frame_ns = sn.frame_ns;
				seen.skew_ns = sn.skew_ns;
				sn.log = true;
			}
		}
		// A frame that went in before this result carries an estimated stamp:
		// its X row carries the same one, so the recorder's rows still join.
		for (const auto &e : c->trk_est) {
			if (trk_seen && c->trk_stamp_phys && e.fed != 0 && e.img_ts == ts) {
				x_key = e.fed;
			}
		}
	}
	if (!from_still) {
		c->res_cv.notify_all();
	} else {
		if (rec.have_left && rec.have_right && rec.left.have_timestamp && rec.right.have_timestamp) {
			c->still_gap_ns.store(rec.right.timestamp - rec.left.timestamp, std::memory_order_relaxed);
		}
		{
			std::lock_guard<std::mutex> lk(c->res_mu);
			c->still_rec = rec;
		}
		c->res_cv.notify_all();
	}
	for (int k = 0; k < 2; k++) {
		const sens_now &sn = sens[k];
		if (sn.log) {
			SCAM_LOG_W("leia stereo camera (android): %s pair, %s lens, %s result: sensor readout (rolling-shutter "
			           "skew) %.2f ms, frame duration %.2f ms, exposure %.2f ms, SCALER_CROP_REGION %d,%d %dx%d of "
			           "the %ux%u array, SENSOR_PIXEL_MODE %d; session %ux%u per lens at %d fps",
			           c->desc.front ? "front" : "rear", k == 0 ? "left" : "right", from_still ? "STILL" : "stream",
			           (double)sn.skew_ns / 1e6, (double)sn.frame_ns / 1e6, (double)sn.exposure_ns / 1e6, sn.crop[0],
			           sn.crop[1], sn.crop[2], sn.crop[3], c->desc.array_w, c->desc.array_h, sn.pixel_mode,
			           c->sess_cap_w, c->sess_cap_h, c->sess_fps);
		}
	}
	if (trk_seen) {
		track_result_lag(c, ts, rec.arrive_boot);
	}
	if (x_row) {
		// Keyed by the stamp the frame was FED with (the rows join on it): the
		// lens's own physical stamp, or the image's (= the logical result's)
		// with debug.dxr.leia.scam_track_stamp=image. The frame_number column
		// carries image stamp - physical stamp in ns either way.
		std::lock_guard<std::mutex> rl(c->rec_mu);
		if (c->rec != nullptr) {
			leia_scam_rec_result(c->rec, x_key, rec.arrive_boot, logical_ts && trk_pts != 0 ? ts - trk_pts : -1, x.exposure_ns,
			                     x.frame_ns, x.skew_ns, x.iso, x.crop, x.ae, x.flo, x.fhi);
		}
	}
}

/*!
 * Under res_mu, HAL thread: one stream request's image stamp into the cadence
 * check (leia_scam_cadence_*). The first jump of the stamp clock in a session
 * gets one WARN; every one is counted in the 10 s pairing line. Log only.
 */
void
cadence_feed_locked(xrt_plugin_stereo_camera *c, const hal_rec &rec)
{
	if (rec.ts == 0) {
		return;
	}
	const int64_t period = c->period_atomic.load(std::memory_order_relaxed);
	int64_t off = 0;
	const leia_scam_cadence_event ev = leia_scam_cadence_feed(&c->cadence, rec.ts, period, &off);
	if (ev != LEIA_SCAM_CADENCE_NONE) {
		// The shared stamp may sit on the other lens's clock from here: whose
		// start it is stays unknown until a request shows it again.
		leia_scam_owner_clock_event(&c->owner);
		c->owner_eye.store(leia_scam_owner_get(&c->owner));
	}
	if (ev == LEIA_SCAM_CADENCE_NONE || c->cadence.steps + c->cadence.paired != 1) {
		return;
	}
	const leia_scam_cadence &cd = c->cadence;
	char iv[64];
	if (ev == LEIA_SCAM_CADENCE_STEP) {
		snprintf(iv, sizeof(iv), "interval %.3f ms", (double)cd.last_intervals_ns[0] / 1e6);
	} else {
		snprintf(iv, sizeof(iv), "intervals %.3f / %.3f ms", (double)cd.last_intervals_ns[0] / 1e6,
		         (double)cd.last_intervals_ns[1] / 1e6);
	}
	SCAM_LOG_W("leia stereo camera (android): image stamps: the stamp clock %s by %.3f ms (%s at a period of %.3f "
	           "ms, %.0f s into the session; per-lens stamps %s): the shared stamp was taken from another clock. "
	           "Pairing unchanged; later ones are counted in the 10 s pairing line",
	           ev == LEIA_SCAM_CADENCE_STEP ? "STEPPED" : "jumped and came back", (double)off / 1e6, iv,
	           (double)period / 1e6, (double)(clock_ns(CLOCK_MONOTONIC) - c->phase_t0) / 1e9,
	           leia_scam_stamp_kind_str(c->follow.kind));
}

//! Under res_mu: @p rec into the lens-phase lock, the statistics and the ring.
void
store_result_locked(xrt_plugin_stereo_camera *c, const hal_rec &rec)
{
	const bool from_still = rec.from_still;
	if (!from_still && rec.lens < 0) {
		// A separate session's result is one lens's: no lens phase, no shared stamp.
		phase_feed_locked(c, rec);
		cadence_feed_locked(c, rec);
	}
	if (!from_still && rec.have_left && rec.have_right && rec.left.have_timestamp && rec.right.have_timestamp) {
		leia_scam_eye_times_observe(&c->eye_times, rec.left.timestamp, rec.right.timestamp);
		leia_scam_skew_push(&c->phys_dt, rec.right.timestamp - rec.left.timestamp);
		if (c->still_watch) {
			leia_scam_skew_push(&c->post_phys_dt, rec.right.timestamp - rec.left.timestamp);
		}
	}
	c->res_ring[c->res_next] = rec;
	c->res_next = (c->res_next + 1) % kResultRing;
}

//! Stream requests' results.
void
on_capture_completed(void *ctx,
                     ACameraCaptureSession *,
                     ACaptureRequest *,
                     const ACameraMetadata *result,
                     size_t n,
                     const char **ids,
                     const ACameraMetadata **phys)
{
	capture_completed((xrt_plugin_stereo_camera *)ctx, false, result, n, ids, phys);
}

//! The still request's results (its own callbacks: a ZSL still can carry the
//! stamp of a stream frame, and must never stand in for that frame's result).
void
on_still_capture_completed(void *ctx,
                           ACameraCaptureSession *,
                           ACaptureRequest *,
                           const ACameraMetadata *result,
                           size_t n,
                           const char **ids,
                           const ACameraMetadata **phys)
{
	capture_completed((xrt_plugin_stereo_camera *)ctx, true, result, n, ids, phys);
}

void
on_capture_failed(void *, ACameraCaptureSession *, ACaptureRequest *, ALogicalCameraCaptureFailure *)
{}

//! Separate sessions: one lens's own session reported its result (the left lens's stands for the logical one).
void
sep_capture_completed(xrt_plugin_stereo_camera *c, int eye, const ACameraMetadata *result)
{
	if (result == nullptr) {
		return;
	}
	const char *id = eye == 0 ? c->left_id : c->sep_right_id;
	const ACameraMetadata *phys[1] = {result};
	capture_completed(c, false, eye == 0 ? result : nullptr, 1, &id, phys, eye);
}

void
on_sep_completed_l(void *ctx, ACameraCaptureSession *, ACaptureRequest *, const ACameraMetadata *result)
{
	sep_capture_completed((xrt_plugin_stereo_camera *)ctx, 0, result);
}

void
on_sep_completed_r(void *ctx, ACameraCaptureSession *, ACaptureRequest *, const ACameraMetadata *result)
{
	sep_capture_completed((xrt_plugin_stereo_camera *)ctx, 1, result);
}
#endif

//! The result of the pair at @p ts: a still's own result when @p still, else a
//! stream request's; of eye @p lens's own session on the separate route (-1 = any).
[[maybe_unused]] bool
lookup_result(xrt_plugin_stereo_camera *c, int64_t ts, hal_rec *out, bool still, int lens)
{
	std::lock_guard<std::mutex> lk(c->res_mu);
	for (const hal_rec &r : c->res_ring) {
		if (r.ts != 0 && r.from_still == still && rec_of_lens(r, lens) && std::llabs(r.ts - ts) <= kPairToleranceNs) {
			*out = r;
			return true;
		}
	}
	return false;
}

//! The source holds the lens itself (MANUAL / LOCKED in force).
[[maybe_unused]] bool
holding_focus(const xrt_plugin_stereo_camera *c)
{
	return (c->ctl.valid_controls & c->desc.ctl_caps.supported_controls & LEIA_SCAM_CTL_FOCUS_MODE) != 0 &&
	       (c->ctl.focus_mode == LEIA_SCAM_FOCUS_MANUAL || c->ctl.focus_mode == LEIA_SCAM_FOCUS_LOCKED);
}

/*!
 * The capture state of the pair at @p ts_boot (only what the HAL reported).
 * Per-eye times come from the two physical results, and only once they have
 * proved independent (stage 0: this HAL stamps both lenses with one
 * synthesized time, so they never do there).
 */
[[maybe_unused]] void
capture_state_of(xrt_plugin_stereo_camera *c,
                 int64_t ts_boot,
                 const int64_t *img_ts,
                 bool still,
                 leia_scam_capture_state *out,
                 bool unlocked = false)
{
	// Each eye from the result of ITS OWN request: with a lens-phase shift the
	// right eye's image is of another request than the left's (its image stamp
	// is that request's); the logical fields (focus) follow the left eye.
	hal_rec rl, rr;
	// Separate sessions: each eye's result is its own lens session's, looked up
	// by its own image stamp (= that result's), whatever the other eye's is.
	const bool sep = !still && c->sep_active.load();
	const bool have_l = lookup_result(c, img_ts != nullptr ? img_ts[0] : ts_boot, &rl, still, sep ? 0 : -1);
	const bool have_r = sep && img_ts != nullptr ? lookup_result(c, img_ts[1], &rr, still, 1)
	                    : img_ts != nullptr && img_ts[1] != img_ts[0] ? lookup_result(c, img_ts[1], &rr, still)
	                                                                  : (rr = rl, have_l);
	bool indep;
	{
		std::lock_guard<std::mutex> lk(c->res_mu);
		// Separate sessions: two sensors, two clocks' worth of starts, each stamped by its own camera.
		indep = sep || leia_scam_eye_times_independent(&c->eye_times);
		// Diagnostics: each lens's IMAGE stamp against its own PHYSICAL result
		// stamp. Equal image stamps beside different physical ones = the HAL
		// synthesizes the image stamps, and pairing by them cannot see a slip.
		if (img_ts != nullptr && !still) {
			if (have_l && rl.have_left && rl.left.have_timestamp) {
				leia_scam_skew_push(&c->img_vs_phys[0], img_ts[0] - rl.left.timestamp);
			}
			if (have_r && rr.have_right && rr.right.have_timestamp) {
				leia_scam_skew_push(&c->img_vs_phys[1], img_ts[1] - rr.right.timestamp);
			}
		}
	}
	if (still && have_l && rl.have_left && rl.have_right && rl.left.have_timestamp && rl.right.have_timestamp &&
	    rl.left.timestamp != rl.right.timestamp) {
		indep = true; // a still's own two stamps differ: its eye times are real, report them
	}
	if (indep && !sep && !still && img_ts != nullptr && img_ts[1] != img_ts[0]) {
		// A re-paired pair (lens-phase shift): the right eye is of another
		// request than the left. This HAL stamps both lenses of SOME requests
		// with one shared time; from such a request the right lens's own time
		// is not known, and the shared one is a whole frame off for this pair
		// (it read as a 16.664 ms eye gap on a pair locked to 0.058 ms). Per-eye
		// times only when both requests stamped their two lenses apart.
		const auto own = [](bool have, const hal_rec &r) {
			return have && r.have_left && r.have_right && r.left.have_timestamp && r.right.have_timestamp &&
			       r.left.timestamp != r.right.timestamp;
		};
		if (!own(have_l, rl) || !own(have_r, rr)) {
			indep = false;
		}
	}
	if (unlocked && have_l && have_r && rl.have_left && rr.have_right && rl.left.have_timestamp &&
	    rr.right.have_timestamp && rl.left.timestamp != rr.right.timestamp) {
		// A pair published before the lens-phase lock decided (early preview):
		// its two stamps differ, so they are two measured times, and they are
		// the only way a consumer can tell this pair is not in phase. The
		// tracker's verdict (60 frames) comes after the lock's (12).
		indep = true;
	}
	leia_scam_capture_state_from_hal(have_l && rl.have_left ? &rl.left : nullptr,
	                                 have_r && rr.have_right ? &rr.right : nullptr,
	                                 have_l && rl.have_logical ? &rl.logical : nullptr, c->desc.fixed_focus,
	                                 c->desc.hal_af, holding_focus(c), indep, boot_minus_mono_ns(), out);
}

/*
 *
 * Requests and controls (spec v8 §5.6).
 *
 */

void
read_defaults(const ACaptureRequest *req, req_defaults *d)
{
	*d = req_defaults{};
	ACameraMetadata_const_entry e{};
	if (ACaptureRequest_getConstEntry(req, ACAMERA_CONTROL_AF_MODE, &e) == ACAMERA_OK && e.count > 0) {
		d->have_af_mode = true;
		d->af_mode = e.data.u8[0];
	}
	if (ACaptureRequest_getConstEntry(req, ACAMERA_CONTROL_AE_EXPOSURE_COMPENSATION, &e) == ACAMERA_OK && e.count > 0) {
		d->have_ae_comp = true;
		d->ae_comp = e.data.i32[0];
	}
	if (ACaptureRequest_getConstEntry(req, ACAMERA_LENS_FOCUS_DISTANCE, &e) == ACAMERA_OK && e.count > 0) {
		d->have_focus_distance = true;
		d->focus_distance = e.data.f[0];
	}
	if (ACaptureRequest_getConstEntry(req, ACAMERA_CONTROL_AF_REGIONS, &e) == ACAMERA_OK && e.count > 0) {
		d->af_regions.assign(e.data.i32, e.data.i32 + e.count);
	}
	if (ACaptureRequest_getConstEntry(req, ACAMERA_CONTROL_AE_REGIONS, &e) == ACAMERA_OK && e.count > 0) {
		d->ae_regions.assign(e.data.i32, e.data.i32 + e.count);
	}
}

//! Under cam_mu: the metering rectangle of c->ctl's point, in the running mode's frame.
[[maybe_unused]] void
update_region_locked(xrt_plugin_stereo_camera *c)
{
	c->region_ok = false;
	if ((c->ctl.valid_controls & LEIA_SCAM_CTL_METERING_POINT) == 0) {
		return;
	}
	const leia_scam_eye_geom g{c->cap_w, c->cap_h, c->crop_w, c->crop_h, c->rot};
	double nx = 0.0, ny = 0.0;
	if (leia_scam_metering_to_array(c->ctl.metering_x, c->ctl.metering_y, c->desc.array_w, c->desc.array_h, &g, &nx,
	                                &ny)) {
		leia_scam_metering_region(nx, ny, c->desc.log_aw, c->desc.log_ah, kMeteringFrac, c->region);
		c->region_ok = true;
	}
}

//! Write @p p into @p req (a default = @p d's value back, or the tag removed).
[[maybe_unused]] void
write_plan(ACaptureRequest *req, const req_defaults &d, const leia_scam_request_plan &p)
{
	auto put_u8 = [req](uint32_t tag, bool have, uint8_t v) {
		ACaptureRequest_setEntry_u8(req, tag, have ? 1 : 0, have ? &v : nullptr);
	};
	auto put_regions = [req](uint32_t tag, const int32_t *v, uint32_t n) {
		ACaptureRequest_setEntry_i32(req, tag, n, n > 0 ? v : nullptr);
	};
	if (p.af_mode_default) {
		put_u8(ACAMERA_CONTROL_AF_MODE, d.have_af_mode, d.af_mode);
	} else {
		put_u8(ACAMERA_CONTROL_AF_MODE, true, p.af_mode);
	}
	if (p.set_focus_distance) {
		ACaptureRequest_setEntry_float(req, ACAMERA_LENS_FOCUS_DISTANCE, 1, &p.focus_distance);
	} else {
		ACaptureRequest_setEntry_float(req, ACAMERA_LENS_FOCUS_DISTANCE, d.have_focus_distance ? 1 : 0,
		                               d.have_focus_distance ? &d.focus_distance : nullptr);
	}
	if (!p.regions_default && p.set_af_regions) {
		put_regions(ACAMERA_CONTROL_AF_REGIONS, p.region, 5);
	} else {
		put_regions(ACAMERA_CONTROL_AF_REGIONS, d.af_regions.data(), (uint32_t)d.af_regions.size());
	}
	if (!p.regions_default && p.set_ae_regions) {
		put_regions(ACAMERA_CONTROL_AE_REGIONS, p.region, 5);
	} else {
		put_regions(ACAMERA_CONTROL_AE_REGIONS, d.ae_regions.data(), (uint32_t)d.ae_regions.size());
	}
	if (p.ae_comp_default) {
		ACaptureRequest_setEntry_i32(req, ACAMERA_CONTROL_AE_EXPOSURE_COMPENSATION, d.have_ae_comp ? 1 : 0,
		                             d.have_ae_comp ? &d.ae_comp : nullptr);
	} else {
		ACaptureRequest_setEntry_i32(req, ACAMERA_CONTROL_AE_EXPOSURE_COMPENSATION, 1, &p.ae_comp_index);
	}
	const uint8_t idle = ACAMERA_CONTROL_AF_TRIGGER_IDLE;
	ACaptureRequest_setEntry_u8(req, ACAMERA_CONTROL_AF_TRIGGER, 1, &idle);
}

/*!
 * Under cam_mu: write the plan for c->ctl into the stream request (and the
 * still request, so a still carries the same focus and exposure). Without
 * HAL AF (the default for a pair), a lens that focuses always runs AF OFF at
 * one logical distance: the asked one, the current one (LOCKED), or
 * desc.default_focus_d when no focus control is set. Returns whether one AF
 * trigger is due (HAL AF only: AUTO_ONCE whose trigger moved, or after a
 * re-open with @p force_trigger).
 *
 * Built against pre-v8 runtime headers nothing is written: the request stays
 * the template, exactly as before v8.
 */
bool
apply_controls_to_request_locked(xrt_plugin_stereo_camera *c, bool force_trigger)
{
#ifdef LEIA_SCAM_V8
	if (c->req == nullptr) {
		return false;
	}
	const leia_scam_hal_caps hal = hal_caps_of(c->desc);
	leia_scam_focus_policy fp{};
	fp.hal_af = c->desc.hal_af;
	fp.default_d = c->desc.default_focus_d;
	fp.current_d = c->cmd_focus_d;
	leia_scam_request_plan p;
	leia_scam_plan_controls(&c->ctl, &c->desc.ctl_caps, &hal, &fp, c->region_ok, c->region, &c->trigger_seen, &p);
	if (p.set_focus_distance) {
		c->cmd_focus_d = p.focus_distance;
	}
	write_plan(c->req, c->tmpl, p);
	if (c->req_r != nullptr) {
		write_plan(c->req_r, c->tmpl, p); // separate sessions: the right lens's own request
	}
	if (c->still_req != nullptr) {
		leia_scam_request_plan ps = p;
		ps.af_trigger_start = false;
		write_plan(c->still_req, c->still_tmpl, ps);
	}
	const bool once = !p.af_mode_default && p.af_mode == LEIA_SCAM_AF_AUTO &&
	                  c->ctl.focus_mode == LEIA_SCAM_FOCUS_AUTO_ONCE;
	return p.af_trigger_start || (force_trigger && once);
#else
	(void)c;
	(void)force_trigger;
	return false;
#endif
}

/*!
 * Under cam_mu, session running: (re)issue the repeating request, with ONE
 * AF_TRIGGER_START capture first when @p trigger (the trigger is a one-shot
 * in Camera2: the repeating request carries IDLE).
 */
camera_status_t
repeat_locked(xrt_plugin_stereo_camera *c, bool trigger)
{
	if (c->sep_active.load() && c->session_r != nullptr) {
		// Separate sessions: each lens's own request on its own session.
		for (int e = 0; e < 2; e++) {
			ACameraCaptureSession *ses = e == 0 ? c->session : c->session_r;
			ACaptureRequest *rq = e == 0 ? c->req : c->req_r;
			if (trigger) {
				const uint8_t start = ACAMERA_CONTROL_AF_TRIGGER_START;
				ACaptureRequest_setEntry_u8(rq, ACAMERA_CONTROL_AF_TRIGGER, 1, &start);
				const camera_status_t st = ACameraCaptureSession_capture(ses, &c->sep_cb[e], 1, &rq, nullptr);
				const uint8_t idle = ACAMERA_CONTROL_AF_TRIGGER_IDLE;
				ACaptureRequest_setEntry_u8(rq, ACAMERA_CONTROL_AF_TRIGGER, 1, &idle);
				if (st != ACAMERA_OK) {
					SCAM_LOG_W("leia stereo camera (android): AF trigger capture failed on the %s lens (%d)",
					           e == 0 ? "left" : "right", (int)st);
				}
			}
			const camera_status_t st = ACameraCaptureSession_setRepeatingRequest(ses, &c->sep_cb[e], 1, &rq, nullptr);
			if (st != ACAMERA_OK) {
				return st;
			}
		}
		return ACAMERA_OK;
	}
#ifdef LEIA_SCAM_V8
	if (trigger) {
		const uint8_t start = ACAMERA_CONTROL_AF_TRIGGER_START;
		ACaptureRequest_setEntry_u8(c->req, ACAMERA_CONTROL_AF_TRIGGER, 1, &start);
		const camera_status_t st = ACameraCaptureSession_logicalCamera_capture(c->session, &c->cap_cb, 1, &c->req,
		                                                                       nullptr);
		const uint8_t idle = ACAMERA_CONTROL_AF_TRIGGER_IDLE;
		ACaptureRequest_setEntry_u8(c->req, ACAMERA_CONTROL_AF_TRIGGER, 1, &idle);
		if (st != ACAMERA_OK) {
			SCAM_LOG_W("leia stereo camera (android): AF trigger capture failed (%d)", (int)st);
		}
	}
	return ACameraCaptureSession_logicalCamera_setRepeatingRequest(c->session, &c->cap_cb, 1, &c->req, nullptr);
#else
	(void)trigger;
	return ACameraCaptureSession_setRepeatingRequest(c->session, nullptr, 1, &c->req, nullptr);
#endif
}

/*
 *
 * Stills from the JPEG outputs (spec v8 §5.7, rear pair).
 *
 */

//! JPEG reader callback: keep this lens's JPEG of the still in flight.
void
on_jpeg(xrt_plugin_stereo_camera *c, AImageReader *reader, int eye)
{
	for (;;) {
		AImage *img = nullptr;
		if (AImageReader_acquireNextImage(reader, &img) != AMEDIA_OK || img == nullptr) {
			return;
		}
		int64_t ts = 0;
		AImage_getTimestamp(img, &ts);
		uint8_t *data = nullptr;
		int len = 0;
		const bool ok = AImage_getPlaneData(img, 0, &data, &len) == AMEDIA_OK && data != nullptr && len > 0;
		{
			std::lock_guard<std::mutex> lk(c->pair_mu);
			if (ok && !c->closing.load() && reader == (eye == 0 ? c->rd_jl : c->rd_jr) &&
			    c->still == still_state::WAIT_JPEG && c->jpeg[eye].empty()) {
				// No memory: it stays empty, and the worker times out (FAILED).
				c->jpeg[eye].assign(data, (size_t)len);
				c->jpeg_ts[eye] = ts;
				if (!c->jpeg[eye].empty() && !c->jpeg[1 - eye].empty()) {
					c->still = still_state::CAPTURED;
					c->still_cv.notify_all();
				}
			}
		}
		AImage_delete(img);
	}
}

void
on_jpeg_l(void *ctx, AImageReader *r)
{
	on_jpeg((xrt_plugin_stereo_camera *)ctx, r, 0);
}

void
on_jpeg_r(void *ctx, AImageReader *r)
{
	on_jpeg((xrt_plugin_stereo_camera *)ctx, r, 1);
}

/*
 *
 * Capture sessions.
 *
 */

//! The objects of one capture session (and its two readers).
struct session_objs
{
	ACameraCaptureSession *session{nullptr};
	ACaptureRequest *req{nullptr};
	ACaptureSessionOutputContainer *outputs{nullptr};
	ACaptureSessionOutput *out_l{nullptr}, *out_r{nullptr};
	ACameraOutputTarget *tgt_l{nullptr}, *tgt_r{nullptr};
	AImageReader *rd_l{nullptr}, *rd_r{nullptr};
	// Separate sessions: the right lens's session, request and output container (out_r is in it).
	ACameraCaptureSession *session_r{nullptr};
	ACaptureRequest *req_r{nullptr};
	ACaptureSessionOutputContainer *outputs_r{nullptr};
	// The still outputs (rear): one JPEG reader per lens + the still request.
	ACaptureRequest *still_req{nullptr};
	ACaptureSessionOutput *out_jl{nullptr}, *out_jr{nullptr};
	ACameraOutputTarget *stgt_l{nullptr}, *stgt_r{nullptr}, *stgt_jl{nullptr}, *stgt_jr{nullptr};
	AImageReader *rd_jl{nullptr}, *rd_jr{nullptr};
	//! GPU delivery: the buffer set rd_l / rd_r belong to (0 = CPU readers). The
	//! set owns them: free_session_objs retires it instead of deleting them.
	uint64_t gpu_set{0};
};

//! Under cam_mu: move the session objects out of @p c (the readers stay
//! installed until the caller swaps them under pair_mu).
session_objs
take_session_locked(xrt_plugin_stereo_camera *c)
{
	session_objs o;
	o.session = c->session;
	o.req = c->req;
	o.outputs = c->outputs;
	o.out_l = c->out_l;
	o.out_r = c->out_r;
	o.tgt_l = c->tgt_l;
	o.tgt_r = c->tgt_r;
	o.rd_l = c->rd_l;
	o.rd_r = c->rd_r;
	o.still_req = c->still_req;
	o.out_jl = c->out_jl;
	o.out_jr = c->out_jr;
	o.stgt_l = c->stgt_l;
	o.stgt_r = c->stgt_r;
	o.stgt_jl = c->stgt_jl;
	o.stgt_jr = c->stgt_jr;
	o.rd_jl = c->rd_jl;
	o.rd_jr = c->rd_jr;
	o.gpu_set = c->gpu_set_id;
	o.session_r = c->session_r;
	o.req_r = c->req_r;
	o.outputs_r = c->outputs_r;
	c->session_r = nullptr;
	c->req_r = nullptr;
	c->outputs_r = nullptr;
	c->session = nullptr;
	c->req = nullptr;
	c->still_req = nullptr;
	c->outputs = nullptr;
	c->out_l = c->out_r = c->out_jl = c->out_jr = nullptr;
	c->tgt_l = c->tgt_r = nullptr;
	c->stgt_l = c->stgt_r = c->stgt_jl = c->stgt_jr = nullptr;
	return o;
}

/*!
 * Camera thread, holding neither pair_mu nor gpu_mu (cam_mu is fine: no reader
 * callback takes it): free the readers of every DEAD buffer set (retired, no
 * frame out). AImageReader_delete joins the reader's callback thread, which
 * may wait for pair_mu: never call this with pair_mu held.
 */
void
reap_gpu_sets(xrt_plugin_stereo_camera *c)
{
	c->gpu_reap_due.store(false);
	for (;;) {
		leia_scam_gpu_set s;
		uint32_t live = 0;
		{
			std::lock_guard<std::mutex> lk(c->gpu_mu);
			if (!leia_scam_gpu_ledger_pop_dead(&c->gpu, &s)) {
				return;
			}
			live = leia_scam_gpu_ledger_live_sets(&c->gpu);
		}
		for (void *r : s.reader) {
			if (r != nullptr) {
				AImageReader_delete((AImageReader *)r); // joins its callback thread
			}
		}
		for (uint32_t i = 0; i < s.n_bufs; i++) {
			AHardwareBuffer_release((AHardwareBuffer *)s.buf[i]); // the reference taken when it was first lent
		}
		SCAM_LOG_I("leia stereo camera (android): GPU buffer set %llu freed (%u buffer(s) lent; %u set(s) alive)",
		           (unsigned long long)s.id, s.n_bufs, live);
	}
}

/*!
 * Free @p o. Its session must be stopped (or replaced) and its readers no
 * longer installed in the camera (on_eye drops what they still deliver).
 *
 * GPU readers (o.gpu_set != 0) are NOT deleted here: their set is retired, and
 * its readers go only when the last frame the runtime took from it comes back
 * (release_gpu_frame), possibly long after; then the camera thread frees them
 * (reap_gpu_sets). By then the session is closed (below), and the swap that
 * uninstalled the readers dropped every image of them the plug-in held, so the
 * runtime's frames are their only images left.
 */
void
free_session_objs(xrt_plugin_stereo_camera *c, session_objs &o)
{
	const uint64_t gpu_set = o.gpu_set;
	if (gpu_set != 0) {
		o.rd_l = o.rd_r = nullptr; // the set's
		o.gpu_set = 0;
	}
	if (o.session != nullptr) {
		ACameraCaptureSession_close(o.session);
		o.session = nullptr;
	}
	if (o.session_r != nullptr) {
		ACameraCaptureSession_close(o.session_r);
		o.session_r = nullptr;
	}
	if (o.outputs_r != nullptr) {
		// Separate sessions: the right lens's output is in its own container.
		if (o.out_r != nullptr) {
			ACaptureSessionOutputContainer_remove(o.outputs_r, o.out_r);
			ACaptureSessionOutput_free(o.out_r);
			o.out_r = nullptr;
		}
		ACaptureSessionOutputContainer_free(o.outputs_r);
		o.outputs_r = nullptr;
	}
	for (ACaptureRequest **q : {&o.req, &o.req_r, &o.still_req}) {
		if (*q != nullptr) {
			ACaptureRequest_free(*q);
			*q = nullptr;
		}
	}
	for (ACameraOutputTarget **t : {&o.tgt_l, &o.tgt_r, &o.stgt_l, &o.stgt_r, &o.stgt_jl, &o.stgt_jr}) {
		if (*t != nullptr) {
			ACameraOutputTarget_free(*t);
			*t = nullptr;
		}
	}
	if (o.outputs != nullptr) {
		for (ACaptureSessionOutput **x : {&o.out_l, &o.out_r, &o.out_jl, &o.out_jr}) {
			if (*x != nullptr) {
				ACaptureSessionOutputContainer_remove(o.outputs, *x);
				ACaptureSessionOutput_free(*x);
				*x = nullptr;
			}
		}
		ACaptureSessionOutputContainer_free(o.outputs);
		o.outputs = nullptr;
	}
	for (AImageReader **r : {&o.rd_l, &o.rd_r, &o.rd_jl, &o.rd_jr}) {
		if (*r != nullptr) {
			AImageReader_delete(*r); // joins its callback thread
			*r = nullptr;
		}
	}
	if (gpu_set != 0) {
		bool dead;
		{
			std::lock_guard<std::mutex> lk(c->gpu_mu);
			dead = leia_scam_gpu_ledger_retire_set(&c->gpu, gpu_set);
		}
		SCAM_LOG_I("leia stereo camera (android): GPU buffer set %llu retired: no capture targets it any more%s",
		           (unsigned long long)gpu_set, dead ? "" : "; freed once the runtime gives back its frames");
		reap_gpu_sets(c);
	}
}

/*!
 * Under cam_mu, then pair_mu: drop the pending images and install the readers
 * (@p gpu_set: their buffer set, 0 = CPU readers). Every image of the previous
 * readers the plug-in holds goes back now (pending, and in GPU delivery the
 * published and the handed-out pair), while those readers still exist: from
 * here on only the frames the runtime took are left of them.
 */
void
swap_readers_locked(xrt_plugin_stereo_camera *c,
                    AImageReader *l,
                    AImageReader *r,
                    AImageReader *jl,
                    AImageReader *jr,
                    uint32_t cap_w,
                    uint32_t cap_h,
                    uint64_t gpu_set)
{
	std::lock_guard<std::mutex> lk(c->pair_mu);
	c->rd_jl = jl;
	c->rd_jr = jr;
	for (auto &q : c->pend) {
		for (auto &p : q) {
			drop_image(p.img, p.fence);
		}
		q.clear();
	}
	drop_gpu_pair(c->gpu_ready);
	drop_gpu_pair(c->gpu_held);
	c->gpu_set_id = gpu_set;
	c->rd_l = l;
	c->rd_r = r;
	c->sess_cap_w = cap_w;
	c->sess_cap_h = cap_h;
}

/*
 * The camera devices this process holds open. The camera service allows only
 * so many at once, and the front and the rear pair do not fit together: when
 * the app switches from one pair to the other, the new pair's open races the
 * old pair's close (two camera threads of the runtime) and usually comes
 * first, by ~150 ms. It is then refused with MAX_CAMERA_IN_USE, and the next
 * try was the watchdog's, half a second later. start_locked() waits for the
 * other device's close instead and opens right behind it.
 */
std::mutex g_dev_mu;
std::condition_variable g_dev_cv;
int g_devs_open = 0;

void
dev_count(int d)
{
	{
		std::lock_guard<std::mutex> lk(g_dev_mu);
		g_devs_open += d;
	}
	g_dev_cv.notify_all();
}

/*!
 * Wait until this process holds no camera device open, at most @p timeout_ns
 * (or @p abort). True: none is open (an open refused for "too many cameras"
 * is worth trying again now). False at once when none was open to begin with:
 * the cameras in use are another process's, and waiting changes nothing.
 */
bool
wait_own_devices_closed(int64_t timeout_ns, const std::atomic<bool> &abort)
{
	std::unique_lock<std::mutex> lk(g_dev_mu);
	if (g_devs_open <= 0) {
		return false;
	}
	const int64_t deadline = clock_ns(CLOCK_MONOTONIC) + timeout_ns;
	while (g_devs_open > 0 && !abort.load()) {
		const int64_t now = clock_ns(CLOCK_MONOTONIC);
		if (now >= deadline) {
			return false;
		}
		g_dev_cv.wait_for(lk, std::chrono::nanoseconds(std::min<int64_t>(deadline - now, 50 * kNsPerMs)));
	}
	return g_devs_open <= 0;
}

//! Under cam_mu. Idempotent.
void
teardown_locked(xrt_plugin_stereo_camera *c)
{
	session_objs o = take_session_locked(c);
	for (ACameraCaptureSession **ses : {&o.session, &o.session_r}) {
		if (*ses != nullptr) {
			ACameraCaptureSession_stopRepeating(*ses);
			ACameraCaptureSession_close(*ses);
			*ses = nullptr;
		}
	}
	// Separate sessions: both lens devices (either one's loss tears down both).
	for (ACameraDevice **d : {&c->dev, &c->dev_r}) {
		if (*d != nullptr) {
			ACameraDevice_close(*d); // waits for in-flight callbacks
			*d = nullptr;
			dev_count(-1); // a pair waiting for this close opens now (start_locked)
		}
	}
	swap_readers_locked(c, nullptr, nullptr, nullptr, nullptr, 0, 0, 0);
	free_session_objs(c, o);
	c->sep_active.store(false); // the next start picks the route again
	// Phase 2: the gyroscope and the estimator stop with the stream.
	c->gap_tap.store(false);
	leia_scam_gap_engine_stop(c->gap);
}

bool
make_reader(xrt_plugin_stereo_camera *c,
            uint32_t w,
            uint32_t h,
            int max_images,
            AImageReader_ImageCallback cb,
            AImageReader **out,
            int32_t format = AIMAGE_FORMAT_YUV_420_888)
{
	media_status_t s = AImageReader_new((int32_t)w, (int32_t)h, format, max_images, out);
	if (s != AMEDIA_OK || *out == nullptr) {
		SCAM_LOG_W("leia stereo camera (android): AImageReader %ux%u format 0x%x failed (%d)", w, h, (unsigned)format,
		           (int)s);
		*out = nullptr;
		return false;
	}
	AImageReader_ImageListener l{c, cb};
	AImageReader_setImageListener(*out, &l);
	return true;
}

/*!
 * A GPU-delivery reader (spec v9 §9c) of the configured kind (gpu_cfg):
 * CPU-mappable YUV_420_888 with GPU_SAMPLED_IMAGE | CPU_READ_OFTEN, or GPU-only
 * PRIVATE with GPU_SAMPLED_IMAGE, gpu_cfg().images images.
 */
bool
make_gpu_reader(xrt_plugin_stereo_camera *c, uint32_t w, uint32_t h, AImageReader_ImageCallback cb, AImageReader **out)
{
	const gpu_config &g = gpu_cfg();
	const bool cpu = g.kind == LEIA_SCAM_GPU_KIND_CPU_GPU;
	const int32_t format = cpu ? AIMAGE_FORMAT_YUV_420_888 : AIMAGE_FORMAT_PRIVATE;
	const uint64_t usage = cpu ? (AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN)
	                           : AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
	const media_status_t s = AImageReader_newWithUsage((int32_t)w, (int32_t)h, format, usage, (int32_t)g.images, out);
	if (s != AMEDIA_OK || *out == nullptr) {
		SCAM_LOG_W("leia stereo camera (android): GPU AImageReader %ux%u format 0x%x usage 0x%llx, %u images failed (%d)",
		           w, h, (unsigned)format, (unsigned long long)usage, g.images, (int)s);
		*out = nullptr;
		return false;
	}
	AImageReader_ImageListener l{c, cb};
	AImageReader_setImageListener(*out, &l);
	return true;
}

/*!
 * One physical output for @p rd on lens @p phys, a target of it in @p req (the
 * stream request for the stream outputs, NULL for the JPEG outputs, which only
 * the still request targets) and, when @p still_tgt is non-NULL, a second
 * target of it in the still request (the still request also targets the
 * stream outputs, so the stream keeps every frame, stage 0 §4b).
 */
bool
add_output(xrt_plugin_stereo_camera *c,
           AImageReader *rd,
           const char *phys,
           ACaptureSessionOutput **out,
           ACaptureRequest *req,
           ACameraOutputTarget **tgt,
           ACameraOutputTarget **still_tgt)
{
	ANativeWindow *win = nullptr;
	if (AImageReader_getWindow(rd, &win) != AMEDIA_OK || win == nullptr) {
		return false;
	}
	if (ACaptureSessionPhysicalOutput_create(win, phys, out) != ACAMERA_OK) {
		return false;
	}
	if (ACaptureSessionOutputContainer_add(c->outputs, *out) != ACAMERA_OK) {
		return false;
	}
	if (req != nullptr && (ACameraOutputTarget_create(win, tgt) != ACAMERA_OK ||
	                       ACaptureRequest_addTarget(req, *tgt) != ACAMERA_OK)) {
		return false;
	}
	if (still_tgt != nullptr && c->still_req != nullptr &&
	    (ACameraOutputTarget_create(win, still_tgt) != ACAMERA_OK ||
	     ACaptureRequest_addTarget(c->still_req, *still_tgt) != ACAMERA_OK)) {
		return false;
	}
	return true;
}

//! Pending images per eye on the separate route: the two lenses' images arrive out of step.
constexpr size_t kSepPendingPerEye = 4;

/*!
 * Under cam_mu, separate sessions (both lens devices open, CPU delivery): one
 * capture session per lens, each ONE plain YUV_420_888 output at @p cap_w x
 * @p cap_h and its own TEMPLATE_PREVIEW request at the front rate, both
 * repeating. A rebuild (mode switch) replaces both. @p out_st: the status of
 * the call that failed (ACAMERA_OK on success), for start_locked's verdict on
 * the route. False = no session runs now (everything freed).
 */
bool
build_sep_session_locked(xrt_plugin_stereo_camera *c,
                         uint32_t cap_w,
                         uint32_t cap_h,
                         bool force_trigger,
                         camera_status_t *out_st)
{
	const size_t depth = kSepPendingPerEye;
	const int max_images = std::max(kEyeMaxImages, (int)depth + 2);
	{
		std::lock_guard<std::mutex> lk(c->pair_mu);
		c->pend_depth = depth;
		leia_scam_sep_follow_reset(&c->sep_follow);
		c->sep_period[0] = c->sep_period[1] = 0;
		c->pair_last_ts[0] = c->pair_last_ts[1] = 0;
		c->last_img_ts[0] = c->last_img_ts[1] = 0;
	}
	session_objs old = take_session_locked(c);
	camera_status_t st = ACAMERA_OK;
	AImageReader *nl = nullptr, *nr = nullptr;
	ANativeWindow *wl = nullptr, *wr = nullptr;
	bool ok = c->dev != nullptr && c->dev_r != nullptr && make_reader(c, cap_w, cap_h, max_images, on_eye_l, &nl) &&
	          make_reader(c, cap_w, cap_h, max_images, on_eye_r, &nr) &&
	          AImageReader_getWindow(nl, &wl) == AMEDIA_OK && wl != nullptr &&
	          AImageReader_getWindow(nr, &wr) == AMEDIA_OK && wr != nullptr;
	auto step = [&](camera_status_t s) {
		if (ok && s != ACAMERA_OK) {
			ok = false;
			st = s;
		}
	};
	if (ok) {
		step(ACaptureSessionOutputContainer_create(&c->outputs));
		step(ok ? ACaptureSessionOutputContainer_create(&c->outputs_r) : ACAMERA_OK);
		step(ok ? ACameraDevice_createCaptureRequest(c->dev, TEMPLATE_PREVIEW, &c->req) : ACAMERA_OK);
		step(ok ? ACameraDevice_createCaptureRequest(c->dev_r, TEMPLATE_PREVIEW, &c->req_r) : ACAMERA_OK);
		step(ok ? ACaptureSessionOutput_create(wl, &c->out_l) : ACAMERA_OK);
		step(ok ? ACaptureSessionOutputContainer_add(c->outputs, c->out_l) : ACAMERA_OK);
		step(ok ? ACaptureSessionOutput_create(wr, &c->out_r) : ACAMERA_OK);
		step(ok ? ACaptureSessionOutputContainer_add(c->outputs_r, c->out_r) : ACAMERA_OK);
		step(ok ? ACameraOutputTarget_create(wl, &c->tgt_l) : ACAMERA_OK);
		step(ok ? ACaptureRequest_addTarget(c->req, c->tgt_l) : ACAMERA_OK);
		step(ok ? ACameraOutputTarget_create(wr, &c->tgt_r) : ACAMERA_OK);
		step(ok ? ACaptureRequest_addTarget(c->req_r, c->tgt_r) : ACAMERA_OK);
		if (!ok) {
			SCAM_LOG_W("leia stereo camera (android): separate sessions: could not build the lens outputs (%d)",
			           (int)st);
		}
	}
	int32_t fps[2] = {30, 30};
	const bool fallback = c->fast_fps_why != xrt_plugin_stereo_camera::fps_why::NONE;
	if (!fallback) {
		fps[0] = fps[1] = c->fast_fps;
	}
	c->sess_fps = fps[1];
	{
		// Each lens's period starts at the requested rate's, so a lost first
		// image cannot pass for a period (and widen the pairing to a frame).
		std::lock_guard<std::mutex> lk(c->pair_mu);
		c->sep_period[0] = c->sep_period[1] = 1000000000LL / std::max(1, fps[1]);
		c->frame_period_ns = c->sep_period[0];
	}
	if (ok) {
		read_defaults(c->req, &c->tmpl);
		ACaptureRequest_setEntry_i32(c->req, ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, 2, fps);
		ACaptureRequest_setEntry_i32(c->req_r, ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, 2, fps);
		SCAM_LOG_W("leia stereo camera (android): front pair request (separate sessions, each lens its own "
		           "TEMPLATE_PREVIEW request): %d fps%s%s%s, exposure auto%s",
		           fps[1], fallback ? " instead of the faster rate (reason: " : "",
		           fallback ? fps_why_str(c->fast_fps_why) : "", fallback ? ")" : "",
		           c->sep_follow_ok ? ", the non-tracking lens follows the tracking lens's exposure and colour gains"
		           : c->sep_follow_cfg ? ", each lens its own (the follower lists no manual sensor / post-processing "
		                                 "control)"
		                               : ", each lens its own (debug.dxr.leia.scam_front_separate_follow=0)");
	}
	const bool trigger = ok && apply_controls_to_request_locked(c, force_trigger);
	for (ACameraCaptureSession *ses : {old.session, old.session_r}) {
		if (ses != nullptr) {
			ACameraCaptureSession_stopRepeating(ses);
		}
	}
	swap_readers_locked(c, ok ? nl : nullptr, ok ? nr : nullptr, nullptr, nullptr, ok ? cap_w : 0, ok ? cap_h : 0, 0);
	c->sess_images.store(0);
	{
		std::lock_guard<std::mutex> lk(c->res_mu);
		c->wb_have = false;
		for (auto &a : c->sens_seen) {
			for (auto &b : a) {
				b = {};
			}
		}
		// The follower runs its own AE until the leader's first result.
		c->sep_ae_now = leia_scam_sep_ae{};
		c->sep_ae_applied = leia_scam_sep_ae{};
		c->sep_ae_due.store(false);
	}
	c->sep_ae_last_ns = 0;
#ifdef LEIA_SCAM_V8
	track_stamp_session_reset(c);
#endif
	if (ok) {
		c->ses_cb = {c, ses_noop, ses_noop, ses_noop};
		c->ses_cb_r = {c, ses_noop, ses_noop, ses_noop};
		step(ACameraDevice_createCaptureSessionWithSessionParameters(c->dev, c->outputs, c->req, &c->ses_cb,
		                                                             &c->session));
		step(ok ? ACameraDevice_createCaptureSessionWithSessionParameters(c->dev_r, c->outputs_r, c->req_r,
		                                                                  &c->ses_cb_r, &c->session_r)
		        : ACAMERA_OK);
		if (ok && (c->session == nullptr || c->session_r == nullptr)) {
			ok = false;
			st = ACAMERA_ERROR_UNKNOWN;
		}
		if (!ok) {
			SCAM_LOG_W("leia stereo camera (android): separate sessions: createCaptureSession (%ux%u YUV, lens %s / "
			           "%s) failed (%d)",
			           cap_w, cap_h, c->left_id, c->sep_right_id, (int)st);
		}
	}
	if (ok) {
		step(repeat_locked(c, trigger));
		if (!ok) {
			SCAM_LOG_W("leia stereo camera (android): separate sessions: setRepeatingRequest failed (%d)", (int)st);
		}
	}
	free_session_objs(c, old);
	if (ok) {
		rec_session(c);
	} else {
		session_objs mine = take_session_locked(c);
		for (ACameraCaptureSession *ses : {mine.session, mine.session_r}) {
			if (ses != nullptr) {
				ACameraCaptureSession_stopRepeating(ses);
			}
		}
		swap_readers_locked(c, nullptr, nullptr, nullptr, nullptr, 0, 0, 0);
		mine.rd_l = nl;
		mine.rd_r = nr;
		free_session_objs(c, mine);
	}
	if (out_st != nullptr) {
		*out_st = ok ? ACAMERA_OK : (st != ACAMERA_OK ? st : ACAMERA_ERROR_UNKNOWN);
	}
	return ok;
}

/*!
 * Under cam_mu, device open: build a capture session of ONE YUV_420_888
 * output per physical lens at @p cap_w x @p cap_h (the HAL aborts on a second
 * YUV output on a lens, so a different size is always a new session, never an
 * added stream), plus, when the camera lists a still from the JPEG output
 * (desc.still_out, the rear pair), ONE JPEG output per lens at that still's
 * size (stage 0 §4b: YUV stream + JPEG still per lens is accepted by the HAL
 * and a still request on it loses no stream frame). The stream request
 * targets the YUV outputs only; the still request (TEMPLATE_PREVIEW, or
 * TEMPLATE_ZERO_SHUTTER_LAG with debug.dxr.leia.scam_still_template=zsl; never
 * STILL_CAPTURE, which freezes the stream ~400 ms) targets all four. Then the
 * repeating request starts with the controls in force.
 *
 * When a session already runs this is a RECONFIGURE (spec v8 set_mode): the
 * device stays open, the old session's repeating request stops, the new
 * readers are installed (the old ones' images are dropped from then on), and
 * creating the new session makes the camera device close the old one and
 * reconfigure its streams (stage 0: 86-124 ms); the old objects are freed
 * after. @p force_trigger: see apply_controls_to_request_locked. False = no
 * session runs now (everything freed); the caller decides what to rebuild.
 */
bool
build_session_locked(xrt_plugin_stereo_camera *c, uint32_t cap_w, uint32_t cap_h, bool force_trigger)
{
	if (c->sep_active.load()) {
		return build_sep_session_locked(c, cap_w, cap_h, force_trigger, nullptr);
	}
	const char *left = c->lsub ? c->desc.sub_id : c->desc.main_id;
	const char *right = c->lsub ? c->desc.main_id : c->desc.sub_id;
	const bool large = (uint64_t)cap_w * cap_h >= kLargeCapturePixels;
	// Phase 2: a pairing bound of k frames holds up to k + 2 images per eye
	// (the older eye's frames wait for their partners), and the reader needs
	// two more (the one just acquired, the one being packed). A large capture
	// keeps phase 1's depth.
	const size_t depth = !large && c->phase_max_shift > 1 ? (size_t)c->phase_max_shift + 2 : kPendingPerEye;
	const int max_images = large ? kEyeMaxImagesLarge : std::max(kEyeMaxImages, (int)depth + 2);
	{
		std::lock_guard<std::mutex> lk(c->pair_mu);
		c->pend_depth = depth;
	}
	const leia_scam_mode *sm = c->desc.still_out >= 0 ? &c->desc.modes[c->desc.still_out] : nullptr;
	session_objs old = take_session_locked(c);
	AImageReader *nl = nullptr, *nr = nullptr, *njl = nullptr, *njr = nullptr;
	// GPU delivery (spec v9 §9c): readers of GPU-sampleable buffers, registered
	// as a new buffer set (every session build is one: a mode switch, a delivery
	// change, NEW_BUFFER_SET, a restart or re-open all move buffer_set).
	const bool gpu = c->delivery == kDeliveryGpu;
	uint64_t nset = 0;
	bool ok;
	if (gpu) {
		ok = c->dev != nullptr && make_gpu_reader(c, cap_w, cap_h, on_eye_gpu_l, &nl) &&
		     make_gpu_reader(c, cap_w, cap_h, on_eye_gpu_r, &nr);
		if (ok) {
			std::lock_guard<std::mutex> lk(c->gpu_mu);
			ok = leia_scam_gpu_ledger_open_set(&c->gpu, nl, nr, &nset);
		}
		if (ok) {
			c->gpu_sets++;
			SCAM_LOG_W("leia stereo camera (android): GPU delivery: buffer set %llu, %ux%u per lens, %s, %u images per "
			           "lens reader",
			           (unsigned long long)nset, cap_w, cap_h,
			           gpu_cfg().kind == LEIA_SCAM_GPU_KIND_GPU ? "GPU-only" : "CPU-mappable", gpu_cfg().images);
		} else if (nl != nullptr && nr != nullptr) {
			SCAM_LOG_W("leia stereo camera (android): GPU delivery: no room for another buffer set");
		}
	} else {
		ok = c->dev != nullptr && make_reader(c, cap_w, cap_h, max_images, on_eye_l, &nl) &&
		     make_reader(c, cap_w, cap_h, max_images, on_eye_r, &nr);
	}
	if (ok && sm != nullptr) {
		ok = make_reader(c, sm->geom.cap_w, sm->geom.cap_h, kJpegMaxImages, on_jpeg_l, &njl, AIMAGE_FORMAT_JPEG) &&
		     make_reader(c, sm->geom.cap_w, sm->geom.cap_h, kJpegMaxImages, on_jpeg_r, &njr, AIMAGE_FORMAT_JPEG);
	}
	ok = ok && ACaptureSessionOutputContainer_create(&c->outputs) == ACAMERA_OK &&
	     ACameraDevice_createCaptureRequest(c->dev, TEMPLATE_PREVIEW, &c->req) == ACAMERA_OK;
	if (ok && sm != nullptr) {
		// PREVIEW by default: a device run saw the right lens's physical result
		// stamp jump to one frame + 5.6 ms before the left's right after a ZSL
		// still and stay there, while the image stamps (which pairing uses) stayed
		// equal; ZSL picks each lens's buffer from its own queue. Stage 0 measured
		// PREVIEW just as lossless for the stream (~320 ms to both JPEGs).
		const bool zsl = prop_str("debug.dxr.leia.scam_still_template", "preview") == "zsl";
		ok = ACameraDevice_createCaptureRequest(c->dev, zsl ? TEMPLATE_ZERO_SHUTTER_LAG : TEMPLATE_PREVIEW,
		                                        &c->still_req) == ACAMERA_OK;
	}
	if (ok) {
		read_defaults(c->req, &c->tmpl);
		if (c->still_req != nullptr) {
			read_defaults(c->still_req, &c->still_tmpl);
		}
		ok = add_output(c, nl, left, &c->out_l, c->req, &c->tgt_l, &c->stgt_l) &&
		     add_output(c, nr, right, &c->out_r, c->req, &c->tgt_r, &c->stgt_r);
		if (ok && sm != nullptr) {
			ok = add_output(c, njl, left, &c->out_jl, nullptr, nullptr, &c->stgt_jl) &&
			     add_output(c, njr, right, &c->out_jr, nullptr, nullptr, &c->stgt_jr);
		}
		if (!ok) {
			SCAM_LOG_W("leia stereo camera (android): could not build the outputs");
		}
	}
	if (ok) {
		int32_t fps[2] = {30, 30};
		if (c->desc.front) {
			// The front pair's rate (pick_front_fps), and for measurements a
			// manual exposure (the mirror latency rig needs a short, fixed one):
			//  debug.dxr.leia.scam_front_exposure_us=U  manual exposure (AE off), with
			//  debug.dxr.leia.scam_front_iso=I          its sensitivity (default 400)
			const bool fallback = c->fast_fps_why != xrt_plugin_stereo_camera::fps_why::NONE;
			if (!fallback) {
				fps[0] = fps[1] = c->fast_fps;
			}
			int exp_us = atoi(prop_str("debug.dxr.leia.scam_front_exposure_us", "0").c_str());
			int iso = atoi(prop_str("debug.dxr.leia.scam_front_iso", "400").c_str());
			// While the fed frames are recorded for the mirror latency rig
			// (leia_stereo_camera_android_rec.h), CNSDK's own knobs for its
			// camera apply to this stream: debug.cnsdk.cam.exposure_us / .iso,
			// with the white balance pinned as CNSDK pins it.
			bool rig_exposure = false;
			c->rec_manual_ns = 0;
			c->rec_manual_ok = c->rec_awb_ok = false;
			if (exp_us <= 0 && c->track && leia_scam_rec_wanted()) {
				int32_t rig_iso = 400;
				const int64_t rig_ns = leia_scam_rec_manual_exposure_ns(&rig_iso);
				if (rig_ns > 0) {
					exp_us = (int)(rig_ns / 1000);
					iso = rig_iso;
					rig_exposure = true;
				}
			}
			if (exp_us > 0) {
				const uint8_t ae_off = ACAMERA_CONTROL_AE_MODE_OFF;
				const int64_t exp_ns = (int64_t)exp_us * 1000;
				const int64_t dur_ns = 1000000000LL / fps[1];
				const int32_t sens = iso > 0 ? iso : 400;
				bool set_ok = ACaptureRequest_setEntry_u8(c->req, ACAMERA_CONTROL_AE_MODE, 1, &ae_off) == ACAMERA_OK;
				set_ok = ACaptureRequest_setEntry_i64(c->req, ACAMERA_SENSOR_EXPOSURE_TIME, 1, &exp_ns) == ACAMERA_OK && set_ok;
				ACaptureRequest_setEntry_i64(c->req, ACAMERA_SENSOR_FRAME_DURATION, 1, &dur_ns);
				set_ok = ACaptureRequest_setEntry_i32(c->req, ACAMERA_SENSOR_SENSITIVITY, 1, &sens) == ACAMERA_OK && set_ok;
				c->rec_manual_ns = exp_ns;
				c->rec_manual_iso = sens;
				c->rec_manual_ok = set_ok;
				if (rig_exposure) {
					const uint8_t awb = ACAMERA_CONTROL_AWB_MODE_DAYLIGHT;
					c->rec_awb_ok = ACaptureRequest_setEntry_u8(c->req, ACAMERA_CONTROL_AWB_MODE, 1, &awb) == ACAMERA_OK;
				}
			}
			SCAM_LOG_W("leia stereo camera (android): front pair request: %d fps%s%s%s (debug.dxr.leia.scam_front_fps), "
			           "exposure %s",
			           fps[1], fallback ? " instead of the faster rate (reason: " : "",
			           fallback ? fps_why_str(c->fast_fps_why) : "", fallback ? ")" : "",
			           rig_exposure ? "MANUAL (debug.cnsdk.cam.exposure_us / .iso: the fed frames are being recorded)"
			           : exp_us > 0 ? "MANUAL (debug.dxr.leia.scam_front_exposure_us / _iso)"
			                        : "auto");
			if (c->fast_fps_listed && fps[1] < 60) {
				// The one line to look for when the tracked 3D is unstable: at
				// 30 the sensors run the full array and a frame is 90-130 ms
				// old when it reaches the tracker (40-50 ms at 60).
				SCAM_LOG_W("leia stereo camera (android): FRONT PAIR AT %d FPS WHILE THE HAL LISTS 60: %s. Tracking "
				           "frames are 90-130 ms old instead of 40-50",
				           fps[1],
				           fallback              ? fps_why_str(c->fast_fps_why)
				           : c->fast_fps_forced ? "forced by debug.dxr.leia.scam_front_fps"
				                                 : "no reason recorded (a bug)");
			}
		}
		if (!c->desc.front) {
			// The rear pair's rate (pick_rear_fps): the binned whole-field sensor
			// mode when it covers this capture, else the full array's 30.
			const bool fallback = c->fast_fps_why != xrt_plugin_stereo_camera::fps_why::NONE;
			const int fast = fallback ? 0 : rear_fps_for(c, cap_w, cap_h);
			if (fast > 30) {
				fps[0] = fps[1] = fast;
			}
			if (fps[1] != c->rear_fps_logged || fallback != c->rear_fallback_logged) {
				c->rear_fps_logged = fps[1];
				c->rear_fallback_logged = fallback;
				SCAM_LOG_W("leia stereo camera (android): rear pair request: %d fps for %ux%u per lens (%s; "
				           "debug.dxr.leia.scam_rear_fps)%s",
				           fps[1], cap_w, cap_h,
				           fallback               ? fps_why_str(c->fast_fps_why)
				           : c->fast_fps_forced   ? "forced"
				           : fast > 30            ? "the sensors' binned whole-field mode at the default rate"
				           : c->fast_fps_listed   ? "the binned mode is smaller than this capture: full array"
				                                  : "the HAL lists no faster whole-field sensor mode: full array",
				           fast > 30 && sm != nullptr ? "; stills are asked at the full array's rate" : "");
			}
		}
		c->sess_fps = fps[1];
		ACaptureRequest_setEntry_i32(c->req, ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, 2, fps);
		if (c->still_req != nullptr) {
			// The still request runs inside the stream: upright-agnostic JPEG (no
			// EXIF turn: the eyes are published unturned), quality 95. Its rate is
			// the stream's, EXCEPT while the stream runs the binned sensor mode:
			// a still at that rate is the binned read-out scaled up to the JPEG
			// size (measured: 4096x3072 read out in 16.4 ms). Carrying the full
			// array's rate, the one request is read out from the full array
			// (32.5 ms) and the sensors return to the binned mode by themselves;
			// the stream pauses ~0.4 s for it and the lens phase is kept.
			int32_t still_fps[2] = {fps[0], fps[1]};
			if (!c->desc.front && fps[1] > 30) {
				still_fps[0] = still_fps[1] = c->full_fps > 0 ? c->full_fps : 30;
			}
			c->still_fps = still_fps[1];
			ACaptureRequest_setEntry_i32(c->still_req, ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, 2, still_fps);
			const int32_t orient = 0;
			ACaptureRequest_setEntry_i32(c->still_req, ACAMERA_JPEG_ORIENTATION, 1, &orient);
			uint8_t q = 95;
			const int qp = atoi(prop_str("debug.dxr.leia.scam_still_quality", "95").c_str());
			if (qp >= 50 && qp <= 100) {
				q = (uint8_t)qp;
			}
			ACaptureRequest_setEntry_u8(c->still_req, ACAMERA_JPEG_QUALITY, 1, &q);
		}
	}
	const bool trigger = ok && apply_controls_to_request_locked(c, force_trigger);
	if (old.session != nullptr) {
		ACameraCaptureSession_stopRepeating(old.session);
	}
	// From here on no request targets the old readers: the old session's
	// repeating request is stopped above, and creating the new session (or the
	// free below, on failure) closes it. What it had in flight may still land;
	// on_eye drops it (the readers are no longer installed).
	swap_readers_locked(c, ok ? nl : nullptr, ok ? nr : nullptr, ok ? njl : nullptr, ok ? njr : nullptr,
	                    ok ? cap_w : 0, ok ? cap_h : 0, ok ? nset : 0);
	// What a failure from here on says about the fast rate. Only the camera
	// refusing the configuration or the request AS SUCH is evidence against
	// it. A device that is being taken away (DISCONNECTED: an eviction, a
	// policy change) fails the same calls and says nothing; any other error
	// counts like a session without an image (fast_fps_strike).
	auto taken_away = [c](camera_status_t st) {
		return st == ACAMERA_ERROR_CAMERA_DISCONNECTED || st == ACAMERA_ERROR_CAMERA_DISABLED ||
		       st == ACAMERA_ERROR_SESSION_CLOSED || c->device_disconnected.load();
	};
	auto rejected = [](camera_status_t st) {
		return st == ACAMERA_ERROR_INVALID_PARAMETER || st == ACAMERA_ERROR_STREAM_CONFIGURE_FAIL ||
		       st == ACAMERA_ERROR_UNSUPPORTED_OPERATION || st == ACAMERA_ERROR_INVALID_OPERATION;
	};
	auto why = xrt_plugin_stereo_camera::fps_why::NONE;
	camera_status_t why_st = ACAMERA_OK;
	c->sess_images.store(0);
	{
		std::lock_guard<std::mutex> lk(c->res_mu);
		c->wb_have = false;
		for (auto &a : c->sens_seen) {
			for (auto &b : a) {
				b = {};
			}
		}
	}
#ifdef LEIA_SCAM_V8
	track_stamp_session_reset(c); // capture results (and so the physical stamp) exist only with the v8 slots
#endif
	if (ok) {
		c->ses_cb = {c, ses_noop, ses_noop, ses_noop};
		const camera_status_t st = ACameraDevice_createCaptureSessionWithSessionParameters(
		    c->dev, c->outputs, c->req, &c->ses_cb, &c->session);
		if (st != ACAMERA_OK || c->session == nullptr) {
			why = xrt_plugin_stereo_camera::fps_why::SESSION_REJECTED;
			why_st = st;
			SCAM_LOG_W("leia stereo camera (android): createCaptureSession (%ux%u YUV per lens%s) failed (%d)",
			           cap_w, cap_h, sm != nullptr ? " + JPEG still output" : "", (int)st);
			c->session = nullptr;
			ok = false;
		}
	}
	if (ok) {
		const camera_status_t st = repeat_locked(c, trigger);
		if (st != ACAMERA_OK) {
			SCAM_LOG_W("leia stereo camera (android): setRepeatingRequest failed (%d)", (int)st);
			why = xrt_plugin_stereo_camera::fps_why::REPEAT_REJECTED;
			why_st = st;
			ok = false;
		}
	}
	free_session_objs(c, old); // the device already closed the old session when the new one was created
	if (!ok && c->sess_fps > 30 && why != xrt_plugin_stereo_camera::fps_why::NONE &&
	    c->fast_fps_why == xrt_plugin_stereo_camera::fps_why::NONE) {
		if (taken_away(why_st)) {
			SCAM_LOG_W("leia stereo camera (android): the %s pair's session did not start at %d fps (status %d, "
			           "device %s): the device was taken away, which says nothing about the rate; the next "
			           "attempt asks for %d fps again",
			           c->desc.front ? "front" : "rear", c->sess_fps, (int)why_st,
			           c->device_disconnected.load() ? "DISCONNECTED" : "lost",
			           c->sess_fps);
		} else if (rejected(why_st) && (!c->desc.front || (cap_w == c->desc.cap_w && cap_h == c->desc.cap_h))) {
			c->fast_fps_why = why;
			SCAM_LOG_W("leia stereo camera (android): %s pair falls back to 30 fps for this open: %s (%d fps, "
			           "status %d)",
			           c->desc.front ? "front" : "rear", fps_why_str(why), c->sess_fps, (int)why_st);
		} else {
			fast_fps_strike(c,
			                 why == xrt_plugin_stereo_camera::fps_why::SESSION_REJECTED
			                     ? "createCaptureSession failed"
			                     : "setRepeatingRequest failed",
			                 (int)why_st);
		}
	}
	if (ok) {
		rec_session(c);
	}
	if (!ok) {
		session_objs mine = take_session_locked(c);
		if (mine.session != nullptr) {
			ACameraCaptureSession_stopRepeating(mine.session);
		}
		swap_readers_locked(c, nullptr, nullptr, nullptr, nullptr, 0, 0, 0);
		mine.rd_l = nl;
		mine.rd_r = nr;
		mine.rd_jl = njl;
		mine.rd_jr = njr;
		mine.gpu_set = nset; // a set that was opened owns nl / nr (retired: no frame of it was ever taken)
		free_session_objs(c, mine);
	}
	return ok;
}

//! Under cam_mu. Hand head tracking to / back from this process's cores.
void
handover_locked(xrt_plugin_stereo_camera *c, bool on)
{
	if (!c->track || c->handed == on) {
		return;
	}
	c->handed = on;
	if (on) {
		const uint32_t cores = leia_cnsdk_ext_tracking_begin(&c->trk_intr);
		SCAM_LOG_W("leia stereo camera (android): tracking handed to %u in-process core(s) (in-app, fed from lens %s, "
		           "fx %.1f fy %.1f cx %.1f cy %.1f at 640x480)",
		           cores, c->trk_lens, c->trk_intr.fx, c->trk_intr.fy, c->trk_intr.cx, c->trk_intr.cy);
	} else {
		leia_cnsdk_ext_tracking_end();
		SCAM_LOG_W("leia stereo camera (android): tracking handed back to the tracking service");
	}
}

//! How a capture session began, for the lens-phase lock.
enum class phase_start
{
	START,   //!< a start (open, watchdog re-open): lock from scratch, frames held back
	RESTART, //!< a restart the lock asked for: measure again, keep the restart count, frames held back
	MODE,    //!< a mode reconfigure: re-pair only (no restart, no hold: the 500 ms switch budget)
};

/*!
 * Phase 2, a capture session just started: the gyroscope and the capture-gap
 * estimator run (started once per stream, a new session only forgets the
 * observations); the shared-stamp observation starts over. Not under res_mu.
 */
void
gap_session_started(xrt_plugin_stereo_camera *c, bool fresh)
{
	c->img_stamps_shared.store(false);
	c->phase_saturated.store(false);
	if (!(c->gap_est_cfg || c->frame_motion_cfg) || !c->gyro_clock_ok) {
		return;
	}
	if (c->gap == nullptr) {
		c->gap = leia_scam_gap_engine_create();
	}
	if (leia_scam_gap_engine_gyro(c->gap) == nullptr) {
		if (!c->gap_nogyro_logged.exchange(true)) {
			SCAM_LOG_W("leia stereo camera (android): phase 2: the device lists no gyroscope: no capture-gap "
			           "estimate and no frame-motion rotation (pairing as phase 1)");
		}
		return;
	}
	leia_scam_gap_engine_cfg gc{};
	gc.front = c->desc.front;
	gc.theta = c->desc.have_sensor_orientation ? c->desc.sensor_orientation : (c->desc.front ? 270 : 90);
	gc.rot = c->rot;
	// The band is the capture at half scale: half the focal length in pixels
	// (the published eye is the capture cropped and turned, same scale).
	gc.kappa_given = c->desc.stream.width > 0 ? c->desc.stream.k[0][0] / 2.0 : 0.0;
	gc.mid_ns = c->trk_exposure_ns.load(std::memory_order_relaxed) / 2 +
	            c->trk_rs_skew_ns.load(std::memory_order_relaxed) / 2;
	gc.hz = 12;
	gc.band_h = 120;
	if (!leia_scam_gap_engine_start(c->gap, &gc)) {
		if (!c->gap_nogyro_logged.exchange(true)) {
			SCAM_LOG_W("leia stereo camera (android): phase 2: the gyroscope could not be enabled: no capture-gap "
			           "estimate and no frame-motion rotation (pairing as phase 1)");
		}
		return;
	}
	if (!fresh) {
		leia_scam_gap_engine_session(c->gap);
	}
	const bool cpu = c->delivery == kDeliveryCpu;
	// Separate sessions: the gap is measured from the stamps; the gyroscope
	// runs for the frame motion's rotation only, the estimator gets no sample.
	c->gap_tap.store(c->gap_est_cfg && cpu && !c->sep_active.load());
	if (c->gap_est_cfg && !cpu && !c->gap_gpu_logged.exchange(true)) {
		SCAM_LOG_W("leia stereo camera (android): phase 2: GPU delivery has no CPU-readable plane on the pairing "
		           "path: the capture-gap estimate is OFF for this stream (pairing as phase 1 while the stamps are "
		           "copies)");
	}
}

//! A capture session just started: (re)arm the lens-phase lock.
void
phase_session_started(xrt_plugin_stereo_camera *c, phase_start kind)
{
	gap_session_started(c, kind == phase_start::START);
	std::lock_guard<std::mutex> lk(c->res_mu);
	if (kind == phase_start::START) {
		leia_scam_phase_init(&c->phase, &c->phase_cfg);
	} else {
		leia_scam_phase_restart(&c->phase);
		c->phase.cfg = c->phase_cfg;
		if (kind == phase_start::MODE) {
			c->phase.cfg.reopen = false;
		}
	}
	c->phase_t0 = clock_ns(CLOCK_MONOTONIC);
	c->phase_results = 0;
	c->phase_pairs_held.store(0);
	c->phase_shift.store(0);
	leia_scam_follow_session(&c->follow); // a new session, a new phase: follow it once its lock decided
	if (c->gyro_clock_ok || c->trk_gap_correct) {
		// A new session may put the shared stamp on the other lens: assumed again until observed.
		leia_scam_owner_init(&c->owner, c->owner.assumed_eye);
		c->owner_eye.store(leia_scam_owner_get(&c->owner));
	}
	leia_scam_cadence_reset(&c->cadence);
	if (kind == phase_start::START) {
		c->relock_log = leia_scam_relock_log{};
		c->stamps_log = leia_scam_relock_log{};
	}
	c->phase_reopen_due.store(false);
	if (!c->phase_enabled || c->sep_active.load()) {
		// Separate sessions: no shared stamp to lock on; the pairing follows the measured gap.
		c->phase.state = LEIA_SCAM_PHASE_LOCKED;
		c->phase_hold.store(false);
		c->phase_settling.store(false);
		return;
	}
	// Early preview: nothing is held back; the pairs published until the lock
	// decides are marked instead (sbs_buf::unlocked).
	c->phase_hold.store(kind != phase_start::MODE && !c->early_preview);
	c->phase_settling.store(c->early_preview);
}

const char *
access_answer_str(int answer)
{
	switch (answer) {
	case LEIA_CAG_ALLOWED: return "allowed";
	case LEIA_CAG_WAITING: return "not allowed yet";
	case LEIA_CAG_DENIED: return "denied";
	default: return "unknown";
	}
}

/*!
 * Before an open attempt (NOT under cam_mu: it may block for kAccessWaitMs):
 * ask the runtime whether the platform would let an open through now, and
 * hold the attempt while it says "not allowed yet", for at most
 * LEIA_CAG_BUDGET_NS (leia_camera_access_gate.h). Up to Android 13 the
 * platform applies the camera capability the consumer's binding gives the
 * runtime only after a settle time when the runtime's uid was a foreground
 * service, and every open in that window is refused: holding instead keeps the
 * camera service and the tracking hand-over out of it. True = do not open now
 * (call again soon). Without the host slot (an older runtime), never holds.
 * One WARN per hold, none per check.
 */
bool
access_gate_holds(xrt_plugin_stereo_camera *c)
{
	auto *fn = g_camera_access.load();
	int answer = LEIA_CAG_UNKNOWN;
	if (fn != nullptr && !c->gate.distrust) {
		// The first ask of a hold answers at once; later ones wait for a change.
		answer = (int)fn(c->gate.hold_start_ns != 0 ? kAccessWaitMs : 0);
	}
	const int64_t now = clock_ns(CLOCK_MONOTONIC);
	enum leia_cag_event ev;
	int64_t held_ns;
	const enum leia_cag_action act = leia_cag_before_open(&c->gate, answer, now, &ev, &held_ns);
	switch (ev) {
	case LEIA_CAG_EVENT_HOLD_BEGAN:
		SCAM_LOG_W("leia stereo camera (android): camera access for this process is not allowed yet (the platform "
		           "has not applied the state the client's binding gives the runtime); holding the %s pair open for "
		           "up to %lld ms instead of opening into a refusal",
		           c->desc.front ? "front" : "rear", (long long)(LEIA_CAG_BUDGET_NS / kNsPerMs));
		break;
	case LEIA_CAG_EVENT_LIFTED:
		SCAM_LOG_W("leia stereo camera (android): camera access %s after holding the open %.0f ms (%u answer(s) "
		           "from the runtime); opening",
		           access_answer_str(answer), (double)held_ns / 1e6, c->gate.held_checks);
		c->retry_trigger = answer == LEIA_CAG_ALLOWED ? "camera access allowed" : "camera access answer changed";
		break;
	case LEIA_CAG_EVENT_BUDGET_SPENT:
		SCAM_LOG_W("leia stereo camera (android): camera access still not allowed after holding the open %.0f ms "
		           "(%u answer(s) from the runtime); opening anyway (the refusal retry takes over); %s",
		           (double)held_ns / 1e6, c->gate.held_checks, process_state_str().c_str());
		c->retry_trigger = "camera access hold spent";
		break;
	default: break;
	}
	if (act == LEIA_CAG_HOLD) {
		return true;
	}
	c->gate_answer = answer;
	return false;
}

/*!
 * The route this start takes (leia_scam_separate.h): the separate sessions for
 * a front pair whose sync is not CALIBRATED, unless switched off or a lens
 * could not be used alone earlier in this open.
 */
bool
sep_route_wanted(const xrt_plugin_stereo_camera *c, enum leia_scam_route_why *out_why)
{
	leia_scam_route_in in{};
	in.front = c->desc.front;
	in.sync_calibrated = c->desc.sync_type == kSensorSyncCalibrated;
	in.switch_on = c->sep_cfg;
	in.have_lens_ids = c->left_id[0] != '\0' && c->sep_right_id[0] != '\0' && strcmp(c->left_id, c->sep_right_id) != 0;
	in.fell_back = c->sep_fell_back;
	return leia_scam_route_pick(&in, out_why) == LEIA_SCAM_ROUTE_SEPARATE;
}

//! What a failed status on the separate route means (leia_scam_sep_on_failure).
leia_scam_sep_fail
sep_fail_of(const xrt_plugin_stereo_camera *c, camera_status_t st, bool waited_own)
{
	if (st == ACAMERA_ERROR_CAMERA_DISABLED) {
		return LEIA_SCAM_SEP_FAIL_REFUSED;
	}
	if (st == ACAMERA_ERROR_CAMERA_DISCONNECTED || st == ACAMERA_ERROR_CAMERA_IN_USE ||
	    st == ACAMERA_ERROR_SESSION_CLOSED || c->device_disconnected.load()) {
		return LEIA_SCAM_SEP_FAIL_TAKEN;
	}
	if (st == ACAMERA_ERROR_MAX_CAMERA_IN_USE) {
		// Behind our other pair's close that did not come in time: as before, a
		// retry. Refused with nothing of ours open: two lenses alone do not fit.
		return waited_own ? LEIA_SCAM_SEP_FAIL_OURS_BUSY : LEIA_SCAM_SEP_FAIL_TOO_MANY;
	}
	if (st == ACAMERA_ERROR_INVALID_PARAMETER || st == ACAMERA_ERROR_STREAM_CONFIGURE_FAIL ||
	    st == ACAMERA_ERROR_UNSUPPORTED_OPERATION || st == ACAMERA_ERROR_INVALID_OPERATION) {
		return LEIA_SCAM_SEP_FAIL_CONFIG;
	}
	return LEIA_SCAM_SEP_FAIL_OTHER;
}

/*!
 * Under cam_mu, separate route: open the left lens into c->dev and the right
 * lens into c->dev_r (not counted in g_devs_open yet: the caller counts both
 * once both are open). On failure neither is left open; @p out_fail says what
 * it means.
 */
camera_status_t
open_sep_locked(xrt_plugin_stereo_camera *c, leia_scam_sep_fail *out_fail)
{
	const char *ids[2] = {c->left_id, c->sep_right_id};
	ACameraDevice **devs[2] = {&c->dev, &c->dev_r};
	for (int e = 0; e < 2; e++) {
		camera_status_t st = ACameraManager_openCamera(mgr(), ids[e], &c->dev_cb, devs[e]);
		bool waited_own = false;
		if (st == ACAMERA_ERROR_MAX_CAMERA_IN_USE) {
			// Our other pair still closing (g_devs_open counts only it here): open behind it.
			*devs[e] = nullptr;
			const int64_t t0 = clock_ns(CLOCK_MONOTONIC);
			std::unique_lock<std::mutex> g(g_dev_mu);
			waited_own = g_devs_open > 0;
			g.unlock();
			if (wait_own_devices_closed(kOtherPairCloseNs, c->closing)) {
				st = ACameraManager_openCamera(mgr(), ids[e], &c->dev_cb, devs[e]);
				waited_own = false; // the other pair is closed now: a refusal from here is ours alone
				SCAM_LOG_W("leia stereo camera (android): openCamera(%s) was refused while the other pair was still "
				           "open (too many cameras in use); tried again %.1f ms later, behind its close: %s",
				           ids[e], (double)(clock_ns(CLOCK_MONOTONIC) - t0) / 1e6,
				           st == ACAMERA_OK ? "through" : "refused again");
			}
		}
		if (st != ACAMERA_OK || *devs[e] == nullptr) {
			*devs[e] = nullptr;
			*out_fail = sep_fail_of(c, st != ACAMERA_OK ? st : ACAMERA_ERROR_UNKNOWN, waited_own);
			for (int k = 0; k < e; k++) {
				ACameraDevice_close(*devs[k]);
				*devs[k] = nullptr;
			}
			return st != ACAMERA_OK ? st : ACAMERA_ERROR_UNKNOWN;
		}
	}
	return ACAMERA_OK;
}

//! Under cam_mu: open the device and start the repeating request of the running mode.
bool
start_locked(xrt_plugin_stereo_camera *c)
{
	teardown_locked(c);
	c->device_failed = false;
	c->device_disconnected = false;
	c->device_error = 0;
	const char *left = c->lsub ? c->desc.sub_id : c->desc.main_id;
	const char *right = c->lsub ? c->desc.main_id : c->desc.sub_id;
	c->open_attempts++;
	const int64_t t_att = clock_ns(CLOCK_MONOTONIC);
	if (c->first_attempt_ns == 0) {
		c->first_attempt_ns = t_att;
	}
	c->access_gen_seen = g_access_gen.load();
	c->avail_gen_seen = g_avail_gen.load();
	SCAM_LOG_W("leia stereo camera (android): %s pair open attempt %d (%s; trigger: %s), %.0f ms after the stream "
	           "start, mode %u, %ux%u per lens",
	           c->desc.front ? "front" : "rear", c->open_attempts,
	           c->phase_restarting                ? "lens-phase restart"
	           : c->open_attempts == 1            ? "first open"
	           : c->open_refused                  ? "retry after a policy refusal"
	                                              : "watchdog re-open",
	           c->retry_trigger, c->stream_start_ns != 0 ? (double)(t_att - c->stream_start_ns) / 1e6 : 0.0,
	           c->mode_index, c->cap_w, c->cap_h);
	c->retry_trigger_used = c->retry_trigger;
	c->retry_trigger = "poll";

	// Into in-app tracking first, so the tracking service lets go of its lens;
	// back out if the open does not get through. Not after a refused open while
	// both lenses are free: while the camera service refuses this process
	// ("disabled by policy", the first seconds after the consumer's app comes
	// forward) it refuses the tracking service's camera too, so there is
	// nothing to release, and handing over on every retry only churns tracking
	// (an engine switch and a restart of the tracking service each way). Once
	// the tracking service holds a lens again, hand over first as usual.
	const bool hand_first = !c->open_refused || !wait_lenses_free(c->desc, 0, c->closing).empty();
	if (hand_first) {
		handover_locked(c, true);
	}
	// Then wait for the camera service to report both lenses free: never open
	// the pair over a lens another client still streams (see g_in_use).
	// debug.dxr.leia.scam_wait_free=0 opens at once (the old eviction order),
	// for a vendor repro only.
	if (prop_bool("debug.dxr.leia.scam_wait_free", true)) {
		const int64_t t0 = clock_ns(CLOCK_MONOTONIC);
		const std::string busy = wait_lenses_free(c->desc, kLensFreeNs, c->closing);
		if (!busy.empty()) {
			SCAM_LOG_W("leia stereo camera (android): lens %s still in use %lld ms after the hand-over (the tracking "
			           "service or another app holds it); not opening the pair over it",
			           busy.c_str(), (long long)((clock_ns(CLOCK_MONOTONIC) - t0) / kNsPerMs));
			teardown_locked(c);
			handover_locked(c, false);
			return false;
		}
		if (hand_first) {
			SCAM_LOG_W("leia stereo camera (android): lenses %s + %s free after %.1f ms", c->desc.main_id,
			           c->desc.sub_id, (double)(clock_ns(CLOCK_MONOTONIC) - t0) / 1e6);
		}
	}
	c->dev_cb = {c, dev_disconnected, dev_error};
	enum leia_scam_route_why route_why = LEIA_SCAM_ROUTE_WHY_REAR;
	bool sep = sep_route_wanted(c, &route_why);
	camera_status_t st = ACAMERA_OK;
	if (sep) {
		leia_scam_sep_fail fail = LEIA_SCAM_SEP_FAIL_OTHER;
		st = open_sep_locked(c, &fail);
		if (st != ACAMERA_OK && leia_scam_sep_on_failure(fail) == LEIA_SCAM_SEP_FALL_BACK) {
			SCAM_LOG_W("leia stereo camera (android): separate sessions: lens %s / %s could not be opened alone "
			           "(%d): the logical camera %s for the rest of this open",
			           c->left_id, c->sep_right_id, (int)st, c->desc.logical_id);
			c->sep_fell_back = true;
			sep = false;
		}
	}
	if (!sep) {
		st = ACameraManager_openCamera(mgr(), c->desc.logical_id, &c->dev_cb, &c->dev);
	}
	if (!sep && st == ACAMERA_ERROR_MAX_CAMERA_IN_USE) {
		// The other pair of this process is still open: the app switched pairs
		// and its close is under way on the other camera thread (g_devs_open).
		// Open right behind that close, not at the watchdog's next try.
		c->dev = nullptr;
		const int64_t t0 = clock_ns(CLOCK_MONOTONIC);
		if (wait_own_devices_closed(kOtherPairCloseNs, c->closing)) {
			st = ACameraManager_openCamera(mgr(), c->desc.logical_id, &c->dev_cb, &c->dev);
			SCAM_LOG_W("leia stereo camera (android): openCamera(%s) was refused while the other pair was still "
			           "open (too many cameras in use); tried again %.1f ms later, behind its close: %s",
			           c->desc.logical_id, (double)(clock_ns(CLOCK_MONOTONIC) - t0) / 1e6,
			           st == ACAMERA_OK ? "through" : "refused again");
		}
	}
	const bool opened = st == ACAMERA_OK && c->dev != nullptr && (!sep || c->dev_r != nullptr);
	if (leia_cag_after_open(&c->gate, opened, c->gate_answer)) {
		SCAM_LOG_W("leia stereo camera (android): openCamera(%s) got through although camera access read \"not "
		           "allowed yet\"; that answer no longer holds opens of this camera",
		           c->desc.logical_id);
	}
	c->gate_answer = LEIA_CAG_UNKNOWN;
	if (!opened) {
		const bool refused = st == ACAMERA_ERROR_CAMERA_DISABLED;
		if (refused) {
			// Every refusal (the camera service refuses a process in the
			// background or with the screen off), so a run that never streams
			// says why.
			// -10012 = ACAMERA_ERROR_CAMERA_DISABLED. AOSP CameraService returns
			// it for a device-policy camera disable, sensor privacy, or a caller
			// it does not consider active ("can't open camera from background"):
			// the process state is logged with it to tell them apart.
			const int64_t t = clock_ns(CLOCK_MONOTONIC);
			c->refusals++;
			if (c->first_refusal_ns == 0) {
				c->first_refusal_ns = t;
			}
			SCAM_LOG_W("leia stereo camera (android): openCamera(%s) refused by policy (%d = CAMERA_DISABLED), "
			           "attempt %d, refusal %d, %.0f ms after the first refusal; %s%s",
			           c->desc.logical_id, (int)st, c->open_attempts, c->refusals,
			           (double)(t - c->first_refusal_ns) / 1e6, process_state_str().c_str(),
			           c->open_refused ? "" : "; tracking stays with the tracking service until an open gets through");
		} else {
			SCAM_LOG_W("leia stereo camera (android): openCamera(%s) failed (%d)", c->desc.logical_id, (int)st);
		}
		c->open_refused = refused;
		c->dev = nullptr;
		c->dev_r = nullptr;
		teardown_locked(c);
		handover_locked(c, false);
		return false;
	}
	dev_count(+1);
	if (sep) {
		dev_count(+1); // the right lens's device
	}
	c->sep_active.store(sep);
	c->opened_ok_ns = clock_ns(CLOCK_MONOTONIC);
	if (c->open_refused) {
		SCAM_LOG_W("leia stereo camera (android): openCamera(%s) let through after %d refusal(s) over %.0f ms "
		           "(trigger: %s); %s",
		           c->desc.logical_id, c->refusals, (double)(c->opened_ok_ns - c->first_refusal_ns) / 1e6,
		           c->retry_trigger_used, process_state_str().c_str());
		c->open_refused = false;
		c->refusals = 0;
		c->first_refusal_ns = 0;
	}
	if (!hand_first) {
		handover_locked(c, true);
	}
	// The device was (re)opened: its lens position is gone, so an AUTO_ONCE in
	// force searches again (force_trigger).
	camera_status_t build_st = ACAMERA_OK;
	if (!(sep ? build_sep_session_locked(c, c->cap_w, c->cap_h, true, &build_st)
	          : build_session_locked(c, c->cap_w, c->cap_h, true))) {
		teardown_locked(c);
		if (sep && leia_scam_sep_on_failure(sep_fail_of(c, build_st, false)) == LEIA_SCAM_SEP_FALL_BACK) {
			// The lenses opened alone but would not stream alone: the logical
			// camera, now (once: sep_fell_back holds for the rest of the open).
			SCAM_LOG_W("leia stereo camera (android): separate sessions: lens %s / %s opened alone but their "
			           "sessions did not start (%d): the logical camera %s for the rest of this open",
			           c->left_id, c->sep_right_id, (int)build_st, c->desc.logical_id);
			c->sep_fell_back = true;
			return start_locked(c);
		}
		handover_locked(c, false);
		return false;
	}
	phase_session_started(c, c->phase_restarting ? phase_start::RESTART : phase_start::START);
	c->opened_ns = clock_ns(CLOCK_MONOTONIC);
	c->last_pair_ns.store(0);
	if (sep) {
		SCAM_LOG_W("leia stereo camera (android): %s pair streaming on SEPARATE SESSIONS (%s; "
		           "debug.dxr.leia.scam_front_separate=0 = the logical camera): lens L=%s and R=%s each opened as a "
		           "camera of its own, %ux%u YUV per lens -> %ux%u eyes (mode %u, turned %u deg cw), tracking %s; "
		           "each image carries its own lens's start of exposure, pairs = nearest frames (R-L gap MEASURED, "
		           "followed with hysteresis)",
		           c->desc.front ? "front" : "rear", leia_scam_route_why_str(route_why), left, right, c->cap_w,
		           c->cap_h, c->w, c->h, c->mode_index, c->rot,
		           c->track ? "640x480 from the tracking lens (unturned)" : "not handed over");
		return true;
	}
	SCAM_LOG_W("leia stereo camera (android): %s pair streaming: logical %s (route: %s), L=%s R=%s, %ux%u YUV per "
	           "lens -> %ux%u eyes (mode %u, turned %u deg cw), tracking %s; pairing by image stamp, tolerance %.2f "
	           "ms (debug.dxr.leia.scam_pair_tol_ms; capped at 0.3 frame period, so never across frames)",
	           c->desc.front ? "front" : "rear", c->desc.logical_id, leia_scam_route_why_str(route_why), left, right,
	           c->cap_w, c->cap_h, c->w, c->h, c->mode_index, c->rot,
	           c->track ? "640x480 from the tracking lens (unturned)" : "not handed over",
	           (double)c->pair_tol_cfg_ns / 1e6);
	return true;
}

/*
 *
 * Pairing / skew diagnostics (every 10 s from the watchdog, and once after
 * each still).
 *
 */

//! "min/median/max ms" of @p w, or "none".
std::string
skew_str(const leia_scam_skew_window &w)
{
	int64_t lo = 0, med = 0, hi = 0;
	if (!leia_scam_skew_summary(&w, &lo, &med, &hi)) {
		return "none";
	}
	char b[80];
	snprintf(b, sizeof(b), "%.3f/%.3f/%.3f ms (n %u)", (double)lo / 1e6, (double)med / 1e6, (double)hi / 1e6, w.n);
	return b;
}

//! Camera thread, with the 10 s pairing line: phase 2's state (front pair not in calibrated sync only).
void
report_phase2(xrt_plugin_stereo_camera *c)
{
	if (!(c->gap_est_cfg || c->frame_motion_cfg || c->trk_gap_correct || c->phase_max_shift > 1)) {
		return;
	}
	leia_scam_gap_report gr{};
	leia_scam_gap_engine_report(c->gap, &gr);
	leia_scam_gap_engine_stats st{};
	if (c->gap != nullptr) {
		leia_scam_gap_engine_get_stats(c->gap, &st);
	}
	uint64_t ord = 0, ord_gaps = 0;
	size_t depth = 0;
	bool shared = c->img_stamps_shared.load();
	{
		std::lock_guard<std::mutex> lk(c->pair_mu);
		ord = c->ordinal_pairs;
		ord_gaps = c->ordinal_gaps;
		c->ordinal_pairs = c->ordinal_gaps = 0;
		depth = c->pend_depth;
	}
	int shift = 0, owner = -1;
	int64_t est = 0, sig = 0;
	bool est_used = false;
	uint32_t follows = 0, losses = 0, disagrees = 0;
	{
		std::lock_guard<std::mutex> lk(c->res_mu);
		shift = c->follow.relock.shift;
		est_used = c->follow.estimating;
		est = c->follow.est_gap_ns;
		sig = c->follow.est_sigma_ns;
		follows = c->follow.est_follows;
		losses = c->follow.est_losses;
		disagrees = c->follow.est_disagrees;
		owner = leia_scam_owner_get(&c->owner);
	}
	uint64_t corrected = 0, unknown = 0;
	{
		std::lock_guard<std::mutex> lk(c->trk_mu);
		corrected = c->trk_gap_corrected;
		unknown = c->trk_gap_unknown;
	}
	const int64_t period = c->period_atomic.load(std::memory_order_relaxed);
	SCAM_LOG_W("leia stereo camera (android): phase 2 (10 s): estimate %s R-L %.3f ms sigma %.3f ms (%u obs, rate "
	           "rms %.3f rad/s, gain %.1f%s; %llu sample(s), %llu shift(s), %llu gyro-late, worker %.2f ms/sample, "
	           "band copy %.3f ms); pairing %s, right eye %+d frame (bound +-%d, %zu pending/eye), delivered pair "
	           "residual %.3f ms, content age +%.1f ms; %s stamps, %llu ordinal pair(s), %llu lost request(s); "
	           "shared stamp on the %s; follow %u / lost %u / disagree %u this session; tracking stamps %llu "
	           "gap-corrected, %llu unknown this open",
	           gr.state == LEIA_SCAM_GAP_VALID ? "VALID" : gr.state == LEIA_SCAM_GAP_HELD ? "HELD" : "UNKNOWN",
	           (double)gr.gap_ns / 1e6, (double)gr.sigma_ns / 1e6, gr.obs_used, gr.rate_rms, gr.kappa,
	           gr.kappa_self ? " self" : "", (unsigned long long)st.samples, (unsigned long long)st.shifts_ok,
	           (unsigned long long)st.gyro_late, st.cost_ms_mean, st.band_ms_mean,
	           est_used ? "FOLLOWS the estimate" : c->phase_saturated.load() ? "SATURATED" : "on stamps / request",
	           shift, c->phase_max_shift, depth, (double)(est + (int64_t)shift * period) / 1e6,
	           (double)std::abs(shift) * (double)period / 1e6, shared ? "one-per-request" : "per-eye",
	           (unsigned long long)ord, (unsigned long long)ord_gaps,
	           owner == 0 ? "left lens" : owner == 1 ? "right lens" : "UNKNOWN lens", follows, losses, disagrees,
	           (unsigned long long)corrected, (unsigned long long)unknown);
	(void)sig;
}

//! Camera thread, every 10 s: one WARN with the pairing and skew picture, then reset.
void
report_pairing(xrt_plugin_stereo_camera *c)
{
	std::string img, phys, ivp_l, ivp_r;
	uint64_t rej, un_l, un_r, relock_drops;
	int64_t tol, period;
	{
		std::lock_guard<std::mutex> lk(c->pair_mu);
		// Where the stream's latency goes, as time after the pair's sensor stamp
		// (start of exposure): the HAL's delivery of each lens, then ours.
		SCAM_LOG_W("leia stereo camera (android): stream latency (10 s), after the sensor stamp, min/med/max: "
		           "left image arrives %s, right image arrives %s, pair packed %s (pack cost %s), handed to the "
		           "runtime %s",
		           skew_str(c->lat_arrive[0]).c_str(), skew_str(c->lat_arrive[1]).c_str(),
		           skew_str(c->lat_publish).c_str(), skew_str(c->lat_pack).c_str(), skew_str(c->lat_handoff).c_str());
		leia_scam_skew_reset(&c->lat_arrive[0]);
		leia_scam_skew_reset(&c->lat_arrive[1]);
		leia_scam_skew_reset(&c->lat_publish);
		leia_scam_skew_reset(&c->lat_pack);
		leia_scam_skew_reset(&c->lat_handoff);
		img = skew_str(c->img_dt);
		rej = c->rejected;
		un_l = c->unpaired[0];
		un_r = c->unpaired[1];
		tol = leia_scam_pair_tolerance_ns(c->pair_tol_cfg_ns, c->frame_period_ns);
		period = c->frame_period_ns;
		relock_drops = c->relock_pair_drops;
		leia_scam_skew_reset(&c->img_dt);
		c->rejected = c->unpaired[0] = c->unpaired[1] = 0;
		c->relock_pair_drops = 0;
	}
	bool indep;
	char phase[160];
	char relock[200];
	char cadence[160];
	{
		std::lock_guard<std::mutex> lk(c->res_mu);
		const leia_scam_phase_lock &l = c->phase;
		const leia_scam_cadence &cd = c->cadence;
		snprintf(cadence, sizeof(cadence),
		         "image stamps: per-lens %s, %u step(s) / %u paired jump(s) of the stamp clock this session%s",
		         leia_scam_stamp_kind_str(c->follow.kind), cd.steps, cd.paired,
		         cd.steps + cd.paired > 0 ? " (last offset" : "");
		if (cd.steps + cd.paired > 0) {
			const size_t used = strlen(cadence);
			snprintf(cadence + used, sizeof(cadence) - used, " %.3f ms)", (double)cd.last_offset_ns / 1e6);
		}
		snprintf(phase, sizeof(phase), "lens phase %s, right eye %+d frame, accepted R-L %.3f ms (session gap %.3f ms, "
		         "%u restart(s))",
		         l.state == LEIA_SCAM_PHASE_MEASURING  ? "measuring"
		         : l.state == LEIA_SCAM_PHASE_LOCKED    ? "locked"
		         : l.state == LEIA_SCAM_PHASE_ACCEPTED  ? "accepted over threshold"
		         : l.state == LEIA_SCAM_PHASE_UNKNOWN   ? "unknown (no per-lens stamps)"
		                                                : "restarting",
		         l.shift, (double)l.residual_ns / 1e6, (double)l.gap_ns / 1e6, l.reopens);
		const leia_scam_relock &r = c->follow.relock;
		if (c->follow.kind == LEIA_SCAM_STAMPS_COPY && c->phase_copy_pin) {
			snprintf(relock, sizeof(relock), "per-lens stamps are COPIES: gap unknown, shift pinned at 0 (%u "
			         "identical this session, %u real->copy / %u copy->real)", c->follow.copies, c->follow.to_copy,
			         c->follow.to_real);
		} else if (!c->phase_relock) {
			snprintf(relock, sizeof(relock), "re-lock off (decided once)");
		} else if (r.n == 0) {
			snprintf(relock, sizeof(relock), "re-lock idle");
		} else {
			snprintf(relock, sizeof(relock),
			         "re-lock: gap now %.3f ms, right eye %+d frame, residual now %.3f ms, %u change(s) "
			         "this session, %llu pair(s) dropped at a change",
			         (double)r.gap_ns / 1e6, r.shift, (double)r.residual_ns / 1e6, r.switches,
			         (unsigned long long)relock_drops);
		}
		phys = skew_str(c->phys_dt);
		ivp_l = skew_str(c->img_vs_phys[0]);
		ivp_r = skew_str(c->img_vs_phys[1]);
		indep = leia_scam_eye_times_independent(&c->eye_times);
		leia_scam_skew_reset(&c->phys_dt);
		leia_scam_skew_reset(&c->img_vs_phys[0]);
		leia_scam_skew_reset(&c->img_vs_phys[1]);
	}
	SCAM_LOG_W("leia stereo camera (android): pairing (10 s): R-L image stamp min/med/max %s; R-L physical result "
	           "stamp %s; image-physical L %s, R %s; tolerance %.2f ms (period %.3f ms); %llu rejected over "
	           "tolerance; dropped unpaired L %llu R %llu; per-eye times %s; %s; %s; %s",
	           img.c_str(), phys.c_str(), ivp_l.c_str(), ivp_r.c_str(), (double)tol / 1e6, (double)period / 1e6,
	           (unsigned long long)rej, (unsigned long long)un_l, (unsigned long long)un_r,
	           indep ? "REPORTED (independent stamps)" : "withheld (stamps not independent)", phase, relock, cadence);
	report_phase2(c);
}

//! Before a still: the medians the still is compared against.
[[maybe_unused]] void
snapshot_pre_still(xrt_plugin_stereo_camera *c)
{
	int64_t lo, hi;
	{
		std::lock_guard<std::mutex> lk(c->pair_mu);
		c->pre_img_have = leia_scam_skew_summary(&c->img_dt, &lo, &c->pre_img_med, &hi);
	}
	std::lock_guard<std::mutex> lk(c->res_mu);
	c->pre_phys_have = leia_scam_skew_summary(&c->phys_dt, &lo, &c->pre_phys_med, &hi);
}

//! After a still: collect the next pairs' skews (check_still_watch compares).
[[maybe_unused]] void
arm_still_watch(xrt_plugin_stereo_camera *c, uint64_t request_id)
{
	std::lock_guard<std::mutex> l1(c->pair_mu);
	std::lock_guard<std::mutex> l2(c->res_mu);
	leia_scam_skew_reset(&c->post_img_dt);
	leia_scam_skew_reset(&c->post_phys_dt);
	c->still_watch_id = request_id;
	c->still_watch = true;
}

/*!
 * Camera thread: once 30 pairs followed a still, ONE WARN comparing the R-L
 * image and physical skew medians before and after it ("CHANGED" when either
 * moved by more than 1 ms; a device run saw the physical skew jump to
 * -39.1 ms right after a still).
 */
void
check_still_watch(xrt_plugin_stereo_camera *c)
{
	if (!c->still_watch.load()) {
		return;
	}
	int64_t lo, hi, img_med = 0, phys_med = 0;
	bool img_have, phys_have;
	{
		std::lock_guard<std::mutex> lk(c->pair_mu);
		if (c->post_img_dt.n < 30) {
			return;
		}
		img_have = leia_scam_skew_summary(&c->post_img_dt, &lo, &img_med, &hi);
	}
	{
		std::lock_guard<std::mutex> lk(c->res_mu);
		phys_have = leia_scam_skew_summary(&c->post_phys_dt, &lo, &phys_med, &hi);
	}
	c->still_watch = false;
	auto moved = [](bool a, int64_t x, bool b, int64_t y) { return a != b || (a && std::llabs(x - y) > kNsPerMs); };
	const bool changed = moved(c->pre_img_have, c->pre_img_med, img_have, img_med) ||
	                     moved(c->pre_phys_have, c->pre_phys_med, phys_have, phys_med);
	SCAM_LOG_W("leia stereo camera (android): after still %llu: longest gap between published pairs %.0f ms; R-L "
	           "median image stamp %.3f -> %.3f ms, physical result stamp %.3f -> %.3f ms%s",
	           (unsigned long long)c->still_watch_id, (double)c->still_pub_gap_ns.load() / 1e6, c->pre_img_have ? (double)c->pre_img_med / 1e6 : 0.0,
	           img_have ? (double)img_med / 1e6 : 0.0, c->pre_phys_have ? (double)c->pre_phys_med / 1e6 : 0.0,
	           phys_have ? (double)phys_med / 1e6 : 0.0,
	           changed ? " -- CHANGED by the still" : " (unchanged)");
	// A still read out in another sensor mode (the rear pair's fast stream) can
	// leave the two sensors in a new phase: pair by the new one. Re-pairing
	// brings the eyes within half a frame of each other at no cost; a restart
	// re-rolls the phase until it is within the threshold, and stops the
	// stream for each try.
	if (phys_have && moved(c->pre_phys_have, c->pre_phys_med, phys_have, phys_med) && c->still_rephase != 0 &&
	    c->phase_enabled) {
		const bool restart = c->still_rephase == 2;
		SCAM_LOG_W("leia stereo camera (android): the still moved the lens phase: measuring it again (%s; "
		           "debug.dxr.leia.scam_still_rephase=off|repair|restart)",
		           restart ? "frames held, a restart re-rolls a gap over the threshold"
		                   : "re-pairing only, no frame held, no restart");
		phase_session_started(c, restart ? phase_start::START : phase_start::MODE);
	}
}

#ifdef XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_STILL
/*
 * AImageDecoder (NDK, API 30+) decodes the still's JPEGs. The plug-in is built
 * for API 29 (the runtime's minSdk), so it is looked up at run time in
 * libjnigraphics.so; on an API 29 system the JPEG still fails (FAILED) and
 * the stills of the default capture still work.
 */
struct jpeg_decoder_api
{
	bool ok{false};
	int (*create)(const void *, size_t, AImageDecoder **){nullptr};
	int (*set_format)(AImageDecoder *, int32_t){nullptr};
	const AImageDecoderHeaderInfo *(*header)(const AImageDecoder *){nullptr};
	int32_t (*width)(const AImageDecoderHeaderInfo *){nullptr};
	int32_t (*height)(const AImageDecoderHeaderInfo *){nullptr};
	size_t (*stride)(AImageDecoder *){nullptr};
	int (*decode)(AImageDecoder *, void *, size_t, size_t){nullptr};
	void (*destroy)(AImageDecoder *){nullptr};
};

const jpeg_decoder_api &
jpeg_decoder()
{
	static jpeg_decoder_api api;
	static std::once_flag once;
	std::call_once(once, [] {
		void *h = dlopen("libjnigraphics.so", RTLD_NOW | RTLD_LOCAL);
		if (h == nullptr) {
			return;
		}
		api.create = (decltype(api.create))dlsym(h, "AImageDecoder_createFromBuffer");
		api.set_format = (decltype(api.set_format))dlsym(h, "AImageDecoder_setAndroidBitmapFormat");
		api.header = (decltype(api.header))dlsym(h, "AImageDecoder_getHeaderInfo");
		api.width = (decltype(api.width))dlsym(h, "AImageDecoderHeaderInfo_getWidth");
		api.height = (decltype(api.height))dlsym(h, "AImageDecoderHeaderInfo_getHeight");
		api.stride = (decltype(api.stride))dlsym(h, "AImageDecoder_getMinimumStride");
		api.decode = (decltype(api.decode))dlsym(h, "AImageDecoder_decodeImage");
		api.destroy = (decltype(api.destroy))dlsym(h, "AImageDecoder_delete");
		api.ok = api.create && api.set_format && api.header && api.width && api.height && api.stride &&
		         api.decode && api.destroy;
	});
	return api;
}

/*!
 * One eye's JPEG (@p cap_w x @p cap_h, unturned: JPEG_ORIENTATION 0) into
 * the SBS NV12 still at column @p x0 (stride 2 * @p ew): decode to RGBA
 * (AImageDecoder decodes to nothing closer to YCbCr), keep the centred
 * @p ew x @p eh, convert to full-range BT.601 NV12
 * (leia_scam_rgba_to_nv12: NEON, always built -O2, also in a Debug plug-in).
 * Each eye has its own decoder and scratch, so the two eyes run on two
 * threads. @p out_decode_ms / @p out_convert_ms: the split, for the log.
 * False (with @p why) on any failure.
 */
bool
jpeg_eye_to_nv12(const scam_bytes &jpeg,
                 uint32_t cap_w,
                 uint32_t cap_h,
                 uint32_t ew,
                 uint32_t eh,
                 uint8_t *dst,
                 uint32_t x0,
                 std::string &why,
                 double *out_decode_ms,
                 double *out_convert_ms)
{
	*out_decode_ms = *out_convert_ms = 0.0;
	const jpeg_decoder_api &api = jpeg_decoder();
	if (!api.ok) {
		why = "no AImageDecoder (libjnigraphics, API 30+)";
		return false;
	}
	const int64_t t0 = clock_ns(CLOCK_MONOTONIC);
	AImageDecoder *d = nullptr;
	if (api.create(jpeg.data(), jpeg.size(), &d) != ANDROID_IMAGE_DECODER_SUCCESS || d == nullptr) {
		why = "AImageDecoder_createFromBuffer failed";
		return false;
	}
	scam_bytes rgba;
	bool ok = false;
	do {
		if (api.set_format(d, ANDROID_BITMAP_FORMAT_RGBA_8888) != ANDROID_IMAGE_DECODER_SUCCESS) {
			why = "RGBA_8888 refused";
			break;
		}
		const AImageDecoderHeaderInfo *hi = api.header(d);
		const int32_t w = hi != nullptr ? api.width(hi) : 0, h = hi != nullptr ? api.height(hi) : 0;
		if ((uint32_t)w != cap_w || (uint32_t)h != cap_h) {
			char b[128];
			snprintf(b, sizeof(b), "JPEG is %dx%d, the output is %ux%u (EXIF turn?)", w, h, cap_w, cap_h);
			why = b;
			break;
		}
		const size_t stride = api.stride(d);
		if (!rgba.resize_uninit(stride * (size_t)h)) {
			why = "no memory for the RGBA scratch";
			break;
		}
		if (api.decode(d, rgba.data(), stride, rgba.size()) != ANDROID_IMAGE_DECODER_SUCCESS) {
			why = "AImageDecoder_decodeImage failed";
			break;
		}
		const int64_t t1 = clock_ns(CLOCK_MONOTONIC);
		const uint32_t ox = ((cap_w - ew) / 2u) & ~1u, oy = ((cap_h - eh) / 2u) & ~1u;
		const size_t ds = (size_t)2 * ew;
		leia_scam_rgba_to_nv12(rgba.data(), stride, ox, oy, ew, eh, dst + x0, dst + ds * eh + x0, ds);
		const int64_t t2 = clock_ns(CLOCK_MONOTONIC);
		*out_decode_ms = (double)(t1 - t0) / 1e6;
		*out_convert_ms = (double)(t2 - t1) / 1e6;
		ok = true;
	} while (false);
	api.destroy(d);
	return ok;
}

/*!
 * The still worker (one per request; the camera thread never waits for it).
 *
 * - A still of the default capture (LEIA_SCAM_SRC_DEFAULT_CAPTURE): the next
 *   stream pair is packed at the still's crop (grab_still_locked). No session
 *   change, no frame lost, ~1 frame.
 * - A still from the JPEG outputs (rear): ONE still request (ZSL / preview
 *   template, targeting the stream outputs too) on the RUNNING session; stage
 *   0 measured both JPEGs ~320 ms later with no stream frame lost. The two
 *   eyes are then decoded and converted to NV12 here on two threads (peak
 *   memory: two RGBA eyes, ~50 MB each at 4096x3072, beside the 38 MB NV12
 *   pair and the two JPEGs).
 */
void
still_worker(xrt_plugin_stereo_camera *c, leia_scam_mode m, uint64_t request_id)
{
	const int64_t t0 = clock_ns(CLOCK_MONOTONIC);
	const bool jpeg = m.source == LEIA_SCAM_SRC_STILL_OUTPUT;
	std::string why;
	// Early preview: pairs flow before the lens-phase lock decided, a still
	// never does. It waits for the lock of a start that is still under way
	// (and for the restarts that lock asks for).
	if (c->phase_settling.load()) {
		while (c->phase_settling.load() && !c->closing.load() && clock_ns(CLOCK_MONOTONIC) - t0 < kStillPhaseWaitNs) {
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		SCAM_LOG_W("leia stereo camera (android): still %llu waited %.0f ms for the lens-phase lock of the start "
		           "under way: %s",
		           (unsigned long long)request_id, (double)(clock_ns(CLOCK_MONOTONIC) - t0) / 1e6,
		           c->phase_settling.load() ? "NOT decided in time, taken as the stream is" : "decided");
	}
	snapshot_pre_still(c);
	{
		std::lock_guard<std::mutex> lk(c->pair_mu);
		c->still_geom = m.geom;
		c->jpeg[0].reset();
		c->jpeg[1].reset();
		c->still = jpeg ? still_state::WAIT_JPEG : still_state::GRAB;
		c->still_readout_ns.store(0);
		c->still_gap_ns.store(INT64_MIN);
		c->still_pub_gap_ns.store(0);
		c->still_lossy = jpeg;
	}
	int64_t t_pair = t0;
	double dec_ms[2] = {0.0, 0.0}, cvt_ms[2] = {0.0, 0.0};
	// The attempt delivered (JPEG still): its JPEGs, stamps and capture result.
	scam_bytes jl, jr;
	int64_t tl = 0, tr = 0;
	hal_rec still_rec;
	bool have_rec = false;
	int attempts = 0;
	std::string gaps; // every attempt's gap, for the log
	const int64_t gap_max = c->phase_cfg.threshold_ns;
	for (;;) {
		attempts++;
		const int64_t t_try = clock_ns(CLOCK_MONOTONIC);
		if (jpeg) {
			std::lock_guard<std::mutex> lk(c->cam_mu);
			if (c->session == nullptr || c->still_req == nullptr) {
				why = "the source is not streaming";
			} else {
				// Optional pre-roll: stream-output requests at the still's rate ahead
				// of the JPEG request, in one burst (the HAL keeps their order).
				ACaptureRequest *burst[5] = {};
				int n = 0;
				ACaptureRequest *pre = nullptr;
				if (c->still_preroll > 0 && c->still_fps != c->sess_fps && c->req != nullptr) {
					pre = ACaptureRequest_copy(c->req);
					if (pre != nullptr) {
						const int32_t f[2] = {c->still_fps, c->still_fps};
						ACaptureRequest_setEntry_i32(pre, ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, 2, f);
						for (int i = 0; i < c->still_preroll && n < 4; i++) {
							burst[n++] = pre;
						}
					}
				}
				if (c->still_wb_stream && c->still_fps != c->sess_fps) {
					float gains[4];
					ACameraMetadata_rational xform[9];
					bool have;
					{
						std::lock_guard<std::mutex> rl(c->res_mu);
						have = c->wb_have;
						memcpy(gains, c->wb_gains, sizeof(gains));
						memcpy(xform, c->wb_xform, sizeof(xform));
					}
					if (have) {
						const uint8_t awb_off = ACAMERA_CONTROL_AWB_MODE_OFF;
						const uint8_t cc = ACAMERA_COLOR_CORRECTION_MODE_TRANSFORM_MATRIX;
						ACaptureRequest_setEntry_u8(c->still_req, ACAMERA_CONTROL_AWB_MODE, 1, &awb_off);
						ACaptureRequest_setEntry_u8(c->still_req, ACAMERA_COLOR_CORRECTION_MODE, 1, &cc);
						ACaptureRequest_setEntry_float(c->still_req, ACAMERA_COLOR_CORRECTION_GAINS, 4, gains);
						ACaptureRequest_setEntry_rational(c->still_req, ACAMERA_COLOR_CORRECTION_TRANSFORM, 9, xform);
						if (attempts == 1) {
							SCAM_LOG_W("leia stereo camera (android): still %llu carries the stream's white balance "
							           "(gains R %.3f G %.3f / %.3f B %.3f; debug.dxr.leia.scam_still_wb=auto|stream)",
							           (unsigned long long)request_id, gains[0], gains[1], gains[2], gains[3]);
						}
					}
				}
				burst[n++] = c->still_req;
				const camera_status_t st =
				    ACameraCaptureSession_logicalCamera_capture(c->session, &c->still_cb, n, burst, nullptr);
				if (pre != nullptr) {
					ACaptureRequest_free(pre);
				}
				if (st != ACAMERA_OK) {
					why = "the still request was refused (" + std::to_string((int)st) + ")";
				}
			}
		}
		if (why.empty()) {
			std::unique_lock<std::mutex> lk(c->pair_mu);
			const int64_t deadline = t_try + (jpeg ? kStillJpegWaitNs : kStillSameCaptureNs);
			for (;;) {
				const int64_t now = clock_ns(CLOCK_MONOTONIC);
				if (c->still == still_state::CAPTURED || c->closing.load() || now >= deadline) {
					break;
				}
				c->still_cv.wait_for(lk, std::chrono::nanoseconds(std::min<int64_t>(deadline - now, 100 * kNsPerMs)));
			}
			if (c->still != still_state::CAPTURED) {
				why = c->closing.load() ? "the camera closed"
				      : jpeg            ? "no JPEG pair from the HAL within 3 s"
				                        : "no stream pair within 1 s";
			}
			t_pair = clock_ns(CLOCK_MONOTONIC);
		}
		if (!why.empty() || !jpeg) {
			break;
		}
		// This attempt's JPEGs, and its own capture result (it normally arrives
		// before the JPEGs; give it a moment when it has not).
		scam_bytes al, ar;
		int64_t atl = 0, atr = 0;
		{
			std::lock_guard<std::mutex> lk(c->pair_mu);
			al.swap(c->jpeg[0]);
			ar.swap(c->jpeg[1]);
			atl = c->jpeg_ts[0];
			atr = c->jpeg_ts[1];
		}
		hal_rec arec;
		bool ahave = false;
		{
			std::unique_lock<std::mutex> lk(c->res_mu);
			const auto mine = [&] { return c->still_rec.ts != 0 && std::llabs(c->still_rec.ts - atl) <= kPairToleranceNs; };
			c->res_cv.wait_for(lk, std::chrono::milliseconds(150), mine);
			if (mine()) {
				arec = c->still_rec;
				ahave = true;
			}
		}
		const bool agap_known = ahave && arec.have_left && arec.have_right && arec.left.have_timestamp &&
		                        arec.right.have_timestamp;
		const int64_t agap = agap_known ? arec.right.timestamp - arec.left.timestamp : 0;
		const int64_t best_gap = have_rec && still_rec.have_left && still_rec.have_right
		                             ? still_rec.right.timestamp - still_rec.left.timestamp
		                             : 0;
		{
			char g[48];
			snprintf(g, sizeof(g), "%s%s%.3f", gaps.empty() ? "" : ", ", agap_known ? "" : "?", (double)agap / 1e6);
			gaps += g;
		}
		// Keep the attempt with the smallest gap.
		if (attempts == 1 || std::llabs(agap) < std::llabs(best_gap)) {
			jl.swap(al);
			jr.swap(ar);
			tl = atl;
			tr = atr;
			still_rec = arec;
			have_rec = ahave;
		}
		if (!agap_known || std::llabs(agap) <= gap_max || attempts > c->still_retries || c->closing.load()) {
			break;
		}
		SCAM_LOG_W("leia stereo camera (android): still %llu attempt %d: the two eyes' exposures start %.3f ms apart "
		           "(over %.2f ms; one request, so nothing can re-pair it): taking it again (%d of %d retries; "
		           "debug.dxr.leia.scam_still_retries)",
		           (unsigned long long)request_id, attempts, (double)agap / 1e6, (double)gap_max / 1e6, attempts,
		           c->still_retries);
		// Taking it again only helps with the sensors in another phase, and the
		// gap is a property of the running capture, not of the one request:
		// device runs saw 47.6 ms on ten stills in a row under a full-array
		// stream, and -12 .. -18 ms on every attempt of four stills in a row
		// under the binned stream while the stream itself was in phase. So the
		// capture is restarted first (the lens-phase restart: the device is
		// closed and re-opened, frames are held while the lock measures, and it
		// restarts again while the stream's own gap is over the threshold).
		if (c->phase_enabled) {
			const int64_t t_roll = clock_ns(CLOCK_MONOTONIC);
			const uint32_t before = c->phase_restarts_done.load();
			c->phase_reopen_due.store(true);
			leia_scam_phase_action state = LEIA_SCAM_PHASE_MEASURING;
			bool restarted = false;
			while (!c->closing.load() && clock_ns(CLOCK_MONOTONIC) - t_roll < 6000 * kNsPerMs) {
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
				restarted = restarted || c->phase_restarts_done.load() != before;
				if (!restarted) {
					continue;
				}
				std::lock_guard<std::mutex> lk(c->res_mu);
				state = c->phase.state;
				if ((state == LEIA_SCAM_PHASE_LOCKED || state == LEIA_SCAM_PHASE_ACCEPTED ||
				     state == LEIA_SCAM_PHASE_UNKNOWN) &&
				    !c->phase_reopen_due.load()) {
					break;
				}
			}
			SCAM_LOG_W("leia stereo camera (android): still %llu: capture restarted before the retake: %s after %.0f "
			           "ms",
			           (unsigned long long)request_id,
			           !restarted                          ? "the restart did not happen in time"
			           : state == LEIA_SCAM_PHASE_LOCKED   ? "stream in phase"
			           : state == LEIA_SCAM_PHASE_ACCEPTED ? "stream still out of phase (no restart left)"
			           : state == LEIA_SCAM_PHASE_UNKNOWN  ? "no per-lens stamps"
			                                               : "not decided in time",
			           (double)(clock_ns(CLOCK_MONOTONIC) - t_roll) / 1e6);
		}
		std::lock_guard<std::mutex> lk(c->pair_mu);
		c->jpeg[0].reset();
		c->jpeg[1].reset();
		c->still = still_state::WAIT_JPEG;
	}
	if (why.empty() && jpeg) {
		if (have_rec) {
			// The delivered attempt's result back where the capture state is read
			// from (the stream's results may have pushed it out of the ring).
			std::lock_guard<std::mutex> lk(c->res_mu);
			c->res_ring[c->res_next] = still_rec;
			c->res_next = (c->res_next + 1) % kResultRing;
			c->still_gap_ns.store(still_rec.have_left && still_rec.have_right && still_rec.left.have_timestamp &&
			                              still_rec.right.have_timestamp
			                          ? still_rec.right.timestamp - still_rec.left.timestamp
			                          : INT64_MIN);
		}
		if (std::llabs(tl - tr) > kPairToleranceNs) {
			SCAM_LOG_W("leia stereo camera (android): still %llu: the two JPEGs' timestamps differ by %.1f ms",
			           (unsigned long long)request_id, (double)(tl - tr) / 1e6);
		}
		uint32_t ew, eh;
		leia_scam_eye_size(&m.geom, &ew, &eh);
		// still_buf is the worker's alone in CAPTURED (nothing packs into it).
		const bool have_buf = c->still_buf.resize_uninit((size_t)2 * ew * eh * 3 / 2); // every byte is written below
		// Both eyes at once: each has its own decoder and RGBA scratch, and they
		// write disjoint columns of still_buf.
		std::string why_r;
		bool ok_r = false;
		uint8_t *buf = c->still_buf.data();
		if (!have_buf) {
			why = "no memory for the still";
		} else {
			const uint32_t cw = m.geom.cap_w, chh = m.geom.cap_h;
			auto do_right = [&] {
				ok_r = jpeg_eye_to_nv12(jr, cw, chh, ew, eh, buf, ew, why_r, &dec_ms[1], &cvt_ms[1]);
			};
			std::thread right;
			try {
				right = std::thread(do_right);
			} catch (...) {
				// No thread (resources): the right eye after the left, as before.
			}
			const bool ok_l = jpeg_eye_to_nv12(jl, cw, chh, ew, eh, buf, 0, why, &dec_ms[0], &cvt_ms[0]);
			if (right.joinable()) {
				right.join();
			} else {
				do_right();
			}
			if (ok_l && !ok_r) {
				why = "right eye: " + why_r;
			} else if (!ok_l) {
				why = "left eye: " + why;
			}
		}
		if (!why.empty()) {
			c->still_buf.reset();
		} else {
			const int64_t off = boot_minus_mono_ns();
			c->still_w = ew;
			c->still_h = eh;
			c->still_ts_boot = tl;
			c->still_eye_mono[0] = tl - off;
			c->still_eye_mono[1] = tr - off;
		}
	}
	if (why.empty()) {
		std::lock_guard<std::mutex> lk(c->cam_mu); // c->ctl
		capture_state_of(c, c->still_ts_boot, nullptr, jpeg, &c->still_res);
	}
	const int64_t t_end = clock_ns(CLOCK_MONOTONIC);
	arm_still_watch(c, request_id);
	{
		std::lock_guard<std::mutex> lk(c->pair_mu);
		c->still = why.empty() ? still_state::READY : still_state::FAILED;
	}
	if (why.empty()) {
		char split[160] = "";
		if (jpeg) {
			snprintf(split, sizeof(split), ": L decode %.0f + NV12 %.0f ms, R decode %.0f + NV12 %.0f ms, in parallel",
			         dec_ms[0], cvt_ms[0], dec_ms[1], cvt_ms[1]);
		}
		// A JPEG still under a fast (binned) stream must have been read out from
		// the full array: its read-out time says which sensor mode took it.
		const bool switched = jpeg && c->sess_fps > 30 && c->still_fps < c->sess_fps;
		const double ro_still = (double)c->still_readout_ns.load() / 1e6;
		const double ro_stream = (double)c->stream_readout_ns.load() / 1e6;
		char mode[260] = "; the stream lost no frame for it";
		if (switched) {
			snprintf(mode, sizeof(mode), "; asked at %d fps under the %d fps stream: sensor read-out %.1f ms (stream "
			         "%.1f ms), the stream pauses while the sensors switch",
			         c->still_fps, c->sess_fps, ro_still, ro_stream);
		}
		const int64_t gap = c->still_gap_ns.load();
		if (jpeg && gap != INT64_MIN) {
			const size_t l = strlen(mode);
			snprintf(mode + l, sizeof(mode) - l, "; R-L start of exposure %.3f ms", (double)gap / 1e6);
		}
		std::string tries;
		if (jpeg) {
			char b[200];
			const leia_scam_hal_result &hl = still_rec.left;
			snprintf(b, sizeof(b), "; %d attempt(s), gaps [%s] ms, pre-roll %d; exposure %.2f ms ISO %d", attempts,
			         gaps.c_str(), c->still_fps != c->sess_fps ? c->still_preroll : 0,
			         have_rec && hl.have_exposure ? (double)hl.exposure_ns / 1e6 : 0.0,
			         have_rec && hl.have_iso ? hl.iso : 0);
			tries = b;
		}
		SCAM_LOG_W("leia stereo camera (android): still %llu: %ux%u per eye from %s in %.0f ms (pair after %.0f ms, "
		           "decode + NV12 %.0f ms%s)%s%s",
		           (unsigned long long)request_id, c->still_w, c->still_h,
		           jpeg ? "the JPEG outputs" : "the next stream pair", (double)(t_end - t0) / 1e6,
		           (double)(t_pair - t0) / 1e6, (double)(t_end - t_pair) / 1e6, split, mode, tries.c_str());
		if (jpeg && gap != INT64_MIN && std::llabs(gap) > gap_max) {
			SCAM_LOG_W("leia stereo camera (android): STILL %llu DELIVERED WITH ITS EYES' EXPOSURES %.3f ms APART (over "
			           "%.2f ms) after %d attempt(s), gaps [%s] ms: the best of them. Moving subjects show a "
			           "depth error; the still's capture result carries both eye times",
			           (unsigned long long)request_id, (double)gap / 1e6, (double)gap_max / 1e6, attempts, gaps.c_str());
		}
		if (switched && ro_still > 0.0 && ro_stream > 0.0 && ro_still < 1.5 * ro_stream) {
			SCAM_LOG_W("leia stereo camera (android): STILL %llu WAS READ OUT IN THE STREAM'S BINNED SENSOR MODE (%.1f "
			           "ms, stream %.1f ms): its %ux%u pixels are scaled up, not full resolution. "
			           "debug.dxr.leia.scam_rear_fps=30 keeps the sensors on the full array",
			           (unsigned long long)request_id, ro_still, ro_stream, c->still_w, c->still_h);
		}
	} else {
		SCAM_LOG_W("leia stereo camera (android): still %llu (%ux%u per eye) FAILED after %.0f ms: %s",
		           (unsigned long long)request_id, m.eye_w, m.eye_h, (double)(t_end - t0) / 1e6, why.c_str());
	}
}
#endif // XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_STILL

/*!
 * The watchdog, run from wait_frame (the runtime's camera thread for this
 * camera). Returns false while the source is down.
 */
/*!
 * Camera thread (wait_frame), separate sessions: the leading lens reported
 * an exposure that moved (sep_ae_observe): the following lens's request
 * carries it from now on, AE and AWB off, at most every 100 ms.
 */
void
sep_ae_apply(xrt_plugin_stereo_camera *c)
{
	if (!c->sep_ae_due.load()) {
		return;
	}
	const int64_t now = clock_ns(CLOCK_MONOTONIC);
	if (now - c->sep_ae_last_ns < 100 * kNsPerMs) {
		return;
	}
	c->sep_ae_due.store(false);
	leia_scam_sep_ae a{};
	{
		std::lock_guard<std::mutex> lk(c->res_mu);
		a = c->sep_ae_now;
	}
	if (!a.have_exposure || !a.have_iso) {
		return; // nothing to carry: the follower keeps its own AE
	}
	std::lock_guard<std::mutex> lk(c->cam_mu);
	const int f = 1 - c->trk_eye.load(std::memory_order_relaxed); // the follower
	ACameraCaptureSession *ses = f == 0 ? c->session : c->session_r;
	ACaptureRequest *rq = f == 0 ? c->req : c->req_r;
	if (!c->sep_active.load() || ses == nullptr || rq == nullptr || c->device_failed.load()) {
		return;
	}
	const uint8_t ae_off = ACAMERA_CONTROL_AE_MODE_OFF;
	const int64_t dur_ns = 1000000000LL / std::max(1, c->sess_fps);
	const int64_t exp_ns = std::min(a.exposure_ns, dur_ns);
	ACaptureRequest_setEntry_u8(rq, ACAMERA_CONTROL_AE_MODE, 1, &ae_off);
	ACaptureRequest_setEntry_i64(rq, ACAMERA_SENSOR_EXPOSURE_TIME, 1, &exp_ns);
	ACaptureRequest_setEntry_i64(rq, ACAMERA_SENSOR_FRAME_DURATION, 1, &dur_ns);
	ACaptureRequest_setEntry_i32(rq, ACAMERA_SENSOR_SENSITIVITY, 1, &a.iso);
	if (a.have_gains && a.have_xform) {
		const uint8_t awb_off = ACAMERA_CONTROL_AWB_MODE_OFF;
		const uint8_t cc = ACAMERA_COLOR_CORRECTION_MODE_TRANSFORM_MATRIX;
		ACameraMetadata_rational x[9];
		for (int i = 0; i < 9; i++) {
			x[i].numerator = a.xform[2 * i];
			x[i].denominator = a.xform[2 * i + 1];
		}
		ACaptureRequest_setEntry_u8(rq, ACAMERA_CONTROL_AWB_MODE, 1, &awb_off);
		ACaptureRequest_setEntry_u8(rq, ACAMERA_COLOR_CORRECTION_MODE, 1, &cc);
		ACaptureRequest_setEntry_float(rq, ACAMERA_COLOR_CORRECTION_GAINS, 4, a.gains);
		ACaptureRequest_setEntry_rational(rq, ACAMERA_COLOR_CORRECTION_TRANSFORM, 9, x);
	}
	const camera_status_t st = ACameraCaptureSession_setRepeatingRequest(ses, &c->sep_cb[f], 1, &rq, nullptr);
	c->sep_ae_last_ns = now;
	std::lock_guard<std::mutex> rl(c->res_mu);
	if (st == ACAMERA_OK) {
		c->sep_ae_applied = a;
		c->sep_ae_updates++;
	} else {
		c->sep_ae_failed++;
	}
}

/*!
 * Camera thread, every 5 s while streaming: one INFO line with the route,
 * the R-L gap, pairs delivered / dropped, each lens's rate, and each eye's
 * mean centre Y / U / V (the exposure and white-balance mismatch).
 */
void
sep_status(xrt_plugin_stereo_camera *c, int64_t now)
{
	if (!c->desc.front || now - c->sep_status_ns < 5000 * kNsPerMs) {
		return;
	}
	const bool sep = c->sep_active.load();
	const double dt = c->sep_status_ns != 0 ? (double)(now - c->sep_status_ns) / 1e9 : 0.0;
	c->sep_status_ns = now;
	uint64_t imgs[2], unpaired, steps;
	int64_t gap, last_gap, per[2];
	double luma[2][3] = {};
	uint32_t ln;
	{
		std::lock_guard<std::mutex> lk(c->pair_mu);
		for (int e = 0; e < 2; e++) {
			imgs[e] = c->sep_imgs[e] - c->sep_status_imgs[e];
			c->sep_status_imgs[e] = c->sep_imgs[e];
			per[e] = c->sep_period[e];
		}
		// The 10 s pairing report resets these: a smaller sum means it did.
		const uint64_t un = c->unpaired[0] + c->unpaired[1] + c->relock_pair_drops;
		unpaired = un >= c->sep_status_unpaired ? un - c->sep_status_unpaired : un;
		c->sep_status_unpaired = un;
		gap = c->sep_follow.gap_ns;
		last_gap = c->sep_follow.last_gap_ns;
		steps = c->sep_follow.steps;
		ln = c->luma_n;
		for (int e = 0; e < 2; e++) {
			for (int k = 0; k < 3; k++) {
				luma[e][k] = ln > 0 ? c->luma_sum[e][k] / ln : 0.0;
				c->luma_sum[e][k] = 0.0;
			}
		}
		c->luma_n = 0;
	}
	const uint64_t p = c->pairs.load(), d = c->drops.load();
	const uint64_t pairs = p - c->sep_status_pairs, drops = d - c->sep_status_drops;
	c->sep_status_pairs = p;
	c->sep_status_drops = d;
	uint32_t upd = 0, fail = 0;
	leia_scam_sep_ae ae{};
	{
		std::lock_guard<std::mutex> lk(c->res_mu);
		upd = c->sep_ae_updates;
		fail = c->sep_ae_failed;
		c->sep_ae_updates = c->sep_ae_failed = 0;
		ae = c->sep_ae_applied;
	}
	if (dt <= 0.0) {
		return; // the first call opens the window
	}
	char lens[200];
	if (sep) {
		snprintf(lens, sizeof(lens), "L %.2f / R %.2f img/s (period %.3f / %.3f ms), R-L gap followed %.3f ms, last "
		         "pair %.3f ms, %llu step(s) this session",
		         (double)imgs[0] / dt, (double)imgs[1] / dt, (double)per[0] / 1e6, (double)per[1] / 1e6,
		         (double)gap / 1e6, (double)last_gap / 1e6, (unsigned long long)steps);
	} else {
		snprintf(lens, sizeof(lens), "L %.2f / R %.2f img/s, per-lens stamps from the logical camera's requests",
		         (double)imgs[0] / dt, (double)imgs[1] / dt);
	}
	SCAM_LOG_I("leia stereo camera (android): STATUS route %s: %.2f pairs/s (%llu), %llu dropped (latest-wins), %llu "
	           "unpaired/out-of-order; %s; centre Y/U/V L %.1f/%.1f/%.1f R %.1f/%.1f/%.1f (R/L luma %.3f, %u sample(s)); "
	           "exposure follow %s: %u update(s), %u failed, carries %.3f ms ISO %d",
	           sep ? "SEPARATE" : "LOGICAL", (double)pairs / dt, (unsigned long long)pairs, (unsigned long long)drops,
	           (unsigned long long)unpaired, lens, luma[0][0], luma[0][1], luma[0][2], luma[1][0], luma[1][1],
	           luma[1][2], luma[0][0] > 0.0 ? luma[1][0] / luma[0][0] : 0.0, ln,
	           !sep ? "n/a" : c->sep_follow_ok ? "ON" : "OFF", upd, fail,
	           ae.have_exposure ? (double)ae.exposure_ns / 1e6 : 0.0, ae.have_iso ? ae.iso : 0);
}

bool
supervise(xrt_plugin_stereo_camera *c, int64_t now, bool *out_gave_up)
{
	*out_gave_up = c->gave_up;
	if (c->gave_up) {
		return false;
	}
	const bool streaming = c->session != nullptr && !c->device_failed.load();
	const int64_t last = c->last_pair_ns.load();
	const bool stalled = streaming && ((last != 0 && now - last > kStallNs) ||
	                                   (last == 0 && c->opened_ns != 0 && now - c->opened_ns > 3 * kStallNs));
	if (streaming && !stalled) {
		c->down_since_ns = 0;
		c->backoff_ns = 0;
		if (c->early_fails != 0 && now - c->opened_ns >= kEarlyFailNs) {
			c->early_fails = 0; // this open held
		}
		if (c->fast_fps_strikes != 0 && c->sess_fps > 30 && c->sess_images.load() != 0) {
			c->fast_fps_strikes = 0; // the fast rate delivers
		}
		if (now - c->stats_ns >= 10000 * kNsPerMs) {
			const uint64_t p = c->pairs.load();
			const double fed = (double)c->trk_fed.load();
			SCAM_LOG_I("leia stereo camera (android): %.2f pairs/s, drops %llu, unpaired %llu, tracking in %llu fed "
			           "%llu (avg %.1f ms per feed)",
			           (double)(p - c->stats_pairs) * 1e9 / (double)(now - c->stats_ns),
			           (unsigned long long)c->drops.load(), (unsigned long long)c->singles.load(),
			           (unsigned long long)c->trk_in.load(), (unsigned long long)c->trk_fed.load(),
			           fed > 0 ? (double)c->trk_busy_ns.load() / fed / 1e6 : 0.0);
			if (c->delivery == kDeliveryGpu || c->gpu_sets.load() != 0) {
				uint32_t out = 0, live = 0;
				{
					std::lock_guard<std::mutex> lk(c->gpu_mu);
					out = c->gpu.taken_total;
					live = leia_scam_gpu_ledger_live_sets(&c->gpu);
				}
				SCAM_LOG_I("leia stereo camera (android): GPU frames: delivery %s, taken %llu, given back %llu, held "
				           "now %u of %u, refused %llu (budget / retired set; latest-wins drops), unknown releases "
				           "%llu, buffer sets opened %llu, alive %u",
				           c->delivery == kDeliveryGpu ? "GPU" : "CPU", (unsigned long long)c->gpu_taken.load(),
				           (unsigned long long)c->gpu_released.load(), out, c->gpu.max_out,
				           (unsigned long long)c->gpu_refused.load(), (unsigned long long)c->gpu_bad_release.load(),
				           (unsigned long long)c->gpu_sets.load(), live);
			}
			c->stats_ns = now;
			c->stats_pairs = p;
			report_pairing(c);
		}
		sep_status(c, now);
		check_still_watch(c);
		return true;
	}
	if (c->down_since_ns == 0) {
		c->down_since_ns = now;
		c->next_reopen_ns = now + kReopenFirstNs;
		c->backoff_ns = kReopenFirstNs;
		SCAM_LOG_W("leia stereo camera (android): source down (%s, device error %d); reopening",
		           stalled ? "no frames" : "device failed", c->device_error.load());
		// Lost before the first pair or within kEarlyFailNs of the open: the
		// open itself is failing (a provider that aborts on it reports exactly
		// this). Reopening into it again only crashes the HAL again, and every
		// crash also drops the tracking camera.
		const bool early = c->opened_ns != 0 && (last == 0 || now - c->opened_ns < kEarlyFailNs);
		// Is this loss evidence against the fast rate (fast_fps_why)? Only a
		// session that ran at it and delivered no image at all, with the
		// device still there or failed with an error, and only the second
		// such session in a row (fast_fps_strike). A DISCONNECTED device was
		// taken away (the tracking service or another client evicted the
		// pair, or the policy changed), and a loss after images flowed
		// happened to a rate that worked: neither changes the rate.
		const bool was_fast = c->sess_fps > 30 && c->session != nullptr;
		const bool no_images = c->sess_images.load() == 0;
		const bool disconnected = c->device_disconnected.load();
		if (was_fast && no_images && !disconnected && c->fast_fps_why == xrt_plugin_stereo_camera::fps_why::NONE) {
			// Charged to the rate's account, not to the device's: the reopen
			// (at the fast rate once more, then at 30) counts from zero.
			fast_fps_strike(c, stalled ? "no image while the device stayed up" : "device error before the first image",
			                 c->device_error.load());
			c->early_fails = 0;
		} else {
			c->early_fails = early ? c->early_fails + 1 : 0;
			if (was_fast) {
				SCAM_LOG_W("leia stereo camera (android): %s pair lost at %d fps (%s, device error %d, %llu "
				           "image(s) this session, %lld ms after the open): not evidence against the rate, the "
				           "reopen asks for %d fps again",
				           c->desc.front ? "front" : "rear", c->sess_fps,
				           disconnected ? "DISCONNECTED: evicted or disabled by policy"
				           : stalled    ? "stalled after images flowed"
				                        : "device error after images flowed",
				           c->device_error.load(), (unsigned long long)c->sess_images.load(),
				           (long long)((now - c->opened_ns) / kNsPerMs), c->sess_fps);
			}
		}
		std::lock_guard<std::mutex> lk(c->cam_mu);
		teardown_locked(c);
		handover_locked(c, false);
		if (c->early_fails >= kEarlyFailMax) {
			SCAM_LOG_W("leia stereo camera (android): camera %s lost within %lld ms of opening %d times in a row "
			           "(device error %d); not reopening it",
			           c->desc.logical_id, (long long)(kEarlyFailNs / kNsPerMs), c->early_fails,
			           c->device_error.load());
			c->gave_up = true;
			*out_gave_up = true;
			return false;
		}
	}
	if (now - c->down_since_ns > kGiveUpNs) {
		SCAM_LOG_W("leia stereo camera (android): source gone for %lld ms; giving up",
		           (long long)(kGiveUpNs / kNsPerMs));
		c->gave_up = true;
		*out_gave_up = true;
		return false;
	}
	// After a policy refusal, an access-priority or availability change is a
	// reason to try at once (the poll below stays as the fallback).
	const bool access_moved = g_access_gen.load() != c->access_gen_seen;
	const bool avail_moved = g_avail_gen.load() != c->avail_gen_seen;
	if (c->open_refused && (access_moved || avail_moved) && now < c->next_reopen_ns) {
		c->retry_trigger = access_moved ? "access-priorities callback" : "camera availability change";
		c->next_reopen_ns = now;
	} else if (now >= c->next_reopen_ns && c->open_refused) {
		c->retry_trigger = "poll (250 ms)";
	} else if (now >= c->next_reopen_ns) {
		c->retry_trigger = "watchdog back-off";
	}
	if (now >= c->next_reopen_ns && access_gate_holds(c)) {
		return false; // asked again on the next pass, at once (the ask itself waits)
	}
	if (now >= c->next_reopen_ns) {
		std::lock_guard<std::mutex> lk(c->cam_mu);
		c->reopens++;
		if (start_locked(c)) {
			SCAM_LOG_W("leia stereo camera (android): reopened (attempt %d)", c->reopens);
			c->down_since_ns = 0;
			return false; // frames resume shortly
		}
		// Retry at most every second for the first 10 s: right after the
		// consumer's app comes to the foreground the camera service refuses the
		// runtime ("disabled by policy" / "access restricted") until the
		// satellite inherits the while-in-use camera capability, which takes a
		// few seconds (measured 1.8-8 s on a Lume Pad 2). Back off further after.
		// A refused open no longer hands tracking over (start_locked), so it
		// costs a few ms: poll the refusal fast to catch the moment it lifts.
		const bool fast = now - c->down_since_ns < 10000 * kNsPerMs;
		const int64_t cap = fast ? kReopenFastMaxNs : kReopenMaxNs;
		c->backoff_ns = fast && c->open_refused ? kReopenRefusedNs : std::min(c->backoff_ns * 2, cap);
		c->next_reopen_ns = now + c->backoff_ns;
	}
	return false;
}


/*!
 * Camera thread: the restart the lens-phase lock asked for. Level (from
 * debug.dxr.leia.scam_phase_restart): "session" closes and recreates only the
 * capture session on the open device (the HAL reconfigures and restarts both
 * sensors' streaming; whether that re-rolls their phase is what the next
 * device run tests), "device" closes and re-opens the logical camera (the
 * sensors are powered down and up: a sure re-roll, ~2x the cost). On the
 * front pair a restart also stops the tracking feed for its duration (one
 * CNSDK predictor reset each, > 70 ms gap; the hand-over itself is kept), so
 * it is off there by default.
 */
void
phase_restart(xrt_plugin_stereo_camera *c)
{
	const int64_t t0 = clock_ns(CLOCK_MONOTONIC);
	bool ok;
	{
		std::lock_guard<std::mutex> lk(c->cam_mu);
		if (c->phase_device_level) {
			c->phase_restarting = true;
			ok = start_locked(c);
			c->phase_restarting = false;
		} else {
			ok = c->dev != nullptr && build_session_locked(c, c->cap_w, c->cap_h, false);
			if (ok) {
				phase_session_started(c, phase_start::RESTART);
			}
		}
	}
	c->last_pair_ns.store(clock_ns(CLOCK_MONOTONIC));
	c->phase_restarts_done.fetch_add(1);
	if (!ok) {
		c->device_failed = true; // the watchdog re-opens it (a fresh lock)
	}
	SCAM_LOG_W("leia stereo camera (android): lens phase: %s restart %s in %.1f ms", c->phase_device_level ? "device"
	                                                                                                           : "session",
	           ok ? "done" : "FAILED", (double)(clock_ns(CLOCK_MONOTONIC) - t0) / 1e6);
}

/*!
 * Camera thread: a start never holds frames for its lens-phase lock longer
 * than kPhaseHoldMaxNs. Past it the lock gives up (state UNKNOWN, no shift),
 * frames flow, and one WARN names why: no pair arrived at all, pairs but no
 * capture results (the logical-camera result callbacks never fired), or
 * results without both lenses' stamps.
 */
void
phase_check_hold(xrt_plugin_stereo_camera *c)
{
	const bool holding = c->phase_hold.load(std::memory_order_relaxed);
	if ((!holding && !c->phase_settling.load(std::memory_order_relaxed)) || c->phase_reopen_due.load()) {
		return;
	}
	const int64_t now = clock_ns(CLOCK_MONOTONIC);
	std::lock_guard<std::mutex> lk(c->res_mu);
	if (c->phase.state != LEIA_SCAM_PHASE_MEASURING || now - c->phase_t0 < kPhaseHoldMaxNs) {
		return;
	}
	const uint32_t held = c->phase_pairs_held.load();
	const char *why = held == 0                                ? "no pair arrived (the session delivers no frames)"
	                  : c->phase_results == 0                   ? "pairs but no capture results (no logical-camera "
	                                                              "result callbacks)"
	                  : c->phase.n < c->phase.cfg.samples        ? "results without both lenses' physical stamps"
	                                                             : "?";
	SCAM_LOG_W("leia stereo camera (android): lens phase: gave up after %.0f ms: %s (%u pair(s) %s, %u result(s), "
	           "%u gap sample(s)); frames flow unshifted",
	           (double)(now - c->phase_t0) / 1e6, why, held, holding ? "held" : "published meanwhile",
	           c->phase_results, c->phase.n);
	c->phase.state = LEIA_SCAM_PHASE_UNKNOWN;
	c->phase.shift = 0;
	c->phase_shift.store(0);
	c->phase_hold.store(false);
	c->phase_settling.store(false);
}

/*!
 * Spec v8 §9b: the capture session starts on the first wait_frame or
 * set_mode, not at open (a set_mode right after open then costs nothing).
 * A failed start hands over to the watchdog, exactly as a failed open did.
 */
void
ensure_started(xrt_plugin_stereo_camera *c)
{
	if (c->started) {
		return;
	}
	c->started = true;
	c->stream_start_ns = clock_ns(CLOCK_MONOTONIC);
	if (access_gate_holds(c)) {
		// Not an open failure: no attempt was made. The watchdog asks again on
		// every pass and opens when the answer moves (or the hold is spent).
		c->down_since_ns = clock_ns(CLOCK_MONOTONIC);
		c->backoff_ns = kReopenRefusedNs;
		c->next_reopen_ns = c->down_since_ns;
		c->stats_ns = c->down_since_ns;
		return;
	}
	bool ok;
	{
		std::lock_guard<std::mutex> lk(c->cam_mu);
		ok = start_locked(c);
	}
	if (!ok) {
		SCAM_LOG_W("leia stereo camera (android): open failed; the watchdog keeps retrying");
		c->down_since_ns = clock_ns(CLOCK_MONOTONIC);
		// A policy refusal is polled at the refusal cadence from the start (it
		// was the 500 ms first back-off), and retried at once on a trigger.
		c->backoff_ns = c->open_refused ? kReopenRefusedNs : kReopenFirstNs;
		c->next_reopen_ns = c->down_since_ns + c->backoff_ns;
	}
	c->stats_ns = clock_ns(CLOCK_MONOTONIC);
}
} // namespace

/*
 *
 * Slots.
 *
 */

extern "C" void
leia_stereo_camera_android_set_camera_access(int32_t (*fn)(uint32_t wait_ms))
{
	g_camera_access.store(fn);
}

extern "C" uint32_t
leia_stereo_camera_android_enumerate(struct xrt_plugin_instance *inst,
                                     uint32_t capacity,
                                     struct xrt_plugin_stereo_camera_info *out)
{
	(void)inst;
	dcfg_first(); // fix: the served record is known before the pairs are first listed
	std::lock_guard<std::mutex> lk(g_mu);
	scan_locked();
	refresh_user_calib_locked();
	// #505: nothing is listed while a factory block is still being read.
	const uint32_t count = any_pending_locked() ? 0u : (uint32_t)g_pairs.size();
	if (out == nullptr || capacity == 0) {
		return count;
	}
	const uint32_t sz = out[0].struct_size;
	if (sz == 0) {
		return count;
	}
	const uint32_t n = std::min(count, capacity);
	for (uint32_t i = 0; i < n; i++) {
		const pair_desc &p = g_pairs[i];
		xrt_plugin_stereo_camera_info info;
		memset(&info, 0, sizeof(info));
		info.struct_size = (uint32_t)sizeof(info);
		snprintf(info.display_name, sizeof(info.display_name), "%s", p.front ? "3D Camera" : "3D Camera, rear");
		snprintf(info.device_identity, sizeof(info.device_identity), "leia-android:%s:%016llx",
		         p.front ? "front" : "rear", (unsigned long long)p.block_hash);
		info.platform_device_hint[0] = '\0'; // the logical ids are hidden from apps: nothing to de-duplicate
		info.flags = 0;
		if (p.front) {
			info.flags |= XRT_PLUGIN_STEREO_CAMERA_USER_FACING | XRT_PLUGIN_STEREO_CAMERA_SHARED_WITH_EYE_TRACKING;
		}
		if (p.calibrated) {
			info.flags |= XRT_PLUGIN_STEREO_CAMERA_CALIBRATED;
		}
		info.eye_width = p.eye_w;
		info.eye_height = p.eye_h;
		info.max_frame_rate = p.measured_rate; // 0 until an open measured it
		info.native_format = XRT_PLUGIN_STEREO_CAMERA_FORMAT_NV12;
		// Runtime XR_DXR_stereo_camera v7: how the published frame is turned, so
		// a consumer does not add its own guess on top of our turn. Tablets keep
		// the sensor's 270 (front) / 90 (rear); a pair we turn upright reports 0.
		switch (leia_scam_frame_orientation_deg(p.have_sensor_orientation, p.sensor_orientation, p.rot)) {
		case 0: info.frame_orientation = XRT_PLUGIN_STEREO_CAMERA_FRAME_ORIENTATION_0; break;
		case 90: info.frame_orientation = XRT_PLUGIN_STEREO_CAMERA_FRAME_ORIENTATION_90; break;
		case 180: info.frame_orientation = XRT_PLUGIN_STEREO_CAMERA_FRAME_ORIENTATION_180; break;
		case 270: info.frame_orientation = XRT_PLUGIN_STEREO_CAMERA_FRAME_ORIENTATION_270; break;
		default: info.frame_orientation = XRT_PLUGIN_STEREO_CAMERA_FRAME_ORIENTATION_UNKNOWN; break;
		}
		auto *dst = reinterpret_cast<xrt_plugin_stereo_camera_info *>(reinterpret_cast<uint8_t *>(out) + (size_t)i * sz);
		memcpy(dst, &info, std::min<size_t>(sz, sizeof(info)));
		dst->struct_size = sz;
	}
	return count;
}

extern "C" xrt_result_t
leia_stereo_camera_android_get_calibration(struct xrt_plugin_instance *inst,
                                           uint32_t index,
                                           struct xrt_plugin_stereo_camera_calibration *out)
{
	(void)inst;
	dcfg_first();
	std::lock_guard<std::mutex> lk(g_mu);
	scan_locked();
	if (out == nullptr || index >= g_pairs.size() || any_pending_locked() || !g_pairs[index].calibrated) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	const pair_desc &p = g_pairs[index];
	leia_scam_stream_calib s = p.stream;
	if (left_is_sub(p) != s.left_is_sub) {
		// A forced swap: read the block in the other convention, so the halves
		// and R/T still agree exactly.
		leia_scam_factory_calib f = oriented_factory(p);
		leia_scam_factory_swap_convention(&f);
		leia_scam_stream_calib alt;
		leia_scam_stream_calib_from_factory(&f, p.array_w, p.array_h, p.cap_w, p.cap_h, p.crop_w, p.crop_h, p.rot,
		                                    &alt);
		s = alt;
	}
	const uint32_t sz = out->struct_size;
	xrt_plugin_stereo_camera_calibration c;
	memset(&c, 0, sizeof(c));
	c.struct_size = (uint32_t)sizeof(c);
	c.image_width = s.width;
	c.image_height = s.height;
	for (int e = 0; e < 2; e++) {
		for (int k = 0; k < 4; k++) {
			c.k[e][k] = s.k[e][k];
		}
		for (int k = 0; k < 8; k++) {
			c.distortion[e][k] = s.d[e][k];
		}
	}
	c.distortion_model = XRT_PLUGIN_STEREO_CAMERA_DISTORTION_RADTAN8;
	for (int i = 0; i < 3; i++) {
		for (int j = 0; j < 3; j++) {
			c.rotation_right_from_left[i][j] = s.R_rl[i][j];
		}
		c.translation_right_from_left_mm[i] = s.T_rl_mm[i];
	}
#ifdef XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_CALIB_SOURCE
	// FACTORY = the EEPROM block, MEASURED = a served record / the calibration app's record.
	c.source = p.calib_source;
#endif
	memcpy(out, &c, std::min<size_t>(sz, sizeof(c)));
	out->struct_size = sz;
	return XRT_SUCCESS;
}

extern "C" uint32_t
leia_stereo_camera_android_get_calibration_generation(struct xrt_plugin_instance *inst, uint32_t index)
{
	(void)inst;
	// Lock-free on purpose: the runtime polls it from the camera thread while a
	// display-config read may hold the plug-in's locks.
	return index < kMaxPairs ? g_calib_gen_pub[index].load(std::memory_order_acquire) : 0u;
}

extern "C" xrt_result_t
leia_stereo_camera_android_open(struct xrt_plugin_instance *inst,
                                uint32_t index,
                                struct xrt_plugin_stereo_camera **out_cam)
{
	(void)inst;
	if (out_cam == nullptr) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	dcfg_first();
	auto *c = new xrt_plugin_stereo_camera();
	{
		std::lock_guard<std::mutex> lk(g_mu);
		scan_locked();
		if (index >= g_pairs.size() || any_pending_locked()) {
			delete c;
			return XRT_ERROR_FEATURE_NOT_SUPPORTED;
		}
		c->desc = g_pairs[index];
	}
	// The fallback for a missed (or never sent) DISPLAY_CONFIG_CHANGED: re-read
	// the display config on every open, off this thread; a changed record moves
	// the pair's calibration generation, which the runtime polls.
	dcfg_request("camera open");
	c->lsub = left_is_sub(c->desc);
	log_calibration_in_use(c->desc, c->lsub);
	c->w = c->desc.eye_w;
	c->h = c->desc.eye_h;
	c->crop_w = c->desc.crop_w;
	c->crop_h = c->desc.crop_h;
	c->rot = c->desc.rot;
	c->cap_w = c->desc.cap_w;
	c->cap_h = c->desc.cap_h;
	c->mode_index = 0;
	c->cmd_focus_d = c->desc.default_focus_d;
	// Every camera opens in CPU delivery (spec v9 §9c); the budget is fixed for the open.
	leia_scam_gpu_ledger_init(&c->gpu, gpu_offered(c->desc.front) ? gpu_cfg().max_out : 0);
	snprintf(c->left_id, sizeof(c->left_id), "%s", c->lsub ? c->desc.sub_id : c->desc.main_id);
	snprintf(c->sep_right_id, sizeof(c->sep_right_id), "%s", c->lsub ? c->desc.main_id : c->desc.sub_id);
#ifdef LEIA_SCAM_V8
	for (int e = 0; e < 2; e++) {
		c->sep_cb[e].context = c;
		c->sep_cb[e].onCaptureCompleted = e == 0 ? on_sep_completed_l : on_sep_completed_r;
	}
	/*
	 * Separate sessions (leia_scam_separate.h): a front pair whose sync is not
	 * CALIBRATED, CPU delivery, no JPEG still outputs. Default on;
	 * debug.dxr.leia.scam_front_separate=0 keeps the logical camera.
	 */
	c->sep_cfg = c->desc.front && c->desc.sync_type != kSensorSyncCalibrated && c->desc.still_out < 0 &&
	             prop_bool("debug.dxr.leia.scam_front_separate", true);
	if (c->sep_cfg) {
		c->sep_follow_cfg = prop_bool("debug.dxr.leia.scam_front_separate_follow", true);
		// The follower is the lens that does not feed the tracker (pick_tracking_lens, below):
		// both lenses are checked, either may end up following.
		c->sep_follow_ok = c->sep_follow_cfg && lens_has_manual(c->desc.main_id) && lens_has_manual(c->desc.sub_id);
		SCAM_LOG_W("leia stereo camera (android): front pair %s: SEPARATE SESSIONS (lens %s left, %s right, each a "
		           "camera of its own; debug.dxr.leia.scam_front_separate=0 = the logical camera); exposure "
		           "following %s",
		           c->desc.logical_id, c->left_id, c->sep_right_id,
		           c->sep_follow_ok    ? "ON (the non-tracking lens carries the tracking lens's exposure, ISO, gains)"
		           : c->sep_follow_cfg ? "OFF: a lens lists no MANUAL_SENSOR + MANUAL_POST_PROCESSING"
		                               : "OFF (debug.dxr.leia.scam_front_separate_follow=0)");
	}
	c->cap_cb.context = c;
	c->cap_cb.onLogicalCameraCaptureCompleted = on_capture_completed;
	c->cap_cb.onLogicalCameraCaptureFailed = on_capture_failed;
	c->still_cb = c->cap_cb;
	c->still_cb.onLogicalCameraCaptureCompleted = on_still_capture_completed;
#endif
	{
		// Lens phase lock (docs/android-stereo-camera.md, "Lens phase").
		auto num = [](const char *name, double dflt) {
			const std::string v = prop_str(name, "");
			return v.empty() ? dflt : atof(v.c_str());
		};
		leia_scam_phase_cfg pc{};
		pc.samples = (uint32_t)std::max(1.0, std::min(32.0, num("debug.dxr.leia.scam_phase_samples", 12)));
		pc.threshold_ns = (int64_t)(std::max(0.0, num("debug.dxr.leia.scam_phase_max_ms", 3.0)) * 1e6);
		pc.max_reopens = (uint32_t)std::max(0.0, std::min(16.0, num("debug.dxr.leia.scam_phase_restarts", 4)));
		pc.repair = prop_bool("debug.dxr.leia.scam_phase_repair", true);
		pc.reopen = c->desc.front ? prop_bool("debug.dxr.leia.scam_phase_restart_front", false)
		                          : prop_bool("debug.dxr.leia.scam_phase_restart_rear", true);
		// The rear pair's JPEG stills take both eyes from one request: lock on the raw gap.
		pc.judge_raw_gap = c->desc.still_out >= 0;
		c->phase_cfg = pc;
		// Rear default: device (measured 236-294 ms per restart vs 417-420 ms for a
		// session restart; both re-roll the phase). Front: session (a device
		// restart there also waits for the tracking lens to be free).
		c->phase_device_level = prop_str("debug.dxr.leia.scam_phase_restart", c->desc.front ? "session" : "device") ==
		                        "device";
#ifdef LEIA_SCAM_V8
		c->phase_enabled = prop_bool("debug.dxr.leia.scam_phase", true);
		c->phase_relock = prop_bool("debug.dxr.leia.scam_phase_relock", true);
		c->phase_copy_pin = prop_bool("debug.dxr.leia.scam_phase_copy_pin", true);
		{
			leia_scam_follow_cfg fc{};
			fc.follow = c->phase_relock;
			fc.copy_pin = c->phase_copy_pin;
			fc.sync_calibrated = c->desc.sync_type == kSensorSyncCalibrated;
			/*
			 * Phase 2 (front pair whose lenses are not calibrated in sync, a
			 * camera clock comparable with the gyroscope's): the capture-gap
			 * estimate drives the pairing while the per-lens stamps are
			 * copies, and the shift ranges over +-scam_phase_max_shift frames.
			 * The rear pair and a calibrated pair keep phase 1 exactly.
			 */
			const bool qualifies = c->desc.front && !fc.sync_calibrated;
			const int32_t tsrc = qualifies ? lens_timestamp_source(c->desc.main_id) : -1;
			const bool realtime = tsrc == ACAMERA_SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME;
			c->gyro_clock_ok = qualifies && realtime;
			c->gap_est_cfg = qualifies && realtime && prop_bool("debug.dxr.leia.scam_phase_gap_estimate", true);
			c->frame_motion_cfg = qualifies && prop_bool("debug.dxr.leia.scam_frame_motion", true);
			c->pair_ordinal_cfg = prop_bool("debug.dxr.leia.scam_pair_ordinal", true);
			c->trk_gap_correct = qualifies && prop_bool("debug.dxr.leia.scam_track_gap_correct", true);
			c->phase_max_shift =
			    qualifies ? std::max(1, std::min(LEIA_SCAM_RELOCK_MAX_SHIFT_LIMIT,
			                                     atoi(prop_str("debug.dxr.leia.scam_phase_max_shift", "3").c_str())))
			              : 1;
			fc.use_estimate = c->gap_est_cfg;
			fc.max_shift = c->phase_max_shift;
			c->phase_cfg.max_shift = c->phase_max_shift;
			leia_scam_follow_init(&c->follow, &fc);
			if (qualifies) {
				const int assumed = strcmp(c->desc.lens_a, c->left_id) == 0 ? 0 : 1;
				leia_scam_owner_init(&c->owner, c->desc.lens_a[0] != '\0' ? assumed : -1);
				SCAM_LOG_W("leia stereo camera (android): phase 2: capture-gap estimate %s (timestamp source %s), "
				           "pairing bound +-%d frame(s) (scam_phase_max_shift; %d pending image(s) per eye), "
				           "ordinal pairing %s, tracking-stamp gap correction %s, frame motion %s; shared stamp "
				           "assumed on the %s eye's lens until observed",
				           c->gap_est_cfg ? "ON"
				           : !realtime    ? "OFF: the camera clock is not the gyroscope's"
				                          : "OFF (debug.dxr.leia.scam_phase_gap_estimate=0)",
				           tsrc == ACAMERA_SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME ? "REALTIME"
				           : tsrc < 0                                            ? "not listed"
				                                                                 : "UNKNOWN",
				           c->phase_max_shift, c->phase_max_shift > 1 ? c->phase_max_shift + 2 : (int)kPendingPerEye,
				           c->pair_ordinal_cfg ? "on" : "off", c->trk_gap_correct ? "on" : "off",
				           c->frame_motion_cfg ? "on" : "off", assumed == 0 ? "left" : "right");
			}
		}
		c->early_preview = prop_bool("debug.dxr.leia.scam_early_preview", true);
		{
			const std::string r = prop_str("debug.dxr.leia.scam_still_rephase", "repair");
			c->still_rephase = r == "off" ? 0 : r == "restart" ? 2 : 1;
			c->still_wb_stream = prop_str("debug.dxr.leia.scam_still_wb", "stream") != "auto";
			c->still_retries = std::max(0, std::min(5, atoi(prop_str("debug.dxr.leia.scam_still_retries", "2").c_str())));
			c->still_preroll = std::max(0, std::min(4, atoi(prop_str("debug.dxr.leia.scam_still_preroll", "0").c_str())));
		}
#else
		c->phase_enabled = false; // pre-v8 builds register no per-lens result callbacks
#endif
	}
	{
		const std::string t = prop_str("debug.dxr.leia.scam_pair_tol_ms", "");
		const double v = t.empty() ? -1.0 : atof(t.c_str());
		c->pair_tol_cfg_ns = v > 0.0 && v < 100.0 ? (int64_t)(v * 1e6) : kPairTolDefaultNs;
	}
	if (c->desc.front) {
		c->fast_fps = pick_front_fps(c->desc, &c->fast_fps_listed, &c->fast_fps_forced);
	} else {
		pick_rear_fps(c);
	}
	c->track = c->desc.front && prop_bool("debug.dxr.leia.scam_track", true);
	{
		// physical (default) | image | raw (= image, and no stopgap shift) | mid (old name of the default).
		const std::string st = prop_str("debug.dxr.leia.scam_track_stamp", "physical");
		c->trk_stamp_mid = st != "raw";
		c->trk_stamp_phys = st != "raw" && st != "image";
		const std::string w = prop_str("debug.dxr.leia.scam_track_stamp_wait_ms", "");
		const double v = w.empty() ? -1.0 : atof(w.c_str());
		c->trk_wait_auto = !(v >= 0.0 && v <= 50.0);
		c->trk_wait_ns = c->trk_wait_auto ? kTrackWaitDefaultNs : (int64_t)(v * 1e6);
	}
	{
		const std::string a = prop_str("debug.dxr.leia.scam_track_assumed_ms", "");
		const double v = a.empty() ? -1.0 : atof(a.c_str());
		c->trk_assumed_ns = v >= 0.0 && v < 50.0 ? (int64_t)(v * 1e6) : kTrackAssumedOffsetNs;
	}

	if (c->track) {
		// The intrinsics of the lens fed to this process's cores once tracking is
		// handed over (start_locked, right before the camera is taken from the
		// tracking service).
		// The main lens's capture, then crop_track_from_eye's centre 4:3 region
		// scaled to 640x480. With a 4:3 capture that is the whole array, i.e.
		// the tracking service's own 640x480 intrinsics.
		pick_tracking_lens(c);
		c->trk_thread = std::thread(tracking_feeder, c);
	}

	// Spec v8 §9b: the capture session is configured lazily, on the first
	// wait_frame or set_mode (ensure_started), so a set_mode right after open
	// opens straight into the wanted mode.
	c->stats_ns = clock_ns(CLOCK_MONOTONIC);
	*out_cam = c;
	return XRT_SUCCESS;
}

extern "C" uint32_t
leia_stereo_camera_android_wait_frame(struct xrt_plugin_stereo_camera *c,
                                      int64_t timeout_ns,
                                      struct xrt_plugin_stereo_camera_frame *out)
{
	if (c == nullptr || out == nullptr) {
		return XRT_PLUGIN_STEREO_CAMERA_WAIT_ERROR;
	}
	ensure_started(c);
	const int64_t deadline = clock_ns(CLOCK_MONOTONIC) + std::max<int64_t>(timeout_ns, 0);
	const int64_t entered = clock_ns(CLOCK_MONOTONIC);
	for (;;) {
		if (c->gpu_reap_due.load()) {
			reap_gpu_sets(c); // a release made a retired set dead: free its readers here, not on the releasing thread
		}
		// Early preview: a pair that is ready goes out before a restart the
		// lock asked for is carried out (the restart is this thread's next
		// call): the few pairs between a start's first one and the lock's
		// verdict are the whole point of publishing early, and a caller that
		// came back late for them would otherwise find the restart first.
		bool ready_first = false;
		if (c->early_preview && c->phase_reopen_due.load()) {
			std::lock_guard<std::mutex> lk(c->pair_mu);
			ready_first = c->ready >= 0 || c->gpu_ready.valid;
		}
		if (!ready_first && c->phase_reopen_due.exchange(false)) {
			phase_restart(c);
		}
		phase_check_hold(c);
		const int64_t now = clock_ns(CLOCK_MONOTONIC);
		bool gave_up = false;
		const bool up = supervise(c, now, &gave_up);
		sep_ae_apply(c);
		if (gave_up) {
			c->consumer_waiting.store(false);
			return XRT_PLUGIN_STEREO_CAMERA_WAIT_ERROR; // supervise logged why, once
		}
		{
			std::unique_lock<std::mutex> lk(c->pair_mu);
			if (c->gpu_ready.valid) {
				// GPU delivery (spec v9 §9c): no pixels; the runtime takes the
				// buffers with take_gpu_frame before release_frame.
				drop_gpu_pair(c->gpu_held); // the runtime always takes or releases first; be safe
				c->held = -1;
				c->gpu_held = c->gpu_ready;
				c->gpu_ready = gpu_pair{};
				c->pair_unfetched.store(false);
				c->consumer_waiting.store(false);
				const gpu_pair &p = c->gpu_held;
				if (!c->first_handoff_logged.exchange(true)) {
					const int64_t t = clock_ns(CLOCK_MONOTONIC);
					SCAM_LOG_W("leia stereo camera (android): first pair handed to the runtime %.1f ms after it was "
					           "published (pair %llu, GPU delivery; this wait_frame call began %.1f ms ago)",
					           (double)(t - c->first_pair_ns.load()) / 1e6, (unsigned long long)p.seq,
					           (double)(t - entered) / 1e6);
				}
				const int64_t t_mono = p.ts_boot - boot_minus_mono_ns();
				leia_scam_skew_push(&c->lat_handoff, clock_ns(CLOCK_MONOTONIC) - t_mono);
				c->held_meta = true;
				c->held_unlocked = p.unlocked;
				c->held_ts_boot = p.ts_boot;
				c->held_eye_ts_boot[0] = p.eye_ts_boot[0];
				c->held_eye_ts_boot[1] = p.eye_ts_boot[1];
				memset(out, 0, sizeof(*out));
				out->sequence = p.seq;
				out->time_ns = t_mono;
				out->time_is_exposure = true;
				// The side-by-side extent CPU delivery would pack (after crop + turn).
				out->width = 2 * p.eye_w;
				out->height = p.eye_h;
				out->format = kFormatGpuPair; // planes NULL, pitches 0
				return XRT_PLUGIN_STEREO_CAMERA_WAIT_OK;
			}
			if (c->ready >= 0) {
				if (c->held >= 0) {
					c->held = -1; // the runtime always releases first; be safe
				}
				c->held = c->ready;
				c->ready = -1;
				c->pair_unfetched.store(false);
				c->consumer_waiting.store(false);
				c->held_meta = false;
				const sbs_buf &b = c->bufs[c->held];
				if (!c->first_handoff_logged.exchange(true)) {
					const int64_t t = clock_ns(CLOCK_MONOTONIC);
					SCAM_LOG_W("leia stereo camera (android): first pair handed to the runtime %.1f ms after it was "
					           "published (pair %llu; this wait_frame call began %.1f ms ago)",
					           (double)(t - c->first_pair_ns.load()) / 1e6, (unsigned long long)b.seq,
					           (double)(t - entered) / 1e6);
				}
				leia_scam_skew_push(&c->lat_handoff, clock_ns(CLOCK_MONOTONIC) - b.time_mono_ns);
				memset(out, 0, sizeof(*out));
				out->sequence = b.seq;
				out->time_ns = b.time_mono_ns;
				out->time_is_exposure = true; // sensor start-of-exposure, BOOTTIME -> MONOTONIC
				// The buffer's own size: after a mode switch the next buffer may
				// still be of the previous mode (the runtime sizes from the frame).
				out->width = 2 * b.eye_w;
				out->height = b.eye_h;
				out->format = XRT_PLUGIN_STEREO_CAMERA_FORMAT_NV12;
				out->planes[0] = b.data.data();
				out->planes[1] = b.data.data() + (size_t)2 * b.eye_w * b.eye_h;
				out->pitches[0] = 2 * b.eye_w;
				out->pitches[1] = 2 * b.eye_w;
				return XRT_PLUGIN_STEREO_CAMERA_WAIT_OK;
			}
			if (now >= deadline) {
				c->consumer_waiting.store(false);
				return up ? XRT_PLUGIN_STEREO_CAMERA_WAIT_TIMEOUT : XRT_PLUGIN_STEREO_CAMERA_WAIT_SUSPENDED;
			}
			if (c->gate.hold_start_ns != 0) {
				continue; // holding for camera access: the ask (kAccessWaitMs) paces this loop
			}
			const int64_t step = std::min<int64_t>(deadline - now, 100 * kNsPerMs);
			c->consumer_waiting.store(true);
			c->cv.wait_for(lk, std::chrono::nanoseconds(step));
		}
	}
}

extern "C" void
leia_stereo_camera_android_release_frame(struct xrt_plugin_stereo_camera *c)
{
	if (c == nullptr) {
		return;
	}
	std::lock_guard<std::mutex> lk(c->pair_mu);
	c->held = -1;
	c->held_meta = false;
	// A GPU frame the runtime did not take goes back to the source now.
	drop_gpu_pair(c->gpu_held);
}

extern "C" void
leia_stereo_camera_android_close(struct xrt_plugin_stereo_camera *c)
{
	if (c == nullptr) {
		return;
	}
	c->closing = true;
	{
		std::lock_guard<std::mutex> lk(c->pair_mu);
		c->still_cv.notify_all();
	}
	if (c->still_thread.joinable()) {
		c->still_thread.join(); // bounded: it sees closing within 100 ms (or finishes a decode)
	}
	const int64_t t0 = clock_ns(CLOCK_MONOTONIC);
	{
		std::lock_guard<std::mutex> lk(c->cam_mu);
		teardown_locked(c); // retires the installed buffer set, frees every dead one
	}
	{
		// The runtime gives back every taken frame before close (§9c). Should one
		// still be out, its images go back now (the device is closed, so nothing
		// writes them again), so the sets die and their readers can be freed.
		uint32_t n = 0;
		{
			std::lock_guard<std::mutex> lk(c->gpu_mu);
			void *img[2];
			while (leia_scam_gpu_ledger_pop_frame(&c->gpu, img)) {
				for (void *i : img) {
					if (i != nullptr) {
						AImage_delete((AImage *)i);
					}
				}
				n++;
			}
		}
		if (n != 0) {
			SCAM_LOG_W("leia stereo camera (android): close with %u GPU frame(s) the runtime never gave back; "
			           "returned to the source now",
			           n);
		}
		reap_gpu_sets(c);
	}
	const int64_t t1 = clock_ns(CLOCK_MONOTONIC);
	if (c->trk_thread.joinable()) {
		c->trk_quit = true;
		c->trk_cv.notify_all();
		c->trk_thread.join();
	}
	{
		std::lock_guard<std::mutex> lk(c->cam_mu);
		handover_locked(c, false);
	}
	const int64_t t2 = clock_ns(CLOCK_MONOTONIC);
	SCAM_LOG_W("leia stereo camera (android): closed %s pair after %llu pairs (camera close %.1f ms, tracking "
	           "hand-back %.1f ms)",
	           c->desc.front ? "front" : "rear", (unsigned long long)c->pairs.load(), (double)(t1 - t0) / 1e6,
	           (double)(t2 - t1) / 1e6);
	{
		std::lock_guard<std::mutex> lk(c->rec_mu);
		leia_scam_rec_close(c->rec, "camera closed");
		c->rec = nullptr;
	}
	leia_scam_gap_engine_destroy(c->gap);
	c->gap = nullptr;
	delete c;
}

/*
 *
 * Spec v8 slots (XR_DXR_stereo_camera §5.5-§5.7, §9b). Each group only when
 * the runtime headers announce it.
 *
 */

#ifdef XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_MODES
static_assert(LEIA_SCAM_MODE_STREAM == XRT_PLUGIN_STEREO_CAMERA_MODE_STREAM, "mode bits");
static_assert(LEIA_SCAM_MODE_STILL == XRT_PLUGIN_STEREO_CAMERA_MODE_STILL, "mode bits");

namespace {

//! The listed rate of @p m: the measured rate of its capture, else 0 (never the HAL's claimed 30).
float
mode_rate(const pair_desc &p, const leia_scam_mode &m)
{
	switch (m.source) {
	case LEIA_SCAM_SRC_DEFAULT_CAPTURE: return p.measured_rate;
	case LEIA_SCAM_SRC_OWN_CAPTURE: return p.measured_own_rate;
	default: return 0.0f;
	}
}

} // namespace

extern "C" uint32_t
leia_stereo_camera_android_enumerate_modes(struct xrt_plugin_instance *inst,
                                           uint32_t index,
                                           uint32_t capacity,
                                           struct xrt_plugin_stereo_camera_mode *out)
{
	(void)inst;
	std::lock_guard<std::mutex> lk(g_mu);
	scan_locked();
	if (any_pending_locked() || index >= g_pairs.size()) {
		return 0;
	}
	const pair_desc &p = g_pairs[index];
	for (uint32_t i = 0; out != nullptr && i < p.n_modes && i < capacity; i++) {
		xrt_plugin_stereo_camera_mode m;
		memset(&m, 0, sizeof(m));
		m.struct_size = (uint32_t)sizeof(m);
		m.eye_width = p.modes[i].eye_w;
		m.eye_height = p.modes[i].eye_h;
		m.max_frame_rate = mode_rate(p, p.modes[i]);
		m.flags = p.modes[i].flags;
		const uint32_t sz = out[i].struct_size;
		memcpy(&out[i], &m, std::min<size_t>(sz, sizeof(m))); // never past struct_size
		out[i].struct_size = sz;
	}
	return p.n_modes;
}

/*!
 * Reconfigure the open camera to mode @p mode_index. A cut of the running
 * capture (mode 0 <-> 1280x960, 1920x1080 <-> 1920x1440) only changes the crop:
 * no frame and no tracking frame is lost. Another capture (rear only) is a
 * session reconfigure on the open device: stage 0 measured 86-124 ms to
 * configure plus ~85 ms to the first frame, inside the contract's 500 ms. The
 * front pair lists no mode that needs one. A failure rebuilds the previous
 * capture; if even that fails the watchdog re-opens it.
 */
extern "C" xrt_result_t
leia_stereo_camera_android_set_mode(struct xrt_plugin_stereo_camera *c, uint32_t mode_index)
{
	if (c == nullptr || mode_index >= c->desc.n_modes ||
	    (c->desc.modes[mode_index].flags & LEIA_SCAM_MODE_STREAM) == 0) {
		return XRT_ERROR_INPUT_UNSUPPORTED;
	}
	const leia_scam_mode &m = c->desc.modes[mode_index];
	if (mode_index == c->mode_index) {
		return XRT_SUCCESS;
	}
	auto set_geom = [c](const leia_scam_eye_geom &g, uint32_t idx) {
		std::lock_guard<std::mutex> lk(c->pair_mu);
		c->cap_w = g.cap_w;
		c->cap_h = g.cap_h;
		c->crop_w = g.crop_w;
		c->crop_h = g.crop_h;
		c->rot = g.rot;
		leia_scam_eye_size(&g, &c->w, &c->h);
		c->mode_index = idx;
		c->rate_n = 0; // the rate window restarts with the capture
	};
	const leia_scam_eye_geom old{c->cap_w, c->cap_h, c->crop_w, c->crop_h, c->rot};
	const uint32_t old_index = c->mode_index;
	const bool same_capture = m.geom.cap_w == c->cap_w && m.geom.cap_h == c->cap_h;
	std::lock_guard<std::mutex> lk(c->cam_mu);
	// GPU delivery: a mode switch always moves the buffer set (spec v9 §9c), so
	// even a new crop of the running capture builds a new session.
	if ((same_capture && c->delivery != kDeliveryGpu) || !c->started || c->session == nullptr) {
		// A new crop of the running capture, or not streaming yet: the next
		// start (lazy, or the watchdog's) builds the session in this mode.
		set_geom(m.geom, mode_index);
		SCAM_LOG_W("leia stereo camera (android): %s pair mode %u = %ux%u per eye (%s)",
		           c->desc.front ? "front" : "rear", mode_index, m.eye_w, m.eye_h,
		           same_capture ? "same capture, new crop: no frame lost" : "before the session starts");
		return XRT_SUCCESS;
	}
	const int64_t t0 = clock_ns(CLOCK_MONOTONIC);
	set_geom(m.geom, mode_index);
	if (build_session_locked(c, m.geom.cap_w, m.geom.cap_h, false)) {
		// A new session re-rolls the lens phase: measure and re-pair again,
		// without a restart or a hold (the switch must stay within 500 ms).
		phase_session_started(c, phase_start::MODE);
		c->last_pair_ns.store(clock_ns(CLOCK_MONOTONIC)); // the watchdog counts from the switch
		SCAM_LOG_W("leia stereo camera (android): %s pair mode %u = %ux%u per eye: session reconfigured to %ux%u "
		           "YUV per lens in %.1f ms (frames resume after the HAL's first-frame latency)",
		           c->desc.front ? "front" : "rear", mode_index, m.eye_w, m.eye_h, m.geom.cap_w, m.geom.cap_h,
		           (double)(clock_ns(CLOCK_MONOTONIC) - t0) / 1e6);
		return XRT_SUCCESS;
	}
	set_geom(old, old_index);
	if (!build_session_locked(c, old.cap_w, old.cap_h, false)) {
		c->device_failed = true; // the watchdog re-opens it in the old mode
	} else {
		phase_session_started(c, phase_start::MODE);
	}
	c->last_pair_ns.store(clock_ns(CLOCK_MONOTONIC));
	SCAM_LOG_W("leia stereo camera (android): %s pair mode %u (%ux%u per lens) failed; staying in mode %u",
	           c->desc.front ? "front" : "rear", mode_index, m.geom.cap_w, m.geom.cap_h, old_index);
	return XRT_ERROR_STEREO_CAMERA_BUSY;
}
#endif // XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_MODES

#ifdef LEIA_SCAM_V8
namespace {

//! Our capture state as the runtime's struct, within @p out's struct_size.
void
put_capture_result(const leia_scam_capture_state &s, struct xrt_plugin_stereo_camera_capture_result *out)
{
	xrt_plugin_stereo_camera_capture_result r;
	memset(&r, 0, sizeof(r));
	r.struct_size = (uint32_t)sizeof(r);
	r.valid_fields = s.valid_fields;
	r.focus_distance_diopters = s.focus_distance_diopters;
	r.focus_state = s.focus_state;
	r.exposure_time_ns = s.exposure_time_ns;
	r.sensitivity_iso = s.sensitivity_iso;
	r.eye_time_ns[0] = s.eye_time_ns[0];
	r.eye_time_ns[1] = s.eye_time_ns[1];
	const uint32_t sz = out->struct_size;
	memcpy(out, &r, std::min<size_t>(sz, sizeof(r)));
	out->struct_size = sz;
}

} // namespace
#endif

#ifdef XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_CONTROLS
static_assert(LEIA_SCAM_CTL_FOCUS_MODE == XRT_PLUGIN_STEREO_CAMERA_CONTROL_FOCUS_MODE, "control bits");
static_assert(LEIA_SCAM_CTL_FOCUS_DISTANCE == XRT_PLUGIN_STEREO_CAMERA_CONTROL_FOCUS_DISTANCE, "control bits");
static_assert(LEIA_SCAM_CTL_METERING_POINT == XRT_PLUGIN_STEREO_CAMERA_CONTROL_METERING_POINT, "control bits");
static_assert(LEIA_SCAM_CTL_EXPOSURE_COMPENSATION == XRT_PLUGIN_STEREO_CAMERA_CONTROL_EXPOSURE_COMPENSATION,
              "control bits");
static_assert((int)LEIA_SCAM_FOCUS_CONTINUOUS_AUTO == (int)XRT_PLUGIN_STEREO_CAMERA_FOCUS_CONTINUOUS_AUTO, "focus modes");
static_assert((int)LEIA_SCAM_FOCUS_AUTO_ONCE == (int)XRT_PLUGIN_STEREO_CAMERA_FOCUS_AUTO_ONCE, "focus modes");
static_assert((int)LEIA_SCAM_FOCUS_MANUAL == (int)XRT_PLUGIN_STEREO_CAMERA_FOCUS_MANUAL, "focus modes");
static_assert((int)LEIA_SCAM_FOCUS_LOCKED == (int)XRT_PLUGIN_STEREO_CAMERA_FOCUS_LOCKED, "focus modes");
static_assert(LEIA_SCAM_RES_FOCUS_DISTANCE == XRT_PLUGIN_STEREO_CAMERA_RESULT_FOCUS_DISTANCE, "result bits");
static_assert(LEIA_SCAM_RES_FOCUS_STATE == XRT_PLUGIN_STEREO_CAMERA_RESULT_FOCUS_STATE, "result bits");
static_assert(LEIA_SCAM_RES_EXPOSURE_TIME == XRT_PLUGIN_STEREO_CAMERA_RESULT_EXPOSURE_TIME, "result bits");
static_assert(LEIA_SCAM_RES_SENSITIVITY == XRT_PLUGIN_STEREO_CAMERA_RESULT_SENSITIVITY, "result bits");
static_assert(LEIA_SCAM_RES_EYE_TIMES == XRT_PLUGIN_STEREO_CAMERA_RESULT_EYE_TIMES, "result bits");
static_assert((int)LEIA_SCAM_FOCUS_STATE_FIXED == (int)XRT_PLUGIN_STEREO_CAMERA_FOCUS_STATE_FIXED, "focus states");
static_assert((int)LEIA_SCAM_FOCUS_STATE_FAILED == (int)XRT_PLUGIN_STEREO_CAMERA_FOCUS_STATE_FAILED, "focus states");


extern "C" xrt_result_t
leia_stereo_camera_android_get_control_caps(struct xrt_plugin_instance *inst,
                                            uint32_t index,
                                            struct xrt_plugin_stereo_camera_control_caps *out)
{
	(void)inst;
	std::lock_guard<std::mutex> lk(g_mu);
	scan_locked();
	if (out == nullptr || any_pending_locked() || index >= g_pairs.size()) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	const leia_scam_control_caps &cc = g_pairs[index].ctl_caps;
	xrt_plugin_stereo_camera_control_caps c;
	memset(&c, 0, sizeof(c));
	c.struct_size = (uint32_t)sizeof(c);
	c.supported_controls = cc.supported_controls;
	c.supported_focus_modes = cc.supported_focus_modes;
	c.min_focus_distance_diopters = cc.min_focus_distance_diopters;
	c.focus_distance_calibration = cc.focus_distance_calibration;
	c.exposure_compensation_min_ev = cc.exposure_compensation_min_ev;
	c.exposure_compensation_max_ev = cc.exposure_compensation_max_ev;
	c.exposure_compensation_step_ev = cc.exposure_compensation_step_ev;
#ifdef XRT_PLUGIN_STEREO_CAMERA_CONTROL_CAPS_HAS_DEFAULT_FOCUS
	// What the source holds with no focus control set (written only within
	// the runtime's struct_size, by the memcpy below). A pair whose lens
	// focuses: AF off at desc.default_focus_d (FIXED), or the HAL's own AF with
	// debug.dxr.leia.scam_hal_af=1 (AUTO). A fixed-focus lens (the front pair)
	// has no focus control and min_focus_distance 0 already says so: UNKNOWN.
	const pair_desc &pd = g_pairs[index];
	if ((cc.supported_controls & LEIA_SCAM_CTL_FOCUS_MODE) != 0) {
		c.default_focus = pd.hal_af ? XRT_PLUGIN_STEREO_CAMERA_DEFAULT_FOCUS_AUTO
		                            : XRT_PLUGIN_STEREO_CAMERA_DEFAULT_FOCUS_FIXED;
		c.default_focus_distance_diopters = pd.hal_af ? 0.0f : pd.default_focus_d;
	} else {
		c.default_focus = XRT_PLUGIN_STEREO_CAMERA_DEFAULT_FOCUS_UNKNOWN;
	}
#endif
	const uint32_t sz = out->struct_size;
	memcpy(out, &c, std::min<size_t>(sz, sizeof(c)));
	out->struct_size = sz;
	return XRT_SUCCESS;
}

/*!
 * The WHOLE wanted control state (valid_controls == 0 = the defaults, at
 * once). Applied to the running repeating request (and the still request)
 * right away; kept for every session the camera builds after (a mode switch,
 * the watchdog's re-open). The metering point is mapped through the running
 * mode's crop and turn into the logical camera's active array now, so a later
 * crop change keeps pointing at the same scene spot.
 */
extern "C" xrt_result_t
leia_stereo_camera_android_set_controls(struct xrt_plugin_stereo_camera *c,
                                        const struct xrt_plugin_stereo_camera_controls *controls)
{
	if (c == nullptr || controls == nullptr) {
		return XRT_ERROR_INPUT_UNSUPPORTED;
	}
	xrt_plugin_stereo_camera_controls in;
	memset(&in, 0, sizeof(in));
	memcpy(&in, controls, std::min<size_t>(controls->struct_size, sizeof(in)));
	leia_scam_controls k{};
	k.valid_controls = in.valid_controls;
	k.focus_mode = in.focus_mode;
	k.focus_trigger = in.focus_trigger;
	k.focus_distance_diopters = in.focus_distance_diopters;
	k.metering_x = in.metering_x;
	k.metering_y = in.metering_y;
	k.exposure_compensation_ev = in.exposure_compensation_ev;
	std::lock_guard<std::mutex> lk(c->cam_mu);
	c->ctl = k;
	update_region_locked(c);
	const bool trigger = apply_controls_to_request_locked(c, false);
	if (c->session != nullptr) {
		const camera_status_t st = repeat_locked(c, trigger);
		if (st != ACAMERA_OK) {
			SCAM_LOG_W("leia stereo camera (android): controls not applied (setRepeatingRequest %d)", (int)st);
			return XRT_ERROR_STEREO_CAMERA_BUSY;
		}
	}
	return XRT_SUCCESS;
}

extern "C" xrt_result_t
leia_stereo_camera_android_get_capture_result(struct xrt_plugin_stereo_camera *c,
                                              struct xrt_plugin_stereo_camera_capture_result *out)
{
	if (c == nullptr || out == nullptr) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	int64_t ts = 0, img_ts[2] = {0, 0};
	bool unlocked = false;
	{
		std::lock_guard<std::mutex> lk(c->pair_mu);
		if (c->held >= 0) {
			ts = c->bufs[c->held].ts_boot;
			img_ts[0] = c->bufs[c->held].eye_ts_boot[0];
			img_ts[1] = c->bufs[c->held].eye_ts_boot[1];
			unlocked = c->bufs[c->held].unlocked;
		} else if (c->held_meta) {
			// GPU delivery: the frame wait_frame returned (taken or not), until release_frame.
			ts = c->held_ts_boot;
			img_ts[0] = c->held_eye_ts_boot[0];
			img_ts[1] = c->held_eye_ts_boot[1];
			unlocked = c->held_unlocked;
		} else {
			return XRT_ERROR_FEATURE_NOT_SUPPORTED;
		}
	}
	if (unlocked) {
		// The per-eye times are this pair's mark (capture_state_of): give its
		// capture result a moment when the images came first. Only the pairs
		// of the first ~0.4 s of a session are unlocked.
		const int64_t until = clock_ns(CLOCK_MONOTONIC) + kUnlockedResultWaitNs;
		hal_rec r;
		const bool sep = c->sep_active.load();
		while (!(lookup_result(c, img_ts[0], &r, false, sep ? 0 : -1) &&
		         lookup_result(c, img_ts[1], &r, false, sep ? 1 : -1)) &&
		       !c->closing.load() &&
		       clock_ns(CLOCK_MONOTONIC) < until) {
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
	}
	leia_scam_capture_state s;
	capture_state_of(c, ts, img_ts, false, &s, unlocked); // camera thread: c->ctl is stable here
	put_capture_result(s, out);
	return XRT_SUCCESS;
}
#endif // XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_CONTROLS

#ifdef XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_FRAME_MOTION
static_assert(LEIA_SCAM_FM_GAP_MEASURED == XRT_PLUGIN_STEREO_CAMERA_MOTION_GAP_MEASURED, "frame-motion flags");
static_assert(LEIA_SCAM_FM_GAP_ESTIMATED == XRT_PLUGIN_STEREO_CAMERA_MOTION_GAP_ESTIMATED, "frame-motion flags");
static_assert(LEIA_SCAM_FM_ROTATION_VALID == XRT_PLUGIN_STEREO_CAMERA_MOTION_ROTATION_VALID, "frame-motion flags");

extern "C" xrt_result_t
leia_stereo_camera_android_get_frame_motion(struct xrt_plugin_stereo_camera *c,
                                            struct xrt_plugin_stereo_camera_frame_motion *out)
{
	if (c == nullptr || out == nullptr || !c->frame_motion_cfg) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	int64_t img_ts[2] = {0, 0};
	int shift = 0;
	int64_t period = 0;
	bool shared = false, saturated = false, separate = false;
	{
		std::lock_guard<std::mutex> lk(c->pair_mu);
		if (c->held < 0) {
			return XRT_ERROR_FEATURE_NOT_SUPPORTED; // GPU delivery (rear only) or nothing held
		}
		const sbs_buf &b = c->bufs[c->held];
		separate = b.separate;
		img_ts[0] = b.eye_ts_boot[0];
		img_ts[1] = b.eye_ts_boot[1];
		shift = b.shift;
		period = b.period_ns;
		shared = b.stamps_shared;
		saturated = b.saturated;
	}
	leia_scam_fm_in in{};
	in.saturated = saturated;
	in.mid_ns = c->trk_exposure_ns.load(std::memory_order_relaxed) / 2 +
	            c->trk_rs_skew_ns.load(std::memory_order_relaxed) / 2;
	in.slack_ns = 0; // never extrapolated past the newest gyroscope sample
	{
		std::lock_guard<std::mutex> lk(c->res_mu);
		// Each eye's own lens stamp in its own request: real (they differ) = measured.
		const hal_rec *rl = find_stream_result_locked(c, img_ts[0]);
		const hal_rec *rr = find_stream_result_locked(c, img_ts[1]);
		auto real = [](const hal_rec *r) {
			return r != nullptr && r->have_left && r->have_right && r->left.have_timestamp &&
			       r->right.have_timestamp && r->left.timestamp != r->right.timestamp;
		};
		if (separate) {
			// Separate sessions: each eye's image stamp is its own lens's start
			// of exposure (its session's SENSOR_TIMESTAMP): the gap is measured.
			in.source = LEIA_SCAM_FM_MEASURED;
			in.eye_ns[0] = img_ts[0];
			in.eye_ns[1] = img_ts[1];
		} else if (real(rl) && real(rr)) {
			in.source = LEIA_SCAM_FM_MEASURED;
			in.eye_ns[0] = rl->left.timestamp;
			in.eye_ns[1] = rr->right.timestamp;
		} else if (shared && c->follow.est_usable) {
			in.source = LEIA_SCAM_FM_ESTIMATED;
			in.shared_ns = img_ts[0];
			in.shift = shift;
			in.period_ns = period;
			in.est_gap_ns = c->follow.est_gap_ns;
			in.est_sigma_ns = c->follow.est_sigma_ns;
			in.owner = c->owner_eye.load();
		}
	}
	double cfd[3][3], efc[3][3], efd[3][3];
	const int32_t theta = c->desc.have_sensor_orientation ? c->desc.sensor_orientation : 270;
	leia_scam_axes_camera_from_device(c->desc.front, theta, cfd);
	leia_scam_axes_eye_from_camera(c->rot, efc);
	leia_scam_axes_mul(efc, cfd, efd);
	leia_scam_fm_out o{};
	leia_gyro_android *gy = c->gyro_clock_ok ? leia_scam_gap_engine_gyro(c->gap) : nullptr;
	const leia_gyro_ring *ring = leia_gyro_android_lock(gy);
	leia_scam_fm_compute(&in, ring, efd, &o);
	leia_gyro_android_unlock(gy);
	const uint32_t size = out->struct_size;
	xrt_plugin_stereo_camera_frame_motion r;
	memset(&r, 0, sizeof(r));
	r.struct_size = size;
	r.flags = o.flags;
	r.gap_ns = o.gap_ns;
	r.gap_sigma_ns = o.sigma_ns;
	r.late_eye = o.late_eye;
	for (int i = 0; i < 4; i++) {
		r.late_eye_rotation[i] = (float)o.q[i];
	}
	memcpy(out, &r, std::min<size_t>(size, sizeof(r)));
	out->struct_size = size;
	return XRT_SUCCESS;
}
#endif // XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_FRAME_MOTION

#ifdef LEIA_SCAM_GPU
static_assert(kDeliveryCpu == XRT_PLUGIN_STEREO_CAMERA_DELIVERY_CPU, "delivery values");
static_assert(kDeliveryGpu == XRT_PLUGIN_STEREO_CAMERA_DELIVERY_GPU, "delivery values");
static_assert(kFormatGpuPair == XRT_PLUGIN_STEREO_CAMERA_FORMAT_GPU_PAIR, "GPU pair format");

/*!
 * Stage 1: the rear pair only. The front pair is the eye tracker's lens too;
 * in GPU delivery its tracking feed would stop (no GPU_KEEPS_TRACKING), so it
 * advertises nothing until stage 4. Lock-free (the pair's facing is published
 * with the calibration generations), any thread; an index not listed yet
 * offers nothing.
 */
extern "C" xrt_result_t
leia_stereo_camera_android_get_gpu_caps(struct xrt_plugin_instance *inst,
                                        uint32_t index,
                                        struct xrt_plugin_stereo_camera_gpu_caps *out)
{
	(void)inst;
	if (out == nullptr) {
		return XRT_ERROR_INPUT_UNSUPPORTED;
	}
	xrt_plugin_stereo_camera_gpu_caps r;
	memset(&r, 0, sizeof(r));
	r.struct_size = (uint32_t)sizeof(r);
	const uint32_t facing = index < kMaxPairs ? g_pair_facing_pub[index].load(std::memory_order_acquire) : 0;
	if (facing == kFacingRear && gpu_offered(false)) {
		const gpu_config &g = gpu_cfg();
		r.flags = XRT_PLUGIN_STEREO_CAMERA_GPU_PAIRS;
		if (g.kind == LEIA_SCAM_GPU_KIND_CPU_GPU) {
			r.flags |= XRT_PLUGIN_STEREO_CAMERA_GPU_CPU_MAPPABLE; // YUV_420_888 + CPU_READ_OFTEN: lockable
		}
		r.max_frames_out = g.max_out;
	}
	const uint32_t sz = out->struct_size;
	memcpy(out, &r, std::min<size_t>(sz, sizeof(r)));
	out->struct_size = sz;
	return XRT_SUCCESS;
}

/*!
 * Every change of delivery, and NEW_BUFFER_SET, builds a new capture session
 * on new readers: build_session_locked stops the old repeating request and the
 * new session closes the old one before this returns, so no capture is issued
 * into a buffer handed out so far. The old set is retired (free_session_objs)
 * and freed once the runtime gave back its last frame. A camera not streaming
 * yet only records the delivery: its first session is built in it.
 */
extern "C" xrt_result_t
leia_stereo_camera_android_set_delivery(struct xrt_plugin_stereo_camera *c, uint32_t delivery, uint32_t flags)
{
	if (c == nullptr || (delivery != kDeliveryCpu && delivery != kDeliveryGpu)) {
		return XRT_ERROR_INPUT_UNSUPPORTED;
	}
	if (delivery == kDeliveryGpu && !gpu_offered(c->desc.front)) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED; // the caps advertise none for this camera
	}
	const uint32_t old = c->delivery;
	const bool new_set = (flags & XRT_PLUGIN_STEREO_CAMERA_DELIVERY_NEW_BUFFER_SET) != 0;
	if (delivery == old && (!new_set || old == kDeliveryCpu)) {
		return XRT_SUCCESS; // nothing changes (CPU delivery hands out no buffers)
	}
	const char *name = delivery == kDeliveryGpu ? "GPU" : "CPU";
	std::lock_guard<std::mutex> lk(c->cam_mu);
	c->delivery = delivery;
	{
		std::lock_guard<std::mutex> pk(c->pair_mu);
		c->ready = -1; // a packed pair nobody fetched is not of this delivery
	}
	if (!c->started || c->session == nullptr) {
		SCAM_LOG_W("leia stereo camera (android): %s pair delivery %s (before the session starts)",
		           c->desc.front ? "front" : "rear", name);
		return XRT_SUCCESS;
	}
	const int64_t t0 = clock_ns(CLOCK_MONOTONIC);
	if (build_session_locked(c, c->cap_w, c->cap_h, false)) {
		phase_session_started(c, phase_start::MODE);
		c->last_pair_ns.store(clock_ns(CLOCK_MONOTONIC)); // the watchdog counts from the switch
		SCAM_LOG_W("leia stereo camera (android): %s pair delivery %s%s: session rebuilt on new readers in %.1f ms",
		           c->desc.front ? "front" : "rear", name, delivery == old ? " (new buffer set)" : "",
		           (double)(clock_ns(CLOCK_MONOTONIC) - t0) / 1e6);
		return XRT_SUCCESS;
	}
	// The delivery did not change. The handed-out buffers are retired anyway
	// (build_session_locked stopped and closed their session), so the old
	// delivery runs again on a fresh set.
	c->delivery = old;
	if (!build_session_locked(c, c->cap_w, c->cap_h, false)) {
		c->device_failed = true; // the watchdog re-opens it
	} else {
		phase_session_started(c, phase_start::MODE);
	}
	c->last_pair_ns.store(clock_ns(CLOCK_MONOTONIC));
	SCAM_LOG_W("leia stereo camera (android): %s pair delivery %s failed; staying in %s delivery",
	           c->desc.front ? "front" : "rear", name, old == kDeliveryGpu ? "GPU" : "CPU");
	return XRT_ERROR_STEREO_CAMERA_BUSY;
}

/*!
 * The pair the last wait_frame returned, by reference: both images stay alive
 * in the ledger until release_gpu_frame(token). A refused take (the runtime
 * already holds max_frames_out frames, a retired set) gives the images back to
 * the source at once and counts as a drop.
 */
extern "C" xrt_result_t
leia_stereo_camera_android_take_gpu_frame(struct xrt_plugin_stereo_camera *c,
                                          struct xrt_plugin_stereo_camera_gpu_frame *out)
{
	if (c == nullptr || out == nullptr) {
		return XRT_ERROR_INPUT_UNSUPPORTED;
	}
	if (out->struct_size < sizeof(xrt_plugin_stereo_camera_gpu_frame)) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED; // could not hand back the token
	}
	gpu_pair p;
	{
		std::lock_guard<std::mutex> lk(c->pair_mu);
		if (!c->gpu_held.valid) {
			return XRT_ERROR_INPUT_UNSUPPORTED; // no GPU frame waiting (taken already, or a CPU frame)
		}
		p = c->gpu_held; // ours now
		c->gpu_held = gpu_pair{};
	}
	AHardwareBuffer *hb[2] = {nullptr, nullptr};
	uint32_t bw[2] = {0, 0}, bh[2] = {0, 0};
	bool have = true;
	for (int e = 0; e < 2; e++) {
		int32_t w = 0, h = 0;
		have = have && AImage_getHardwareBuffer(p.img[e], &hb[e]) == AMEDIA_OK && hb[e] != nullptr &&
		       AImage_getWidth(p.img[e], &w) == AMEDIA_OK && AImage_getHeight(p.img[e], &h) == AMEDIA_OK;
		bw[e] = (uint32_t)w;
		bh[e] = (uint32_t)h;
	}
	uint64_t bid[2] = {0, 0}, token = 0;
	leia_scam_gpu_take res = LEIA_SCAM_GPU_TAKE_FULL;
	if (have) {
		std::lock_guard<std::mutex> lk(c->gpu_mu);
		for (int e = 0; e < 2; e++) {
			bool is_new = false;
			bid[e] = leia_scam_gpu_ledger_buffer_id(&c->gpu, p.set_id, hb[e], &is_new);
			if (is_new) {
				// The set keeps its own reference until it is freed, so this
				// pointer names this buffer (and this id) for the set's life.
				AHardwareBuffer_acquire(hb[e]);
			}
		}
		if (bid[0] != 0 && bid[1] != 0) {
			void *const img[2] = {p.img[0], p.img[1]};
			res = leia_scam_gpu_ledger_take(&c->gpu, p.set_id, img, &token);
		}
	}
	if (res != LEIA_SCAM_GPU_TAKE_OK) {
		static std::atomic<bool> logged{false};
		if (!logged.exchange(true)) {
			SCAM_LOG_W("leia stereo camera (android): GPU frame %llu not handed out (%s); the frame is dropped "
			           "(counted in the GPU frames stats)",
			           (unsigned long long)p.seq,
			           !have                                ? "no buffer behind the image"
			           : res == LEIA_SCAM_GPU_TAKE_BUDGET   ? "the runtime already holds max_frames_out frames"
			           : res == LEIA_SCAM_GPU_TAKE_RETIRED ? "its buffer set is retired"
			                                                : "no room in the ledger");
		}
		drop_gpu_pair(p);
		c->gpu_refused++;
		c->drops++;
		return XRT_ERROR_STEREO_CAMERA_BUSY;
	}
	xrt_plugin_stereo_camera_gpu_frame r;
	memset(&r, 0, sizeof(r));
	r.struct_size = out->struct_size;
	r.flags = gpu_cfg().kind == LEIA_SCAM_GPU_KIND_CPU_GPU ? XRT_PLUGIN_STEREO_CAMERA_GPU_CPU_MAPPABLE : 0;
	r.buffer_set = p.set_id;
	for (int e = 0; e < 2; e++) {
		r.buffer[e] = hb[e];
		r.buffer_id[e] = bid[e];
		leia_scam_gpu_eye_rect(&p.geom, bw[e], bh[e], r.eye_rect[e], &r.eye_rotation);
		r.acquire_fence[e] = p.fence[e]; // ownership to the runtime
	}
	// The source states no YCbCr encoding for its YUV streams: 0 / 0 (unknown).
	r.ycbcr_model = 0;
	r.ycbcr_range = 0;
	r.token = token;
	memcpy(out, &r, sizeof(r));
	c->gpu_taken++;
	return XRT_SUCCESS;
}

/*!
 * Any thread, never blocks on the camera: the frame's images go back to their
 * reader here, under gpu_mu, in the same critical section that stops counting
 * the frame as out. That is what makes the reaper safe in every order of
 * release, set retire and close: a set's readers are freed (reap_gpu_sets)
 * only after the set is retired AND its out-count is 0, read under gpu_mu, so
 * no image is ever deleted after its reader and no reader goes while one of
 * its images is with the runtime. The readers themselves are freed on the
 * camera thread (AImageReader_delete joins the reader's thread), never here.
 */
extern "C" void
leia_stereo_camera_android_release_gpu_frame(struct xrt_plugin_stereo_camera *c, uint64_t token)
{
	if (c == nullptr) {
		return;
	}
	bool ok, dead = false;
	{
		std::lock_guard<std::mutex> lk(c->gpu_mu);
		void *img[2];
		ok = leia_scam_gpu_ledger_release(&c->gpu, token, img, &dead);
		if (ok) {
			for (void *i : img) {
				if (i != nullptr) {
					AImage_delete((AImage *)i);
				}
			}
		}
	}
	if (!ok) {
		if (c->gpu_bad_release++ == 0) {
			SCAM_LOG_W("leia stereo camera (android): release of GPU frame token %llu that is not out (never taken, "
			           "or given back twice): ignored",
			           (unsigned long long)token);
		}
		return;
	}
	c->gpu_released++;
	if (dead) {
		c->gpu_reap_due.store(true);
	}
}
#endif // LEIA_SCAM_GPU

#ifdef XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_STILL
static_assert(XRT_PLUGIN_STEREO_CAMERA_STILL_READY == 1, "still poll");

/*!
 * Asynchronous: hands the request to a worker and returns. A still of the
 * running capture (the default's cuts, or the stream's own crop) is the next
 * pair; the rear pair's large still comes from its JPEG outputs on the
 * running session (still_worker). Neither pauses the stream.
 */
extern "C" xrt_result_t
leia_stereo_camera_android_request_still(struct xrt_plugin_stereo_camera *c,
                                         const struct xrt_plugin_stereo_camera_still_request *req)
{
	if (c == nullptr || req == nullptr) {
		return XRT_ERROR_INPUT_UNSUPPORTED;
	}
	const int i = leia_scam_find_still_mode(c->desc.modes, c->desc.n_modes, req->eye_width, req->eye_height);
	if (i < 0) {
		return XRT_ERROR_INPUT_UNSUPPORTED;
	}
	leia_scam_mode m = c->desc.modes[i];
	{
		std::lock_guard<std::mutex> lk(c->pair_mu);
		if (c->still != still_state::IDLE) {
			return XRT_ERROR_STEREO_CAMERA_BUSY; // one at a time
		}
		if (m.source != LEIA_SCAM_SRC_STILL_OUTPUT && c->delivery == kDeliveryGpu) {
			// Such a still (of the default or of the stream's own capture) is the
			// next stream pair, read on the CPU; in GPU
			// delivery the stream's images are not ours to read (they may be
			// GPU-only, and they go to the runtime). Stills from the JPEG still
			// outputs are unaffected.
			SCAM_LOG_W("leia stereo camera (android): still %llu at %ux%u refused: it is cut from the stream's "
			           "frames, which are in GPU delivery",
			           (unsigned long long)req->request_id, m.eye_w, m.eye_h);
			return XRT_ERROR_STEREO_CAMERA_BUSY;
		}
		if (m.source == LEIA_SCAM_SRC_DEFAULT_CAPTURE && (m.geom.cap_w != c->cap_w || m.geom.cap_h != c->cap_h)) {
			// The stream runs its own (larger) capture right now: a cut of the
			// default capture cannot be taken from it without scaling.
			SCAM_LOG_W("leia stereo camera (android): still %llu at %ux%u refused: the stream runs %ux%u per lens, "
			           "not the %ux%u capture that still is cut from",
			           (unsigned long long)req->request_id, m.eye_w, m.eye_h, c->cap_w, c->cap_h, m.geom.cap_w,
			           m.geom.cap_h);
			return XRT_ERROR_STEREO_CAMERA_BUSY;
		}
		c->still = still_state::BUSY;
		c->still_request = req->request_id;
	}
	if (c->still_thread.joinable()) {
		c->still_thread.join(); // the previous one finished (the state was IDLE)
	}
	c->still_thread = std::thread(still_worker, c, m, req->request_id);
	return XRT_SUCCESS;
}

extern "C" uint32_t
leia_stereo_camera_android_poll_still(struct xrt_plugin_stereo_camera *c,
                                      struct xrt_plugin_stereo_camera_still *out,
                                      struct xrt_plugin_stereo_camera_capture_result *out_result)
{
	if (c == nullptr || out == nullptr) {
		return XRT_PLUGIN_STEREO_CAMERA_STILL_FAILED;
	}
	still_state st;
	{
		std::lock_guard<std::mutex> lk(c->pair_mu);
		st = c->still;
		if (st == still_state::FAILED) {
			c->still = still_state::IDLE;
		} else if (st == still_state::READY) {
			c->still = still_state::DELIVERED;
		}
	}
	switch (st) {
	case still_state::READY:
	case still_state::DELIVERED: break;
	case still_state::IDLE:
	case still_state::FAILED:
		if (c->still_thread.joinable()) {
			c->still_thread.join();
		}
		return XRT_PLUGIN_STEREO_CAMERA_STILL_FAILED;
	default: return XRT_PLUGIN_STEREO_CAMERA_STILL_NONE;
	}
	if (c->still_thread.joinable()) {
		c->still_thread.join(); // it set READY as its last step
	}
	xrt_plugin_stereo_camera_still s;
	memset(&s, 0, sizeof(s));
	s.width = 2 * c->still_w;
	s.height = c->still_h;
	s.format = XRT_PLUGIN_STEREO_CAMERA_FORMAT_NV12;
	s.planes[0] = c->still_buf.data();
	s.planes[1] = c->still_buf.data() + (size_t)2 * c->still_w * c->still_h;
	s.pitches[0] = s.pitches[1] = 2 * c->still_w;
	s.time_ns = c->still_eye_mono[0];
	s.time_is_exposure = 1;
#ifdef XRT_PLUGIN_STEREO_CAMERA_STILL_HAS_FLAGS
	// The 4096x3072 still went through one JPEG per lens (quality 95); a still
	// from stream pairs did not.
	s.flags = c->still_lossy ? XRT_PLUGIN_STEREO_CAMERA_STILL_LOSSY_SOURCE : 0u;
#endif
	const uint32_t sz = out->struct_size;
	memcpy(out, &s, std::min<size_t>(sz, sizeof(s)));
	out->struct_size = sz;
	if (out_result != nullptr) {
		put_capture_result(c->still_res, out_result);
	}
	return XRT_PLUGIN_STEREO_CAMERA_STILL_READY;
}

extern "C" void
leia_stereo_camera_android_release_still(struct xrt_plugin_stereo_camera *c)
{
	if (c == nullptr) {
		return;
	}
	bool drop = false;
	{
		std::lock_guard<std::mutex> lk(c->pair_mu);
		if (c->still == still_state::DELIVERED || c->still == still_state::READY ||
		    c->still == still_state::FAILED) {
			c->still = still_state::IDLE;
			drop = true;
		}
	}
	if (drop && c->still_buf.size() > ((size_t)8 << 20)) {
		// A full-resolution pair is ~38 MB: give it back between stills.
		c->still_buf.reset();
	}
	if (drop && c->still_thread.joinable()) {
		c->still_thread.join();
	}
}
#endif // XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_STILL

extern "C" bool
leia_stereo_camera_android_tracking_lens(char *out, size_t cap)
{
	if (out == nullptr || cap == 0) {
		return false;
	}
	std::lock_guard<std::mutex> lk(g_mu);
	scan_locked();
	if (g_pairs.empty() || !g_pairs[0].front || g_pairs[0].block_retry.verdict == LEIA_SCAM_BLOCK_PENDING) {
		return false; // #505: the main lens is not known before the block is read
	}
	snprintf(out, cap, "%s", g_pairs[0].main_id);
	return true;
}

#endif // XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA
