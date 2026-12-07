// The touch pad as an input driver: one virtual Xbox 360 pad whose state is the touch state.

#pragma once

#include <memory>
#include <string_view>

#include <rex/driver.h>
#include <rex/hid/input_driver.h>
#include <rex/hid/pad.h>
#include <rex/result.h>

namespace wos::touch {

/** The name players select the driver by in hid.drivers. */
inline constexpr std::string_view kDriverName = "touch";

class TouchInputDriver final : public rex::hid::IInputDriver {
 public:
  /** Fixed, nonzero ids: the input system keys devices by them. */
  static constexpr rex::u64 kDeviceID = 0x544F5543483031ULL;              // "TOUCH01"
  static constexpr rex::u64 kLooseGamepadDeviceID = 0x4D495549504144ULL;  // "MIUIPAD"

  std::string_view GetName() const override { return kDriverName; }
  [[nodiscard]] rex::Result<void> Initialize(rex::IDriverContext& context) override;
  void Shutdown() override;

  rex::u64 GetDeviceRevision() const override;
  void EnumerateDevices(std::vector<rex::hid::PadDevice>& out) override;
  [[nodiscard]] rex::Result<rex::hid::PadState> GetDeviceState(rex::hid::PadDeviceID id) override;
  [[nodiscard]] rex::Result<rex::hid::PadCapabilities> GetDeviceCapabilities(
      rex::hid::PadDeviceID id) override;
  [[nodiscard]] rex::Result<void> SetDeviceVibration(
      rex::hid::PadDeviceID id, const rex::hid::PadVibration& vibration) override;
};

std::unique_ptr<rex::IDriver> CreateTouchDriver();

}  // namespace wos::touch
