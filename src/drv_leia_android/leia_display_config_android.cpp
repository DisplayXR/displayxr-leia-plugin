// Copyright 2026, Leia Inc / DisplayXR
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The display-config service, read directly (see the header).
 */

#include "leia_display_config_android.h"
#include "leia_cnsdk.h"

#include <jni.h>

#include <atomic>
#include <cstddef>
#include <mutex>

#ifdef DXR_LEIA_HAVE_DCFG_DEX
extern "C" const unsigned char leia_dcfg_dex[];
extern "C" const size_t leia_dcfg_dex_size;
#endif

namespace {

#ifdef DXR_LEIA_HAVE_DCFG_DEX

constexpr const char *kBridgeClass = "com.leia.displayxr.scam.DisplayConfigBridge";

std::mutex g_bridge_mu;
bool g_bridge_tried = false;
jclass g_bridge = nullptr; //!< global ref, or nullptr
jmethodID g_read = nullptr, g_watch = nullptr;
jfieldID g_last_error = nullptr;
std::string g_bridge_why;
std::atomic<void (*)(const char *)> g_on_change{nullptr};

struct env_scope
{
	JavaVM *vm{nullptr};
	JNIEnv *env{nullptr};
	jobject ctx{nullptr};
	bool attached{false};

	bool
	acquire(std::string &why)
	{
		void *vmp = nullptr, *ctxp = nullptr;
		if (!leia_cnsdk_get_jni(&vmp, &ctxp) || vmp == nullptr || ctxp == nullptr) {
			why = "no JNI context yet (leia_cnsdk_get_jni has no JavaVM / Context)";
			return false;
		}
		vm = (JavaVM *)vmp;
		ctx = (jobject)ctxp;
		const jint r = vm->GetEnv((void **)&env, JNI_VERSION_1_6);
		if (r == JNI_EDETACHED) {
			if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) {
				why = "AttachCurrentThread failed";
				return false;
			}
			attached = true;
		} else if (r != JNI_OK) {
			why = "GetEnv failed";
			return false;
		}
		return env != nullptr;
	}
	~env_scope()
	{
		if (attached && vm != nullptr) {
			vm->DetachCurrentThread();
		}
	}
};

//! Clear a pending exception; its toString() into @p out.
bool
take_exception(JNIEnv *env, std::string &out)
{
	if (!env->ExceptionCheck()) {
		return false;
	}
	jthrowable t = env->ExceptionOccurred();
	env->ExceptionClear();
	out = "exception";
	if (t != nullptr) {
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
				out = c;
				env->ReleaseStringUTFChars(s, c);
			}
		}
	}
	return true;
}

std::string
jstr(JNIEnv *env, jstring s)
{
	std::string r;
	if (s != nullptr) {
		const char *c = env->GetStringUTFChars(s, nullptr);
		if (c != nullptr) {
			r = c;
			env->ReleaseStringUTFChars(s, c);
		}
	}
	return r;
}

void JNICALL
native_config_changed(JNIEnv *env, jclass, jstring what)
{
	void (*cb)(const char *) = g_on_change.load();
	if (cb != nullptr) {
		const std::string w = jstr(env, what);
		cb(w.c_str());
	}
}

