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

#include "leia_stereo_camera_android_calib.h"
#include "leia_stereo_camera_android_user_calib.h"
#include "leia_display_config_android.h"
#include "leia_tracking_feed_stats.h"
#include "leia_cnsdk.h"

#include <camera/NdkCameraCaptureSession.h>
#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraMetadata.h>
#include <camera/NdkCaptureRequest.h>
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
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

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
constexpr int64_t kLensFreeNs = 3000 * kNsPerMs;    //!< how long the tracking service gets to release its lens
constexpr int64_t kPairToleranceNs = 1 * kNsPerMs;  //!< measured skew is 0; be lenient
constexpr uint32_t kTrackW = 640, kTrackH = 480;    //!< the in-app detector accepts only this
constexpr int kEyeMaxImages = 4;
constexpr size_t kPendingPerEye = 2;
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

struct pair_desc
{
	char logical_id[16]{};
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
	float measured_rate{0.0f};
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
			                                     p.rot) == 1) {
				why = "its eye order contradicts the HAL's lens poses";
				return false;
			}
		}
		p.factory = conv;
		p.factory_explicit = true;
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

ACameraManager *
mgr()
{
	if (g_mgr == nullptr) {
		g_mgr = ACameraManager_create();
		// Registered once, long before any open (enumerate scans first), so the
		// initial status of every camera has arrived by the time it is needed.
		if (g_mgr != nullptr && ACameraManager_registerAvailabilityCallback(g_mgr, &g_avail_cb) != ACAMERA_OK) {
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
	// before anything is derived from it. No poses: the block decides alone.
	{
		uint8_t ref_m = 0, ref_s = 0;
		p.have_pose = read_lens_pose(p.main_id, p.pose_main, &ref_m) &&
		              read_lens_pose(p.sub_id, p.pose_sub, &ref_s) && ref_m == ref_s;
	}
	if (p.ref_w != 0 && p.have_pose && p.have_sensor_orientation &&
	    prop_bool("debug.dxr.leia.scam_pose", true)) {
		leia_scam_factory_calib probe = p.factory;
		p.pose_orient = leia_scam_factory_orient_by_pose(&probe, p.pose_main, p.pose_sub, p.front,
		                                                 p.sensor_orientation, p.rot);
		if (p.pose_orient == 1) {
			SCAM_LOG_W("leia stereo camera (android): %s pair: the HAL's lens poses (main %s at "
			           "(%.1f, %.1f, %.1f) mm, sub %s at (%.1f, %.1f, %.1f) mm) disagree with the factory "
			           "block's eye order; reading the block as x_main = R x_sub + T",
			           p.front ? "front" : "rear", p.main_id, p.pose_main[0] * 1e3, p.pose_main[1] * 1e3,
			           p.pose_main[2] * 1e3, p.sub_id, p.pose_sub[0] * 1e3, p.pose_sub[1] * 1e3,
			           p.pose_sub[2] * 1e3);
		}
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

} // namespace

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
};

struct pending_img
{
	AImage *img{nullptr};
	int64_t ts{0};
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
	//! SBS eye (0 = left, 1 = right) whose lens feeds the tracker, and its id.
	//! Which SBS eye carries trk_lens. Atomic: the feeder can re-pick the lens
	//! (pick_tracking_lens) while the reader threads read it.
	std::atomic<int> trk_eye{1};
	//! The lens was chosen without knowing the cores' tracking camera (no core
	//! had read its config yet): the feeder re-asks until one knows.
	bool trk_lens_guessed{false};
	char trk_lens[16]{};
	struct leia_cnsdk_ext_intrinsics trk_intr{};
	uint32_t w{0}, h{0};           //!< per-eye output (after the turn)
	uint32_t crop_w{0}, crop_h{0}; //!< per-eye crop of the capture (before the turn)
	uint32_t rot{0};               //!< clockwise turn of each eye
	uint32_t cap_w{0}, cap_h{0};   //!< per-lens capture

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
	bool trk_have{false};
	std::thread trk_thread;
	std::atomic<bool> trk_quit{false};
	std::atomic<uint64_t> trk_in{0}, trk_fed{0};
	std::atomic<int64_t> trk_busy_ns{0};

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

//! Plane access for one YUV_420_888 image.
struct yuv_view
{
	const uint8_t *y{nullptr}, *u{nullptr}, *v{nullptr};
	int32_t y_stride{0}, uv_stride{0}, uv_pixel{0};
	int32_t w{0}, h{0};
};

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

/*!
 * One eye into the SBS NV12 buffer at column @p x0 (stride = 2*W): the centre
 * W x H crop of the captured image (crop offsets even, so chroma stays aligned).
 */
void
pack_eye(const yuv_view &v, uint8_t *dst, uint32_t W, uint32_t H, uint32_t x0)
{
	const uint32_t stride = 2 * W;
	const uint32_t w = std::min<uint32_t>((uint32_t)v.w, W), h = std::min<uint32_t>((uint32_t)v.h, H);
	const uint32_t cx = (((uint32_t)v.w - w) / 2) & ~1u, cy = (((uint32_t)v.h - h) / 2) & ~1u;
	for (uint32_t y = 0; y < h; y++) {
		memcpy(dst + (size_t)y * stride + x0, v.y + (size_t)(y + cy) * v.y_stride + cx, w);
	}
	uint8_t *uv = dst + (size_t)stride * H;
	const bool nv12 = v.uv_pixel == 2 && v.v == v.u + 1;
	const bool nv21 = v.uv_pixel == 2 && v.u == v.v + 1;
	const int32_t ps = v.uv_pixel > 0 ? v.uv_pixel : 1;
	for (uint32_t y = 0; y < h / 2; y++) {
		uint8_t *d = uv + (size_t)y * stride + x0;
		const uint8_t *u = v.u + (size_t)(y + cy / 2) * v.uv_stride + (size_t)(cx / 2) * ps;
		const uint8_t *vv = v.v + (size_t)(y + cy / 2) * v.uv_stride + (size_t)(cx / 2) * ps;
		if (nv12) {
			memcpy(d, u, w);
		} else if (nv21) {
			for (uint32_t x = 0; x < w / 2; x++) {
				d[2 * x] = vv[2 * x + 1];
				d[2 * x + 1] = vv[2 * x];
			}
		} else {
			for (uint32_t x = 0; x < w / 2; x++) {
				d[2 * x] = u[(size_t)x * ps];
				d[2 * x + 1] = vv[(size_t)x * ps];
			}
		}
	}
}

/*!
 * One eye into the SBS NV12 buffer at column @p x0 (stride = 2 * @p ew), turned
 * clockwise by @p rot (90, 180 or 270): the centre @p cw x @p ch crop of the
 * capture (even offsets), published as @p ew x @p eh (= ch x cw for 90 / 270).
 * Tiled 32 x 32 so the transposed reads stay in cache. Matches
 * leia_scam_stream_calib_from_factory's step 3: one 90 deg clockwise step
 * takes crop pixel (x, y) to (ch - 1 - y, x).
 */
void
pack_eye_turned(const yuv_view &v, uint8_t *dst, uint32_t cw, uint32_t ch, uint32_t rot, uint32_t ew, uint32_t eh,
                uint32_t x0)
{
	if ((uint32_t)v.w < cw || (uint32_t)v.h < ch) {
		return; // the capture is smaller than the crop: never configured that way
	}
	const uint32_t stride = 2 * ew;
	const uint32_t ox = (((uint32_t)v.w - cw) / 2) & ~1u, oy = (((uint32_t)v.h - ch) / 2) & ~1u;
	// Source crop pixel of published pixel (X, Y) in a W x H crop.
	auto src_of = [rot](uint32_t X, uint32_t Y, uint32_t W, uint32_t H, uint32_t *x, uint32_t *y) {
		if (rot == 90) {
			*x = Y;
			*y = H - 1 - X;
		} else if (rot == 270) {
			*x = W - 1 - Y;
			*y = X;
		} else {
			*x = W - 1 - X;
			*y = H - 1 - Y;
		}
	};
	constexpr uint32_t T = 32;
	for (uint32_t ty = 0; ty < eh; ty += T) {
		for (uint32_t tx = 0; tx < ew; tx += T) {
			const uint32_t ye = std::min(ty + T, eh), xe = std::min(tx + T, ew);
			for (uint32_t Y = ty; Y < ye; Y++) {
				uint8_t *d = dst + (size_t)Y * stride + x0;
				for (uint32_t X = tx; X < xe; X++) {
					uint32_t x, y;
					src_of(X, Y, cw, ch, &x, &y);
					d[X] = v.y[(size_t)(y + oy) * v.y_stride + x + ox];
				}
			}
		}
	}
	uint8_t *uv = dst + (size_t)stride * eh;
	const int32_t ps = v.uv_pixel > 0 ? v.uv_pixel : 1;
	const uint32_t cw2 = cw / 2, ch2 = ch / 2, ew2 = ew / 2, eh2 = eh / 2;
	for (uint32_t ty = 0; ty < eh2; ty += T) {
		for (uint32_t tx = 0; tx < ew2; tx += T) {
			const uint32_t ye = std::min(ty + T, eh2), xe = std::min(tx + T, ew2);
			for (uint32_t Y = ty; Y < ye; Y++) {
				uint8_t *d = uv + (size_t)Y * stride + x0;
				for (uint32_t X = tx; X < xe; X++) {
					uint32_t x, y;
					src_of(X, Y, cw2, ch2, &x, &y);
					const size_t o = (size_t)(y + oy / 2) * v.uv_stride + (size_t)(x + ox / 2) * ps;
					d[2 * X] = v.u[o];
					d[2 * X + 1] = v.v[o];
				}
			}
		}
	}
}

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
	}
	c->trk_in++;
	c->trk_cv.notify_one();
}

//! Under pair_mu: pack the matched pair (left, right) and publish it.
void
pack_pair_locked(xrt_plugin_stereo_camera *c, AImage *l, AImage *r, int64_t ts_boot)
{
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
	yuv_view vl, vr;
	if (!yuv_view_of(l, &vl) || !yuv_view_of(r, &vr)) {
		c->drops++;
		return;
	}
	if (c->rot == 0) {
		pack_eye(vl, b.data.data(), c->w, c->h, 0);
		pack_eye(vr, b.data.data(), c->w, c->h, c->w);
	} else {
		pack_eye_turned(vl, b.data.data(), c->crop_w, c->crop_h, c->rot, c->w, c->h, 0);
		pack_eye_turned(vr, b.data.data(), c->crop_w, c->crop_h, c->rot, c->w, c->h, c->w);
	}
	b.seq = ++c->seq;
	b.time_mono_ns = ts_boot - boot_minus_mono_ns();
	if (c->ready >= 0) {
		c->drops++; // previous never fetched: latest wins
	}
	c->ready = slot;
	c->pairs++;
	const int64_t now = clock_ns(CLOCK_MONOTONIC);
	c->last_pair_ns.store(now);
	if (c->rate_n == 0) {
		c->rate_t0 = now;
	}
	if (++c->rate_n == kRateWindow + 1) {
		const float rate = (float)kRateWindow * 1e9f / (float)(now - c->rate_t0);
		if (c->desc.measured_rate <= 0.0f) {
			SCAM_LOG_W("leia stereo camera (android): measured pair rate %.2f Hz over %d pairs", rate,
			           kRateWindow);
		}
		c->desc.measured_rate = rate;
		{
			std::lock_guard<std::mutex> g(g_mu);
			for (auto &p : g_pairs) {
				if (strcmp(p.logical_id, c->desc.logical_id) == 0) {
					p.measured_rate = rate;
				}
			}
		}
		c->rate_n = 0;
	}
	c->cv.notify_all();
}

void
on_eye(xrt_plugin_stereo_camera *c, AImageReader *reader, int eye)
{
	for (;;) {
		AImage *img = nullptr;
		if (AImageReader_acquireNextImage(reader, &img) != AMEDIA_OK || img == nullptr) {
			return;
		}
		int64_t ts = 0;
		AImage_getTimestamp(img, &ts);
		// The tracking frame comes from EVERY main-lens image, before and
		// independent of pairing: CNSDK resets its predictor on a >70 ms gap,
		// so one lost pair must never become a lost tracking frame. Only this
		// reader's thread touches trk_scratch[eye].
		if (c->track && eye == c->trk_eye.load(std::memory_order_relaxed) && !c->closing.load()) {
			yuv_view vm;
			if (yuv_view_of(img, &vm)) {
				std::vector<uint8_t> &scratch = c->trk_scratch[eye];
				scratch.resize((size_t)kTrackW * kTrackH);
				crop_track_from_eye(vm, scratch.data());
				push_tracking(c, scratch.data(), kTrackW, ts, true);
			}
		}
		std::lock_guard<std::mutex> lk(c->pair_mu);
		if (c->closing.load()) {
			AImage_delete(img);
			continue;
		}
		auto &mine = c->pend[eye];
		auto &other = c->pend[1 - eye];
		auto it = std::find_if(other.begin(), other.end(),
		                       [ts](const pending_img &p) { return std::llabs(p.ts - ts) <= kPairToleranceNs; });
		if (it != other.end()) {
			AImage *l = eye == 0 ? img : it->img;
			AImage *r = eye == 0 ? it->img : img;
			pack_pair_locked(c, l, r, ts);
			AImage_delete(img);
			// Drop the partner and everything older on both sides.
			const int64_t cut = ts;
			for (auto *q : {&mine, &other}) {
				while (!q->empty() && q->front().ts <= cut + kPairToleranceNs) {
					AImage_delete(q->front().img);
					q->pop_front();
				}
			}
			continue;
		}
		mine.push_back({img, ts});
		while (mine.size() > kPendingPerEye) {
			AImage_delete(mine.front().img);
			mine.pop_front();
			c->singles++;
		}
	}
}

void
on_eye_l(void *ctx, AImageReader *r)
{
	auto *c = (xrt_plugin_stereo_camera *)ctx;
	on_eye(c, r, 0);
}

void
on_eye_r(void *ctx, AImageReader *r)
{
	auto *c = (xrt_plugin_stereo_camera *)ctx;
	on_eye(c, r, 1);
}

/*!
 * Chooses the lens that feeds the in-app tracker and the intrinsics handed to
 * the cores with it (c->trk_lens, trk_eye, trk_intr, trk_lens_guessed). Run at
 * open, and again from the feeder once a core knows its tracking camera when
 * open had to guess (tracking_feeder). Returns true when the choice changed.
 */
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
	                          c->desc.array_h, c->cap_w, c->cap_h, &tl);
	{
		const double cw = std::min<double>(c->cap_w, c->cap_h * 4.0 / 3.0);
		const double ch = std::min<double>(c->cap_h, cw * 0.75);
		const double s = (double)kTrackW / cw;
		tl.fx *= s;
		tl.fy *= s;
		tl.cx = (tl.cx - (c->cap_w - cw) / 2.0) * s;
		tl.cy = (tl.cy - (c->cap_h - ch) / 2.0) * s;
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
		double r = leia_scam_track_fov_ratio(c->desc.array_w, c->desc.array_h, modes, nm, c->cap_w, c->cap_h,
		                                     30, kTrackW, kTrackH, trk_fps);
		const char *src = "sensor-mode table";
		if (r > 0.0 && c->cap_w * 3 > c->cap_h * 4) {
			r *= (double)c->cap_h * 4.0 / (3.0 * (double)c->cap_w); // our 4:3 cut of a wider capture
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
		           "capture (%s; %zu sensor mode(s); our %ux%u@30 cut to 640x480); block-derived fx %.1f",
		           r, kTrackW, kTrackH, trk_fps, src, nm, c->cap_w, c->cap_h, tl.fx);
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
		int64_t ts = 0;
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
				c->trk_have = false;
				have = true;
			}
		}
		if (have) {
			const int64_t t0 = clock_ns(CLOCK_MONOTONIC);
			leia_cnsdk_ext_tracking_feed(local.data(), (int32_t)kTrackW, (int32_t)kTrackH, ts);
			const int64_t t1 = clock_ns(CLOCK_MONOTONIC);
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
			           "faces %.1f/s of %.1f polls/s, lens %s",
			           r.captured_per_s, r.fed_per_s, r.avg_call_ms, r.max_call_ms, r.max_gap_ms,
			           (unsigned long long)r.stalls, r.faces_per_s, r.polls_per_s, c->trk_lens);
		}
	}
}

