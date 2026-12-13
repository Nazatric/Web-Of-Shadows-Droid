// The host entry point.
//
// Windows and Linux: REX_TITLE_APP_MAIN defines wWinMain / main and hands the steps to RunApp,
// which calls them in the order the SDK documents.
//
// Android: SDL's Java activity loads libmain.so and calls SDL_main on the thread it creates.
// SDL_main.h only declares SDL_main there (SDL_MAIN_NEEDED), so the entry is spelled out: the
// startup self-test runs first (startup_selftest.cpp), then exactly what REX_TITLE_APP_MAIN does,
// the arguments parsed by the SDK and handed to RunApp. RunApp first calls the two
// AndroidInitialize functions the SDK exports (rex::memory: ASharedMemory from libandroid.so;
// rex::platform: pthread_getname_np from libc.so), which its memory and thread code use from
// API 26. The window comes from SDL; SDK patch 0003 hands its ANativeWindow to the Vulkan
// presenter.

#include <rex/app/app.h>
#include <rex/app/title_app.h>
#include <rex/cli.h>
#include <rex/memory/virtual_memory.h>
#include <rex/platform/thread.h>
#include <rex/result.h>
#include "generated/wos/wos_init.h"
#include "startup_selftest.h"
#include "wos/boot_clock.h"
#include "wos/port.h"
#if defined(__ANDROID__)
#include <SDL3/SDL_main.h>
#endif

namespace {

class WoSApp final : public rex::app::TitleApp {
 public:
  WoSApp() : TitleApp(WOS_GAME_TITLE, kPPCImageConfig) {}

 protected:
  [[nodiscard]] rex::app::AppSysRequirements GetRequirements() const override {
    rex::app::AppSysRequirements req = TitleApp::GetRequirements();
    if (port_.UseNativeRenderer()) {
      req.graphics_family = rex::GraphicsFamily::kNone;
    }
    return req;
  }
  [[nodiscard]] rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    return port_.Configure(settings);
  }
  std::span<const rex::CLIAction> GetActions() const override { return port_.Actions(); }
  [[nodiscard]] rex::Result<void> OnAction(const rex::CLIActionHit& hit) override {
    return port_.Action(hit);
  }
  void OnRegisterModules(std::vector<rex::IModule*>& modules) override {
    port_.RegisterModules(modules);
  }
  [[nodiscard]] rex::Result<void> OnInit() override {
    rex::ui::IUISystem* ui = FindUI();
    return ui ? port_.Init(*ui, port_.UseNativeRenderer() ? nullptr : &GetGraphics()) : rex::Ok();
  }
  [[nodiscard]] rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime& title) override {
    return port_.TitleLaunch(title);
  }
  void OnShutdown() override { port_.Shutdown(); }

 private:
  wos::Port port_;
};

int RunApp(WoSApp& app, const rex::CLIArgList& args) {
#if defined(__ANDROID__)
  rex::memory::AndroidInitialize();
  rex::platform::AndroidInitialize();
#endif
  int exit_code = 1;
  wos::boot::Mark("platform hooks installed");
  const bool initialised = app.Init(args).has_value();
  wos::boot::Mark(initialised ? "app initialised (settings, window, device)"
                             : "app initialisation failed");
  if (initialised && app.LaunchTitle()) {
    wos::boot::Mark("title launched (guest modules ready)");
    app.Run();
  }
  exit_code = app.Shutdown();
#if defined(__ANDROID__)
  rex::platform::AndroidShutdown();
  rex::memory::AndroidShutdown();
#endif
  return exit_code;
}

}  // namespace

#if defined(__ANDROID__)
extern "C" __attribute__((visibility("default"))) int SDL_main(int argc, char** argv) {
  wos::boot::Mark("SDL_main entered");
  wos::LogStartupSelfTest(argc, argv);
  wos::boot::Mark("startup self-test done");
  return ::rex::app::detail::RunGuarded([&] {
    const rex::CLIArgList args = rex::CLIArgList::Parse(argc, argv);
    wos::boot::Mark("command line parsed");
    WoSApp app;
    return RunApp(app, args);
  });
}
#else
REX_TITLE_APP_MAIN(WoSApp, RunApp)
#endif