//! Load the bridge class once (g_bridge_mu held).
bool
bridge_locked(JNIEnv *env, jobject ctx, std::string &why)
{
	if (g_bridge_tried) {
		why = g_bridge_why;
		return g_bridge != nullptr;
	}
	g_bridge_tried = true;
	env->PushLocalFrame(16);
	do {
		jclass ctx_cls = env->FindClass("android/content/Context");
		jclass cl_cls = env->FindClass("java/lang/ClassLoader");
		jclass imdcl_cls = env->FindClass("dalvik/system/InMemoryDexClassLoader");
		if (take_exception(env, g_bridge_why) || imdcl_cls == nullptr) {
			g_bridge_why = "no InMemoryDexClassLoader (Android < 8): " + g_bridge_why;
			break;
		}
		jmethodID get_cl = env->GetMethodID(ctx_cls, "getClassLoader", "()Ljava/lang/ClassLoader;");
		jmethodID ctor = env->GetMethodID(imdcl_cls, "<init>", "(Ljava/nio/ByteBuffer;Ljava/lang/ClassLoader;)V");
		jmethodID load = env->GetMethodID(cl_cls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
		if (take_exception(env, g_bridge_why)) {
			break;
		}
		jobject parent = env->CallObjectMethod(ctx, get_cl);
		jobject buf = env->NewDirectByteBuffer((void *)leia_dcfg_dex, (jlong)leia_dcfg_dex_size);
		if (take_exception(env, g_bridge_why) || buf == nullptr) {
			break;
		}
		jobject loader = env->NewObject(imdcl_cls, ctor, buf, parent);
		if (take_exception(env, g_bridge_why) || loader == nullptr) {
			g_bridge_why = "loading the bridge dex failed: " + g_bridge_why;
			break;
		}
		jclass cls = (jclass)env->CallObjectMethod(loader, load, env->NewStringUTF(kBridgeClass));
		if (take_exception(env, g_bridge_why) || cls == nullptr) {
			g_bridge_why = std::string("loading ") + kBridgeClass + " failed: " + g_bridge_why;
			break;
		}
		JNINativeMethod nm = {(char *)"nativeConfigChanged", (char *)"(Ljava/lang/String;)V",
		                      (void *)native_config_changed};
		if (env->RegisterNatives(cls, &nm, 1) != JNI_OK || take_exception(env, g_bridge_why)) {
			g_bridge_why = "RegisterNatives failed: " + g_bridge_why;
			break;
		}
		g_read = env->GetStaticMethodID(cls, "read", "(Landroid/content/Context;J)Ljava/lang/String;");
		g_watch = env->GetStaticMethodID(cls, "watch", "(Landroid/content/Context;)Z");
		g_last_error = env->GetStaticFieldID(cls, "lastError", "Ljava/lang/String;");
		if (take_exception(env, g_bridge_why) || g_read == nullptr || g_watch == nullptr || g_last_error == nullptr) {
			g_bridge_why = "bridge methods missing: " + g_bridge_why;
			break;
		}
		g_bridge = (jclass)env->NewGlobalRef(cls);
		g_bridge_why.clear();
	} while (false);
	env->PopLocalFrame(nullptr);
	why = g_bridge_why;
	return g_bridge != nullptr;
}

#endif // DXR_LEIA_HAVE_DCFG_DEX

} // namespace

bool
leia_dcfg_read(int64_t timeout_ms, std::string &json, std::string &why)
{
	json.clear();
#ifdef DXR_LEIA_HAVE_DCFG_DEX
	env_scope e;
	if (!e.acquire(why)) {
		return false;
	}
	{
		std::lock_guard<std::mutex> lk(g_bridge_mu);
		if (!bridge_locked(e.env, e.ctx, why)) {
			return false;
		}
	}
	JNIEnv *env = e.env;
	env->PushLocalFrame(8);
	jstring r = (jstring)env->CallStaticObjectMethod(g_bridge, g_read, e.ctx, (jlong)timeout_ms);
	bool ok = false;
	if (take_exception(env, why)) {
		why = "DisplayConfigBridge.read threw: " + why;
	} else if (r == nullptr) {
		why = jstr(env, (jstring)env->GetStaticObjectField(g_bridge, g_last_error));
		if (why.empty()) {
			why = "readDisplayConfig returned nothing";
		}
		env->ExceptionClear();
	} else {
		json = jstr(env, r);
		ok = true;
	}
	env->PopLocalFrame(nullptr);
	return ok;
#else
	(void)timeout_ms;
	why = "plug-in built without the display-config bridge (no javac / Android SDK at build time)";
	return false;
#endif
}

bool
leia_dcfg_watch(void (*on_change)(const char *what), std::string &why)
{
#ifdef DXR_LEIA_HAVE_DCFG_DEX
	env_scope e;
	if (!e.acquire(why)) {
		return false;
	}
	{
		std::lock_guard<std::mutex> lk(g_bridge_mu);
		if (!bridge_locked(e.env, e.ctx, why)) {
			return false;
		}
	}
	g_on_change.store(on_change);
	JNIEnv *env = e.env;
	env->PushLocalFrame(8);
	const jboolean ok = env->CallStaticBooleanMethod(g_bridge, g_watch, e.ctx);
	bool res = false;
	if (take_exception(env, why)) {
		why = "DisplayConfigBridge.watch threw: " + why;
	} else if (!ok) {
		why = jstr(env, (jstring)env->GetStaticObjectField(g_bridge, g_last_error));
		env->ExceptionClear();
	} else {
		res = true;
	}
	env->PopLocalFrame(nullptr);
	return res;
#else
	(void)on_change;
	why = "plug-in built without the display-config bridge (no javac / Android SDK at build time)";
	return false;
#endif
}
