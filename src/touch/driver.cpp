#include "touch/driver.h"

#include <rex/hid/pad.h>
#include <rex/logging/log_category.h>
#include <rex/settings_registry.h>

#include "touch/controls.h"
#include "touch/settings.h"
#include "wos/loose_gamepad.h"

namespace wos::touch {

namespace {

rex::hid::PadCapabilities TouchCapabilities() {
  rex::hid::PadCapabilities caps;
  caps.subtype = 0x01;  // a standard gamepad, as the title API reports it
  caps.flags = 0;
  caps.supported.buttons = static_cast<rex::u16>(
      rex::hid::kPadDPadUp | rex::hid::kPadDPadDown | rex::hid::kPadDPadLeft | rex::hid::kPadDPadRight |
      rex::hid::kPadStart | rex::hid::kPadBack | rex::hid::kPadLeftThumb | rex::hid::kPadRightThumb |
      rex::hid::kPadLeftShoulder | rex::hid::kPadRightShoulder | rex::hid::kPadA | rex::hid::kPadB |
      rex::hid::kPadX | rex::hid::kPadY);
  caps.supported.left_trigger = 255;
  caps.supported.right_trigger = 255;
  caps.supported.thumb_lx = 32767;
  caps.supported.thumb_ly = 32767;
  caps.supported.thumb_rx = 32767;
  caps.supported.thumb_ry = 32767;
  caps.motors.left_motor = 0;   // a screen does not rumble
  caps.motors.right_motor = 0;
  return caps;
}

}  // namespace

rex::Result<void> TouchInputDriver::Initialize(rex::IDriverContext& context) {
  static_cast<void>(context);
  REXLOG_INFO("touch: input driver '{}' selected", kDriverName);
  return rex::Ok();
}

void TouchInputDriver::Shutdown() {}

rex::u64 TouchInputDriver::GetDeviceRevision() const {
  // Re-enumerate when touch controls toggle OR when a loose OEM Android gamepad first appears.
  // The virtual touch pad disappears entirely while a physical controller is connected.
  const bool virtual_pad_on = !Controls().PhysicalControllerConnected() &&
                              (Settings().enabled.Get() || Controls().UiTouchAllowed());
  const rex::u64 touch_bit = virtual_pad_on ? 1ULL : 0ULL;
  const rex::u64 loose_bit = wos::hid_bridge::LooseGamepad().IsActive() ? 2ULL : 0ULL;
  return touch_bit | loose_bit;
}

void TouchInputDriver::EnumerateDevices(std::vector<rex::hid::PadDevice>& out) {
  out.clear();
  if (!Controls().PhysicalControllerConnected() &&
      (Settings().enabled.Get() || Controls().UiTouchAllowed())) {
    rex::hid::PadDevice device;
    device.id.value = kDeviceID;
    device.name = "Touch controls";
    device.info.type = rex::hid::PadType::kX360;
    out.push_back(std::move(device));
  }
  if (wos::hid_bridge::LooseGamepad().IsActive()) {
    rex::hid::PadDevice loose;
    loose.id.value = kLooseGamepadDeviceID;
    loose.name = "Android controller bridge";
    loose.info.type = rex::hid::PadType::kX360;
    out.push_back(std::move(loose));
  }
}

rex::Result<rex::hid::PadState> TouchInputDriver::GetDeviceState(rex::hid::PadDeviceID id) {
  if (id.value == kLooseGamepadDeviceID) {
    if (!wos::hid_bridge::LooseGamepad().IsActive()) {
      return rex::Err<rex::hid::PadState>(rex::ErrorCategory::kNotFound,
                                          "the loose controller bridge is inactive");
    }
    const auto reading = wos::hid_bridge::LooseGamepad().Read();
    if (reading.buttons != 0 || reading.left_trigger != 0 || reading.right_trigger != 0 ||
        reading.thumb_lx != 0 || reading.thumb_ly != 0 || reading.thumb_rx != 0 ||
        reading.thumb_ry != 0) {
      // Real pad activity: the contextual UI should show controller glyphs ("A", "B") from now on.
      Controls().NotifyControllerInput();
    }
    rex::hid::PadState pad;
    pad.buttons = reading.buttons;
    pad.left_trigger = reading.left_trigger;
    pad.right_trigger = reading.right_trigger;
    pad.thumb_lx = reading.thumb_lx;
    pad.thumb_ly = reading.thumb_ly;
    pad.thumb_rx = reading.thumb_rx;
    pad.thumb_ry = reading.thumb_ry;
    return pad;
  }
  if (id.value != kDeviceID || Controls().PhysicalControllerConnected() ||
      (!Settings().enabled.Get() && !Controls().UiTouchAllowed())) {
    return rex::Err<rex::hid::PadState>(rex::ErrorCategory::kNotFound, "the touch pad is not present");
  }
  const PadState state = Controls().Read();
  rex::hid::PadState pad;
  pad.buttons = state.buttons;
  pad.left_trigger = state.left_trigger;
  pad.right_trigger = state.right_trigger;
  pad.thumb_lx = state.thumb_lx;
  pad.thumb_ly = state.thumb_ly;
  pad.thumb_rx = state.thumb_rx;
  pad.thumb_ry = state.thumb_ry;
  return pad;
}

rex::Result<rex::hid::PadCapabilities> TouchInputDriver::GetDeviceCapabilities(
    rex::hid::PadDeviceID id) {
  if (id.value != kDeviceID && id.value != kLooseGamepadDeviceID) {
    return rex::Err<rex::hid::PadCapabilities>(rex::ErrorCategory::kNotFound,
                                               "the touch pad is not present");
  }
  return TouchCapabilities();
}

rex::Result<void> TouchInputDriver::SetDeviceVibration(rex::hid::PadDeviceID id,
                                                       const rex::hid::PadVibration& vibration) {
  static_cast<void>(vibration);
  if (id.value != kDeviceID && id.value != kLooseGamepadDeviceID) {
    return rex::Err<void>(rex::ErrorCategory::kNotFound, "the touch pad is not present");
  }
  return rex::Ok();
}

std::unique_ptr<rex::IDriver> CreateTouchDriver() {
  return std::make_unique<TouchInputDriver>();
}

}  // namespace wos::touch