void
dev_disconnected(void *ctx, ACameraDevice *)
{
	auto *c = (xrt_plugin_stereo_camera *)ctx;
	c->device_failed = true;
	SCAM_LOG_W("leia stereo camera (android): camera %s DISCONNECTED", c->desc.logical_id);
	c->cv.notify_all();
}

void
dev_error(void *ctx, ACameraDevice *, int error)
{
	auto *c = (xrt_plugin_stereo_camera *)ctx;
	c->device_failed = true;
	c->device_error = error;
	SCAM_LOG_W("leia stereo camera (android): camera %s ERROR %d", c->desc.logical_id, error);
	c->cv.notify_all();
}

void
ses_noop(void *, ACameraCaptureSession *)
{}

//! Under cam_mu. Idempotent.
void
teardown_locked(xrt_plugin_stereo_camera *c)
{
	if (c->session != nullptr) {
		ACameraCaptureSession_stopRepeating(c->session);
		ACameraCaptureSession_close(c->session);
		c->session = nullptr;
	}
	if (c->req != nullptr) {
		ACaptureRequest_free(c->req);
		c->req = nullptr;
	}
	for (ACameraOutputTarget **t : {&c->tgt_l, &c->tgt_r}) {
		if (*t != nullptr) {
			ACameraOutputTarget_free(*t);
			*t = nullptr;
		}
	}
	if (c->dev != nullptr) {
		ACameraDevice_close(c->dev); // waits for in-flight callbacks
		c->dev = nullptr;
	}
	if (c->outputs != nullptr) {
		for (ACaptureSessionOutput **o : {&c->out_l, &c->out_r}) {
			if (*o != nullptr) {
				ACaptureSessionOutputContainer_remove(c->outputs, *o);
				ACaptureSessionOutput_free(*o);
				*o = nullptr;
			}
		}
		ACaptureSessionOutputContainer_free(c->outputs);
		c->outputs = nullptr;
	}
	{
		std::lock_guard<std::mutex> lk(c->pair_mu);
		for (auto &q : c->pend) {
			for (auto &p : q) {
				AImage_delete(p.img);
			}
			q.clear();
		}
	}
	for (AImageReader **r : {&c->rd_l, &c->rd_r}) {
		if (*r != nullptr) {
			AImageReader_delete(*r);
			*r = nullptr;
		}
	}
}

