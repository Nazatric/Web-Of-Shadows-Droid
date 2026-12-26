#include "wos/loose_gamepad.h"

#include <algorithm>
#include <cmath>

#if defined(__ANDROID__)
#include <jni.h>
#endif

namespace wos::hid_bridge {

namespace {

// Match Xbox 360 bitmask layout (rex::hid::PadButton).
constexpr uint16_t kPadDPadUp = 0x0001;
constexpr uint16_t kPadDPadDown = 0x0002;
constexpr uint16_t kPadDPadLeft = 0x0004;
constexpr uint16_t kPadDPadRight = 0x0008;
constexpr uint16_t kPadStart = 0x0010;
constexpr uint16_t kPadBack = 0x0020;
constexpr uint16_t kPadLeftThumb = 0x0040;
constexpr uint16_t kPadRightThumb = 0x0080;
constexpr uint16_t kPadLeftShoulder = 0x0100;
constexpr uint16_t kPadRightShoulder = 0x0200;
constexpr uint16_t kPadGuide = 0x0400;
constexpr uint16_t kPadA = 0x1000;
constexpr uint16_t kPadB = 0x2000;
constexpr uint16_t kPadX = 0x4000;
constexpr uint16_t kPadY = 0x8000;

uint16_t ButtonForKeyCode(int32_t key_code) noexcept {
  switch (key_code) {
    case kKeyDpadUp: return kPadDPadUp;
    case kKeyDpadDown: return kPadDPadDown;
    case kKeyDpadLeft: return kPadDPadLeft;
    case kKeyDpadRight: return kPadDPadRight;
    case kKeyButtonStart: return kPadStart;
    case kKeyButtonSelect: return kPadBack;
    case kKeyButtonThumbL: return kPadLeftThumb;
    case kKeyButtonThumbR: return kPadRightThumb;
    case kKeyButtonL1: return kPadLeftShoulder;
    case kKeyButtonR1: return kPadRightShoulder;
    case kKeyButtonMode: return kPadGuide;
    case kKeyButtonA: return kPadA;
    case kKeyButtonB: return kPadB;
    case kKeyButtonX: return kPadX;
    case kKeyButtonY: return kPadY;
    default: return 0;
  }
}

int16_t FloatToAxis(float v) noexcept {
  if (!std::isfinite(v)) {
    return 0;
  }
  const float clamped = std::clamp(v, -1.0f, 1.0f);
  const float scaled = clamped < 0.0f ? clamped * 32768.0f : clamped * 32767.0f;
  return static_cast<int16_t>(std::clamp(scaled, -32768.0f, 32767.0f));
}

uint8_t FloatToTrigger(float v) noexcept {
  if (!std::isfinite(v)) {
    return 0;
  }
  const float clamped = std::clamp(v, 0.0f, 1.0f);
  return static_cast<uint8_t>(std::lround(clamped * 255.0f));
}

}  // namespace

void LooseGamepadState::OnKey(int32_t key_code, bool down) noexcept {
  std::lock_guard lock(mutex_);
  active_.store(true, std::memory_order_release);
  if (down) {
    if (key_code == kKeyButtonL2) {
      has_real_input_.store(true, std::memory_order_release);
      digital_lt_ = true;
      return;
    }
    if (key_code == kKeyButtonR2) {
      has_real_input_.store(true, std::memory_order_release);
      digital_rt_ = true;
      return;
    }
  } else {
    if (key_code == kKeyButtonL2) {
      digital_lt_ = false;
      return;
    }
    if (key_code == kKeyButtonR2) {
      digital_rt_ = false;
      return;
    }
  }
  const uint16_t bit = ButtonForKeyCode(key_code);
  if (bit == 0) {
    return;
  }
  if (down) {
    has_real_input_.store(true, std::memory_order_release);
    key_buttons_ = static_cast<uint16_t>(key_buttons_ | bit);
  } else {
    key_buttons_ = static_cast<uint16_t>(key_buttons_ & ~bit);
  }
}

void LooseGamepadState::OnAxes(float lx, float ly, float rx, float ry, float lt, float rt, float hx,
                               float hy) noexcept {
  std::lock_guard lock(mutex_);
  active_.store(true, std::memory_order_release);
  thumb_lx_ = FloatToAxis(lx);
  thumb_ly_ = FloatToAxis(-ly);  // Android Y grows down; Xbox Y grows up.
  thumb_rx_ = FloatToAxis(rx);
  thumb_ry_ = FloatToAxis(-ry);
  analog_lt_ = FloatToTrigger(lt);
  analog_rt_ = FloatToTrigger(rt);

  uint16_t hat = 0;
  if (hx <= -0.5f) hat |= kPadDPadLeft;
  if (hx >= 0.5f) hat |= kPadDPadRight;
  if (hy <= -0.5f) hat |= kPadDPadUp;
  if (hy >= 0.5f) hat |= kPadDPadDown;
  hat_buttons_ = hat;
  if (hat != 0 || std::fabs(lx) >= 0.35f || std::fabs(ly) >= 0.35f || std::fabs(rx) >= 0.35f ||
      std::fabs(ry) >= 0.35f || lt >= 0.25f || rt >= 0.25f) {
    has_real_input_.store(true, std::memory_order_release);
  }
}

void LooseGamepadState::ReleaseAll() noexcept {
  std::lock_guard lock(mutex_);
  key_buttons_ = 0;
  hat_buttons_ = 0;
  digital_lt_ = false;
  digital_rt_ = false;
  analog_lt_ = 0;
  analog_rt_ = 0;
  thumb_lx_ = 0;
  thumb_ly_ = 0;
  thumb_rx_ = 0;
  thumb_ry_ = 0;
}

void LooseGamepadState::Disconnect() noexcept {
  std::lock_guard lock(mutex_);
  active_.store(false, std::memory_order_release);
  has_real_input_.store(false, std::memory_order_release);
  key_buttons_ = 0;
  hat_buttons_ = 0;
  digital_lt_ = false;
  digital_rt_ = false;
  analog_lt_ = 0;
  analog_rt_ = 0;
  thumb_lx_ = 0;
  thumb_ly_ = 0;
  thumb_rx_ = 0;
  thumb_ry_ = 0;
}

void LooseGamepadState::SetAndroidPhysicalPad(bool connected, std::string name, uint16_t vendor_id,
                                              uint16_t product_id) {
  std::lock_guard lock(mutex_);
  android_pad_.connected = connected;
  if (connected) {
    android_pad_.name = name.empty() ? std::string("Android gamepad") : std::move(name);
    android_pad_.vendor_id = vendor_id;
    android_pad_.product_id = product_id;
  } else {
    android_pad_.name.clear();
    android_pad_.vendor_id = 0;
    android_pad_.product_id = 0;
  }
}

AndroidPhysicalPadInfo LooseGamepadState::AndroidPhysicalPad() const {
  std::lock_guard lock(mutex_);
  return android_pad_;
}

LoosePadReading LooseGamepadState::Read() const noexcept {
  std::lock_guard lock(mutex_);
  LoosePadReading out;
  out.buttons = static_cast<uint16_t>(key_buttons_ | hat_buttons_);
  out.left_trigger = digital_lt_ ? uint8_t{255} : analog_lt_;
  out.right_trigger = digital_rt_ ? uint8_t{255} : analog_rt_;
  out.thumb_lx = thumb_lx_;
  out.thumb_ly = thumb_ly_;
  out.thumb_rx = thumb_rx_;
  out.thumb_ry = thumb_ry_;
  return out;
}

LooseGamepadState& LooseGamepad() {
  static auto* const instance = new LooseGamepadState();
  return *instance;
}

}  // namespace wos::hid_bridge

