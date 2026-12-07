// The touch pad as a code module: compiled into the host, registered by the app in
// OnRegisterModules. It serves IDriverModule so the input system finds the "touch" driver under
// that name in hid.drivers before it looks for a driver plugin.

#pragma once

#include <memory>
#include <span>

#include <rex/driver_module.h>
#include <rex/module.h>
#include <rex/result.h>

namespace wos::touch {

class TouchInputModule final : public rex::IModule, public rex::IDriverModule {
 public:
  std::string_view GetName() const override { return "wos-touch"; }
  [[nodiscard]] rex::Result<void> Connect(rex::IInterfaceFactory& factory) override;
  void Disconnect() override;
  [[nodiscard]] rex::Result<void> Init() override;
  void Shutdown() override;
  rex::IInterface* QueryInterface(std::string_view name, rex::u32 version) override;
  REX_MODULE_SERVES(::rex::IDriverModule)

  std::span<const rex::DriverRegistration> GetDrivers() const override;
};

std::unique_ptr<TouchInputModule> MakeTouchInputModule();

}  // namespace wos::touch