bool
make_reader(xrt_plugin_stereo_camera *c, uint32_t w, uint32_t h, int max_images, AImageReader_ImageCallback cb,
            AImageReader **out)
{
	media_status_t s = AImageReader_new((int32_t)w, (int32_t)h, AIMAGE_FORMAT_YUV_420_888, max_images, out);
	if (s != AMEDIA_OK || *out == nullptr) {
		SCAM_LOG_W("leia stereo camera (android): AImageReader %ux%u YUV failed (%d)", w, h, (int)s);
		return false;
	}
	AImageReader_ImageListener l{c, cb};
	AImageReader_setImageListener(*out, &l);
	return true;
}

bool
add_output(xrt_plugin_stereo_camera *c, AImageReader *rd, const char *phys, ACaptureSessionOutput **out,
           ACameraOutputTarget **tgt)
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
	if (ACameraOutputTarget_create(win, tgt) != ACAMERA_OK) {
		return false;
	}
	return ACaptureRequest_addTarget(c->req, *tgt) == ACAMERA_OK;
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

//! Under cam_mu: open the device and start the repeating request.
bool
start_locked(xrt_plugin_stereo_camera *c)
{
	teardown_locked(c);
	c->device_failed = false;
	c->device_error = 0;
	const char *left = c->lsub ? c->desc.sub_id : c->desc.main_id;
	const char *right = c->lsub ? c->desc.main_id : c->desc.sub_id;

	if (!make_reader(c, c->cap_w, c->cap_h, kEyeMaxImages, on_eye_l, &c->rd_l) ||
	    !make_reader(c, c->cap_w, c->cap_h, kEyeMaxImages, on_eye_r, &c->rd_r)) {
		teardown_locked(c);
		return false;
	}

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
	camera_status_t st = ACameraManager_openCamera(mgr(), c->desc.logical_id, &c->dev_cb, &c->dev);
	if (st != ACAMERA_OK || c->dev == nullptr) {
		const bool refused = st == ACAMERA_ERROR_CAMERA_DISABLED;
		if (refused && !c->open_refused) {
			SCAM_LOG_W("leia stereo camera (android): openCamera(%s) refused by policy (%d); tracking stays with "
			           "the tracking service until an open gets through",
			           c->desc.logical_id, (int)st);
		} else if (!refused) {
			SCAM_LOG_W("leia stereo camera (android): openCamera(%s) failed (%d)", c->desc.logical_id, (int)st);
		}
		c->open_refused = refused;
		c->dev = nullptr;
		teardown_locked(c);
		handover_locked(c, false);
		return false;
	}
	if (c->open_refused) {
		SCAM_LOG_W("leia stereo camera (android): openCamera(%s) let through after refusals", c->desc.logical_id);
		c->open_refused = false;
	}
	if (!hand_first) {
		handover_locked(c, true);
	}
	if (ACaptureSessionOutputContainer_create(&c->outputs) != ACAMERA_OK ||
	    ACameraDevice_createCaptureRequest(c->dev, TEMPLATE_PREVIEW, &c->req) != ACAMERA_OK) {
		teardown_locked(c);
		handover_locked(c, false);
		return false;
	}
	const bool ok =
	    add_output(c, c->rd_l, left, &c->out_l, &c->tgt_l) && add_output(c, c->rd_r, right, &c->out_r, &c->tgt_r);
	if (!ok) {
		SCAM_LOG_W("leia stereo camera (android): could not build the outputs");
		teardown_locked(c);
		handover_locked(c, false);
		return false;
	}
	const int32_t fps[2] = {30, 30};
	ACaptureRequest_setEntry_i32(c->req, ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, 2, fps);
	c->ses_cb = {c, ses_noop, ses_noop, ses_noop};
	st = ACameraDevice_createCaptureSessionWithSessionParameters(c->dev, c->outputs, c->req, &c->ses_cb,
	                                                             &c->session);
	if (st != ACAMERA_OK || c->session == nullptr) {
		SCAM_LOG_W("leia stereo camera (android): createCaptureSession failed (%d)", (int)st);
		c->session = nullptr;
		teardown_locked(c);
		handover_locked(c, false);
		return false;
	}
	st = ACameraCaptureSession_setRepeatingRequest(c->session, nullptr, 1, &c->req, nullptr);
	if (st != ACAMERA_OK) {
		SCAM_LOG_W("leia stereo camera (android): setRepeatingRequest failed (%d)", (int)st);
		teardown_locked(c);
		handover_locked(c, false);
		return false;
	}
	c->opened_ns = clock_ns(CLOCK_MONOTONIC);
	c->last_pair_ns.store(0);
	SCAM_LOG_W("leia stereo camera (android): %s pair streaming: logical %s, L=%s R=%s, %ux%u YUV per lens -> %ux%u "
	           "eyes (turned %u deg cw), tracking %s",
	           c->desc.front ? "front" : "rear", c->desc.logical_id, left, right, c->cap_w, c->cap_h, c->w, c->h,
	           c->rot, c->track ? "640x480 from the tracking lens (unturned)" : "not handed over");
	return true;
}

