// Loose-gamepad bridge for Android OEM controller services (for example MIUI/HyperOS) that wrap
// Bluetooth gamepads in a virtual InputDevice rejected by SDLControllerManager.isDeviceSDLJoystick.
// Receives Android KeyEvent / MotionEvent values over JNI and exposes a clean Xbox 360 pad state.

#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

namespace wos::hid_bridge {

struct AndroidPhysicalPadInfo {
  bool connected = false;
  std::string name;
  uint16_t vendor_id = 0;
  uint16_t product_id = 0;
};

struct LoosePadReading {
  uint16_t buttons = 0;
  uint8_t left_trigger = 0;
  uint8_t right_trigger = 0;
  int16_t thumb_lx = 0;
  int16_t thumb_ly = 0;
  int16_t thumb_rx = 0;
  int16_t thumb_ry = 0;
};

// Standard Android android.view.KeyEvent keycodes mapped to Xbox 360 buttons.
enum AndroidKeyCode : int32_t {
  kKeyDpadUp = 19,
  kKeyDpadDown = 20,
  kKeyDpadLeft = 21,
  kKeyDpadRight = 22,
  kKeyButtonA = 96,
  kKeyButtonB = 97,
  kKeyButtonX = 99,
  kKeyButtonY = 100,
  kKeyButtonL1 = 102,
  kKeyButtonR1 = 103,
  kKeyButtonL2 = 104,
  kKeyButtonR2 = 105,
  kKeyButtonThumbL = 106,
  kKeyButtonThumbR = 107,
  kKeyButtonStart = 108,
  kKeyButtonSelect = 109,
  kKeyButtonMode = 110,
};

class LooseGamepadState {
 public:
  void OnKey(int32_t key_code, bool down) noexcept;
  void OnAxes(float lx, float ly, float rx, float ry, float lt, float rt, float hx,
              float hy) noexcept;
  void ReleaseAll() noexcept;
  void Disconnect() noexcept;

  bool IsActive() const noexcept { return active_.load(std::memory_order_acquire); }
  bool HasRealInput() const noexcept { return has_real_input_.load(std::memory_order_acquire); }
  void SetAndroidPhysicalPad(bool connected, std::string name = {}, uint16_t vendor_id = 0,
                             uint16_t product_id = 0);
  AndroidPhysicalPadInfo AndroidPhysicalPad() const;
  LoosePadReading Read() const noexcept;

 private:
  mutable std::mutex mutex_;
  std::atomic<bool> active_{false};
  std::atomic<bool> has_real_input_{false};
  AndroidPhysicalPadInfo android_pad_;
  uint16_t key_buttons_ = 0;
  uint16_t hat_buttons_ = 0;
  bool digital_lt_ = false;
  bool digital_rt_ = false;
  uint8_t analog_lt_ = 0;
  uint8_t analog_rt_ = 0;
  int16_t thumb_lx_ = 0;
  int16_t thumb_ly_ = 0;
  int16_t thumb_rx_ = 0;
  int16_t thumb_ry_ = 0;
};

LooseGamepadState& LooseGamepad();

}  // namespace wos::hid_bridge
