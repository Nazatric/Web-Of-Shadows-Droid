#include "touch/module.h"

#include <array>

#include <rex/driver_registration.h>
#include <rex/logging/log_category.h>

#include "touch/driver.h"
#include "touch/log.h"

namespace wos::touch {

namespace {

std::unique_ptr<rex::IDriver> CreateDriver() { return CreateTouchDriver(); }

// Declared static so the span stays valid: the input system reads it once per driver selection.
const rex::DriverRegistration kRegistrations[] = {
    {rex::DriverType::kInput, kDriverName, rex::GraphicsFamily::kNone, &CreateDriver},
};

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

void TouchInputModule::Shutdown() {}

rex::IInterface* TouchInputModule::QueryInterface(std::string_view name, rex::u32 version) {
  return rex::FindModuleInterface<rex::IDriverModule>(*this, name, version);
}

std::span<const rex::DriverRegistration> TouchInputModule::GetDrivers() const { return kRegistrations; }

}  // namespace wos::touch