/*!
 * The watchdog, run from wait_frame (the runtime's camera thread for this
 * camera). Returns false while the source is down.
 */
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
		if (now - c->stats_ns >= 10000 * kNsPerMs) {
			const uint64_t p = c->pairs.load();
			const double fed = (double)c->trk_fed.load();
			SCAM_LOG_I("leia stereo camera (android): %.2f pairs/s, drops %llu, unpaired %llu, tracking in %llu fed "
			           "%llu (avg %.1f ms per feed)",
			           (double)(p - c->stats_pairs) * 1e9 / (double)(now - c->stats_ns),
			           (unsigned long long)c->drops.load(), (unsigned long long)c->singles.load(),
			           (unsigned long long)c->trk_in.load(), (unsigned long long)c->trk_fed.load(),
			           fed > 0 ? (double)c->trk_busy_ns.load() / fed / 1e6 : 0.0);
			c->stats_ns = now;
			c->stats_pairs = p;
		}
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
		c->early_fails = early ? c->early_fails + 1 : 0;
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

} // namespace

/*
 *
 * Slots.
 *
 */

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
#ifdef XRT_PLUGIN_STEREO_CAMERA_INFO_HAS_FRAME_ORIENTATION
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
#endif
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
	c->w = c->desc.eye_w;
	c->h = c->desc.eye_h;
	c->crop_w = c->desc.crop_w;
	c->crop_h = c->desc.crop_h;
	c->rot = c->desc.rot;
	c->cap_w = c->desc.cap_w;
	c->cap_h = c->desc.cap_h;
	c->track = c->desc.front && prop_bool("debug.dxr.leia.scam_track", true);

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

	bool ok;
	{
		std::lock_guard<std::mutex> lk(c->cam_mu);
		ok = start_locked(c);
	}
	if (!ok) {
		SCAM_LOG_W("leia stereo camera (android): open failed; the watchdog keeps retrying");
		c->down_since_ns = clock_ns(CLOCK_MONOTONIC);
		c->next_reopen_ns = c->down_since_ns + kReopenFirstNs;
		c->backoff_ns = kReopenFirstNs;
	}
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
	const int64_t deadline = clock_ns(CLOCK_MONOTONIC) + std::max<int64_t>(timeout_ns, 0);
	for (;;) {
		const int64_t now = clock_ns(CLOCK_MONOTONIC);
		bool gave_up = false;
		const bool up = supervise(c, now, &gave_up);
		if (gave_up) {
			return XRT_PLUGIN_STEREO_CAMERA_WAIT_ERROR; // supervise logged why, once
		}
		{
			std::unique_lock<std::mutex> lk(c->pair_mu);
			if (c->ready >= 0) {
				if (c->held >= 0) {
					c->held = -1; // the runtime always releases first; be safe
				}
				c->held = c->ready;
				c->ready = -1;
				const sbs_buf &b = c->bufs[c->held];
				memset(out, 0, sizeof(*out));
				out->sequence = b.seq;
				out->time_ns = b.time_mono_ns;
				out->time_is_exposure = true; // sensor start-of-exposure, BOOTTIME -> MONOTONIC
				out->width = 2 * c->w;
				out->height = c->h;
				out->format = XRT_PLUGIN_STEREO_CAMERA_FORMAT_NV12;
				out->planes[0] = b.data.data();
				out->planes[1] = b.data.data() + (size_t)2 * c->w * c->h;
				out->pitches[0] = 2 * c->w;
				out->pitches[1] = 2 * c->w;
				return XRT_PLUGIN_STEREO_CAMERA_WAIT_OK;
			}
			if (now >= deadline) {
				return up ? XRT_PLUGIN_STEREO_CAMERA_WAIT_TIMEOUT : XRT_PLUGIN_STEREO_CAMERA_WAIT_SUSPENDED;
			}
			const int64_t step = std::min<int64_t>(deadline - now, 100 * kNsPerMs);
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
}

extern "C" void
leia_stereo_camera_android_close(struct xrt_plugin_stereo_camera *c)
{
	if (c == nullptr) {
		return;
	}
	c->closing = true;
	const int64_t t0 = clock_ns(CLOCK_MONOTONIC);
	{
		std::lock_guard<std::mutex> lk(c->cam_mu);
		teardown_locked(c);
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
	delete c;
}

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
