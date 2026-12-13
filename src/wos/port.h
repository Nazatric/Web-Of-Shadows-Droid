// The host-side port logic, independent of the generated title code so it builds and tests on its
// own: settings defaults, the touch module, the overlay and its listener, and the runtime hooks.
// main.cpp's TitleApp subclass forwards its lifecycle steps here.

#pragma once

#include <memory>
#include <optional>
#include <vector>

#include <rex/cli.h>
#include <rex/gpu/graphics_system.h>
#include <rex/kernel/title_runtime.h>
#include <rex/module.h>
#include <rex/settings_registry.h>
#include <rex/input_keys.h>
#include <rex/ui/ui_event.h>
#include <rex/ui/ui_system.h>
#include <rex/utility.h>

#include "wos/paths.h"

namespace wos {

class Port final {
 public:
  Port();
  ~Port();

  /** True when the player configured Native Plume Vulkan instead of emulated Xenos. */
  bool UseNativeRenderer() const noexcept;

  /** App::OnConfigure: register the touch settings and set the port's title-layer defaults. */
  [[nodiscard]] rex::Result<void> Configure(rex::SettingsRegistry& settings);
  /** App::GetActions: the host path actions, see paths.h. */
  std::span<const rex::CLIAction> Actions() const;
  /** App::OnAction. */
  [[nodiscard]] rex::Result<void> Action(const rex::CLIActionHit& hit);
  /** App::OnRegisterModules: adds the touch code module. */
  void RegisterModules(std::vector<rex::IModule*>& modules);
  /** App::OnInit: adds the overlay, font, and listener. The window is open. */
  [[nodiscard]] rex::Result<void> Init(rex::ui::IUISystem& ui,
                                       rex::gpu::IGraphicsSystem* graphics = nullptr);
  /** TitleApp::OnTitleLaunch: after the title loaded, before it runs. */
  [[nodiscard]] rex::Result<void> TitleLaunch(rex::kernel::TitleRuntime& title);
  /** App::OnShutdown. */
  void Shutdown();

 private:
  void SetTitleDefault(rex::SettingsRegistry& settings, std::string_view name, std::string_view text,
                       bool log_failure);
  /** The app's folder, and the LOGS folder beside it where the player can read the logs. */
  void SetAppRoot(rex::SettingsRegistry& settings, const std::filesystem::path& root);

  std::unique_ptr<rex::IModule> touch_module_;
  std::unique_ptr<rex::ui::IUIEventListener> touch_listener_;
  std::unique_ptr<rex::ScopeGuard> listener_guard_;
  HostPaths paths_;
  bool title_loaded_ = false;
};

}  // namespace wos
