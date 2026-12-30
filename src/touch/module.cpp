#include "touch/module.h"

#include <array>

#include <rex/driver_registration.h>
#include <rex/logging/log_category.h>

#include "touch/controls.h"
#include "touch/driver.h"
#include "touch/log.h"

#if defined(__ANDROID__)
#include <jni.h>
#include <mutex>
#endif

namespace wos::touch {

namespace {

std::unique_ptr<rex::IDriver> CreateDriver() { return CreateTouchDriver(); }

// Declared static so the span stays valid: the input system reads it once per driver selection.
const rex::DriverRegistration kRegistrations[] = {
    {rex::DriverType::kInput, kDriverName, rex::GraphicsFamily::kNone, &CreateDriver},
};

#if defined(__ANDROID__)
std::mutex g_haptic_mutex;
JavaVM* g_java_vm = nullptr;
jobject g_activity_ref = nullptr;
jmethodID g_haptic_method = nullptr;
jmethodID g_open_url_method = nullptr;

void DispatchAndroidHaptic(int duration_ms) {
  std::lock_guard lock(g_haptic_mutex);
  if (!g_java_vm || !g_activity_ref || !g_haptic_method || duration_ms <= 0) {
    return;
  }
  JNIEnv* env = nullptr;
  bool attached = false;
  if (g_java_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
    if (g_java_vm->AttachCurrentThread(&env, nullptr) != JNI_OK || !env) {
      return;
    }
    attached = true;
  }
  env->CallVoidMethod(g_activity_ref, g_haptic_method, static_cast<jint>(duration_ms));
  if (env->ExceptionCheck()) {
    env->ExceptionClear();
  }
  if (attached) {
    g_java_vm->DetachCurrentThread();
  }
}
#endif

}  // namespace

std::unique_ptr<TouchInputModule> MakeTouchInputModule() {
  return std::make_unique<TouchInputModule>();
}

rex::Result<void> TouchInputModule::Connect(rex::IInterfaceFactory&) { return rex::Ok(); }

void TouchInputModule::Disconnect() {}

rex::Result<void> TouchInputModule::Init() {
  // Route the touch model's diagnostics into the emulator log (the unit tests leave it unset).
  Diag() = [](std::string_view message) { REXLOG_INFO("{}", message); };
  REXLOG_INFO("touch: module ready, driver '{}' in hid.drivers", kDriverName);
  return rex::Ok();
}

void TouchInputModule::Shutdown() {
  Controls().SetHapticCallback(nullptr);
}

rex::IInterface* TouchInputModule::QueryInterface(std::string_view name, rex::u32 version) {
  return rex::FindModuleInterface<rex::IDriverModule>(*this, name, version);
}

std::span<const rex::DriverRegistration> TouchInputModule::GetDrivers() const { return kRegistrations; }

}  // namespace wos::touch

#if defined(__ANDROID__)
extern "C" JNIEXPORT void JNICALL
Java_io_github_nazatric_wos_MainActivity_nativeRegisterHaptics(JNIEnv* env, jobject activity) {
  std::lock_guard lock(wos::touch::g_haptic_mutex);
  if (env->GetJavaVM(&wos::touch::g_java_vm) != JNI_OK || !wos::touch::g_java_vm) {
    return;
  }
  if (wos::touch::g_activity_ref) {
    env->DeleteGlobalRef(wos::touch::g_activity_ref);
    wos::touch::g_activity_ref = nullptr;
  }
  jclass cls = env->GetObjectClass(activity);
  wos::touch::g_haptic_method =
      cls ? env->GetMethodID(cls, "triggerHapticPulse", "(I)V") : nullptr;
  if (env->ExceptionCheck()) {
    env->ExceptionClear();
    wos::touch::g_haptic_method = nullptr;
  }
  wos::touch::g_open_url_method =
      cls ? env->GetMethodID(cls, "openExternalUrl", "(Ljava/lang/String;)Z") : nullptr;
  if (env->ExceptionCheck()) {
    env->ExceptionClear();
    wos::touch::g_open_url_method = nullptr;
  }
  if (cls) {
    env->DeleteLocalRef(cls);
  }
  if (wos::touch::g_haptic_method || wos::touch::g_open_url_method) {
    wos::touch::g_activity_ref = env->NewGlobalRef(activity);
  }
  if (wos::touch::g_haptic_method) {
    wos::touch::Controls().SetHapticCallback(&wos::touch::DispatchAndroidHaptic);
  }
}

extern "C" bool wos_android_open_url(const char* url) {
  if (!url || !url[0]) {
    return false;
  }
  std::lock_guard lock(wos::touch::g_haptic_mutex);
  if (!wos::touch::g_java_vm || !wos::touch::g_activity_ref || !wos::touch::g_open_url_method) {
    return false;
  }
  JNIEnv* env = nullptr;
  bool attached = false;
  if (wos::touch::g_java_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
    if (wos::touch::g_java_vm->AttachCurrentThread(&env, nullptr) != JNI_OK || !env) {
      return false;
    }
    attached = true;
  }
  bool opened = false;
  if (jstring jurl = env->NewStringUTF(url)) {
    opened = env->CallBooleanMethod(wos::touch::g_activity_ref, wos::touch::g_open_url_method,
                                    jurl) == JNI_TRUE;
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      opened = false;
    }
    env->DeleteLocalRef(jurl);
  }
  if (attached) {
    wos::touch::g_java_vm->DetachCurrentThread();
  }
  return opened;
}
#endif