#if defined(__ANDROID__)
extern "C" {

JNIEXPORT void JNICALL Java_io_github_nazatric_wos_MainActivity_nativeLooseKey(JNIEnv*, jclass,
                                                                              jint key_code,
                                                                              jboolean down) {
  wos::hid_bridge::LooseGamepad().OnKey(static_cast<int32_t>(key_code), down == JNI_TRUE);
}

JNIEXPORT void JNICALL Java_io_github_nazatric_wos_MainActivity_nativeLooseAxes(
    JNIEnv*, jclass, jfloat lx, jfloat ly, jfloat rx, jfloat ry, jfloat lt, jfloat rt, jfloat hx,
    jfloat hy) {
  wos::hid_bridge::LooseGamepad().OnAxes(lx, ly, rx, ry, lt, rt, hx, hy);
}

JNIEXPORT void JNICALL Java_io_github_nazatric_wos_MainActivity_nativeLooseRelease(JNIEnv*,
                                                                                  jclass) {
  wos::hid_bridge::LooseGamepad().ReleaseAll();
}

JNIEXPORT void JNICALL Java_io_github_nazatric_wos_MainActivity_nativeLooseDisconnect(JNIEnv*,
                                                                                     jclass) {
  wos::hid_bridge::LooseGamepad().Disconnect();
}

JNIEXPORT void JNICALL Java_io_github_nazatric_wos_MainActivity_nativeSetAndroidGamepad(
    JNIEnv* env, jclass, jboolean connected, jstring name, jint vendor_id, jint product_id) {
  std::string dev_name;
  if (connected == JNI_TRUE && name != nullptr) {
    const char* utf = env->GetStringUTFChars(name, nullptr);
    if (utf != nullptr) {
      dev_name.assign(utf);
      env->ReleaseStringUTFChars(name, utf);
    }
  }
  wos::hid_bridge::LooseGamepad().SetAndroidPhysicalPad(
      connected == JNI_TRUE, std::move(dev_name), static_cast<uint16_t>(vendor_id & 0xFFFF),
      static_cast<uint16_t>(product_id & 0xFFFF));
}

}  // extern "C"
#endif
