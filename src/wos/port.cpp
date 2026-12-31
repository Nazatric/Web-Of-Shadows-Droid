#include "wos/port.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <string>
#include <string_view>

#include <imgui.h>

#include <rex/logging/log_category.h>
#include <rex/path_settings.h>
#include <rex/setting.h>
#include <rex/string/text.h>

#include "hooks/hooks.h"
#include "wos/boot_clock.h"
#include "wos/gpu_driver_ui.h"
#include "wos/menu_font.h"
#include "touch/controller_mode.h"
#include "touch/controls.h"
#include "touch/listener.h"
#include "touch/module.h"
#include "touch/overlay.h"
#include "touch/settings.h"
#include "wos/loose_gamepad.h"
#include "wos/tex_mods.h"
#include "wos/tpf_loader.h"
#include "wos/video_settings.h"
#if defined(WOS_ENABLE_NATIVE_RENDERER)
#include "gpu/native/native_renderer.h"
#endif

namespace wos {

namespace {

const rex::CLIAction kActions[] = {
    {kActionHostRoot, "Folder for the app's files (Android: the internal storage folder)"},
    {kActionHostGame, "Folder with the game files (Android: the shared storage folder)"},
    {kActionGpuDriverDir, "Folder holding a custom Android Vulkan GPU driver"},
    {kActionGpuDriverName, "Library name of the custom Android Vulkan GPU driver"},
    {kActionGpuDriverId, "Identifier of the custom GPU driver for PSO cache keys"},
    {kActionGpuDriverHook, "Folder holding the libadrenotools hook libraries"},
    {kActionGpuDriverTmp, "Writable temp folder for the custom GPU driver loader"},
    {kActionGpuDriverReady, "Sentinel file written after the first presented frame"},
    {kActionGpuInbox, "Folder players drop custom GPU driver packages into"},
    {kActionGpuRequest, "App-private file for the pending GPU driver selection"},
    {kActionGpuCurrentLabel, "Display name of the active custom GPU driver"},
};

void LoadCrispOverlayFont(rex::ui::IUISystem& ui) {
  if (ui.IsHeadless()) {
    return;
  }
  const rex::ui::WindowSize win = ui.GetWindowSize();
  ImGuiIO& io = ui.GetImGuiIO();
  float density = 1.0f;
  if (win.width_px > 0 && io.DisplaySize.x > 0.0f) {
    density = static_cast<float>(win.width_px) / io.DisplaySize.x;
  }
  // The bundled face is the menu's typeface: a vector source that ImGui rasters at
  // `kMenuBodySize * density` device pixels, with DisplayFramebufferScale set to that density so
  // the projection lands every glyph on whole pixels of the swap chain.
  if (wos::ui::LoadMenuFont(io, density)) {
    REXLOG_INFO("wos: menu typography ready ({}x{} window, {}x{} logical draw space)",
                win.width_px, win.height_px, static_cast<int>(io.DisplaySize.x),
                static_cast<int>(io.DisplaySize.y));
    return;
  }

  // Fallback for a build whose blob is broken: the panel still needs readable text, so take the
  // first system face that loads. It is not the shipped typeface, but it is a vector face.
  const int oversample = std::clamp(static_cast<int>(std::lround(density)), 2, 4);
  static constexpr std::array<const char*, 7> kFontCandidates = {
#if defined(__ANDROID__)
      "/system/fonts/RobotoStatic-Regular.ttf",
      "/system/fonts/Roboto-Regular.ttf",
      "/system/fonts/DroidSans.ttf",
      "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
      nullptr,
      nullptr,
      nullptr,
#elif defined(_WIN32)
      "C:\\Windows\\Fonts\\segoeui.ttf",
      "C:\\Windows\\Fonts\\arial.ttf",
      nullptr,
      nullptr,
      nullptr,
      nullptr,
      nullptr,
#else
      "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
      "/usr/share/fonts/TTF/DejaVuSans.ttf",
      "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
      "/system/fonts/RobotoStatic-Regular.ttf",
      "/system/fonts/Roboto-Regular.ttf",
      nullptr,
      nullptr,
#endif
  };

  io.DisplayFramebufferScale = ImVec2(density, density);
  ImFontAtlas& fonts = ui.GetFonts();
  for (const char* path : kFontCandidates) {
    if (!path) {
      continue;
    }
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
      continue;
    }
    ImFontConfig cfg;
    cfg.OversampleH = oversample;
    cfg.OversampleV = oversample;
    cfg.PixelSnapH = false;
    static const ImWchar kLatinRanges[] = {0x0020, 0x00FF, 0};
    if (ImFont* loaded =
            fonts.AddFontFromFileTTF(path, wos::ui::kMenuBodySize, &cfg, kLatinRanges)) {
      io.FontDefault = loaded;
      REXLOG_INFO("wos: loaded fallback vector UI font '{}' (oversample {}x, density {:.2f}x)",
                  path, oversample, density);
      return;
    }
  }
}


}  // namespace

Port::Port() = default;

Port::~Port() = default;

void Port::SetTitleDefault(rex::SettingsRegistry& settings, std::string_view name,
                           std::string_view text, bool log_failure) {
  if (auto set = settings.SetText(rex::SettingLayer::kTitle, name, text); !set && log_failure) {
    REXLOG_WARN("wos: could not default {}: {}", name, set.error().message);
  }
}

void Port::SetAppRoot(rex::SettingsRegistry& settings, const std::filesystem::path& root) {
  // The SDK's default log folder is <app.root>/logs; the host's folder names it LOGS, so a player
  // with a file manager finds the game's log next to the launcher's.
  SetTitleDefault(settings, "app.root", rex::string::PathToUTF8(root), true);
  SetTitleDefault(settings, "app.log_root", rex::string::PathToUTF8(root / "LOGS"), true);
  // Enable persistent SPIR-V / Xenos shader storage so Vulkan pipelines do not recompile on every run.
  std::error_code ec;
  const std::filesystem::path cache_dir = root / "cache";
  std::filesystem::create_directories(cache_dir, ec);
  SetTitleDefault(settings, "app.cache_root", rex::string::PathToUTF8(cache_dir), true);
}

rex::Result<void> Port::Configure(rex::SettingsRegistry& settings) {
  if (auto registered = settings.Register(touch::Settings()); !registered) {
    return registered;
  }
  if (auto registered = settings.Register(Video()); !registered) {
    return registered;
  }

  // The touch pad first in hid.drivers, then the SDK's SDL3 driver for USB and Bluetooth pads.
  // The input system serves a driver a connected code module registers before it looks for a
  // plugin of the same name, so "touch" never reaches a plugin lookup.
#if defined(__ANDROID__)
  SetTitleDefault(settings, "hid.drivers", "touch,sdl3", true);
  // Android devices often only expose 2-channel streams; default the mix to stereo on the title
  // layer so a saved user override still wins when the config file loads.
  SetTitleDefault(settings, "apu.force_stereo", "true", false);
#elif defined(_WIN32)
  SetTitleDefault(settings, "hid.drivers", WOS_TOUCH_DEFAULT_ENABLED ? "touch,xinput,sdl3" : "xinput,sdl3", true);
  SetTitleDefault(settings, "hid.mnk_mode", "true", false);
  SetTitleDefault(settings, "hid.mnk_mouse", "true", false);
#else
  SetTitleDefault(settings, "hid.drivers", WOS_TOUCH_DEFAULT_ENABLED ? "touch,sdl3" : "sdl3", true);
  SetTitleDefault(settings, "hid.mnk_mode", "true", false);
  SetTitleDefault(settings, "hid.mnk_mouse", "true", false);
#endif
  // Every pad, the touch pad included, feeds user 0: the game has one player.
  SetTitleDefault(settings, "hid.shared_pads", "true", false);

  // Keep INFO-level state transitions (UI mode, loading gates) flushed immediately to disk on Android
  // so force-closes never leave truncated diagnostic logs in RAM.
  SetTitleDefault(settings, "log.flush_level", "info", false);
  // Upstream Web of Shadows issues draw calls / shader textures with invalid fetch constants;
  // ReXGlue drops those draws/textures when false (see PORTING_ANALYSIS.md).
  SetTitleDefault(settings, "gpu.xenos.allow_invalid_fetch_constants", "true", false);

#if defined(__ANDROID__)
  // Performance-first Mali-G720 / mobile defaults: disable expensive GPU->CPU memexport
  // readbacks, halve EDRAM MSAA/gamma RT bandwidth, and skip forced anisotropic filtering while
  // preserving the exact flags required for Bink FMV / 2D UI buffer updates
  // (clear_memory_page_state=true, execute_unclipped_draw_vs_on_cpu=true, and
  // gpu.vulkan.async_skip_incomplete_frames=false).
  SetTitleDefault(settings, "gpu.vulkan.async_skip_incomplete_frames", "false", false);
  SetTitleDefault(settings, "gpu.vulkan.pipeline_creation_threads", "2", false);
  SetTitleDefault(settings, "gpu.vulkan.allow_present_mode_mailbox", "true", false);
  SetTitleDefault(settings, "gpu.vsync", "false", false);
  SetTitleDefault(settings, "gpu.frame_limit", "60", false);
  SetTitleDefault(settings, "gpu.vblank_rate", "60.0", false);
  SetTitleDefault(settings, "gpu.xenos.occlusion_query_enable", "false", false);
  SetTitleDefault(settings, "gpu.xenos.readback_memexport", "false", false);
  SetTitleDefault(settings, "gpu.xenos.native_2x_msaa", "false", false);
  SetTitleDefault(settings, "gpu.xenos.gamma_render_target_as_unorm16", "false", false);
  SetTitleDefault(settings, "gpu.anisotropic_override", "0", false);
#endif

  // Paths reach the settings as UTF-8 text, whatever the native encoding is.
  if (!paths_.app_root.empty()) {
    SetAppRoot(settings, paths_.app_root);
  }
  if (paths_.game_root) {
    SetTitleDefault(settings, "title.game_root", rex::string::PathToUTF8(*paths_.game_root), true);
  } else if (auto game = DesktopGameFolder()) {
    SetTitleDefault(settings, "title.game_root", rex::string::PathToUTF8(*game), false);
  }

  // The launcher's arguments (--wos-host-root, --wos-host-game) arrive after this, in Action.
  REXLOG_INFO("wos: title defaults set (game root '{}', app root '{}' before the command line)",
              paths_.game_root ? rex::string::PathToUTF8(*paths_.game_root) : std::string{"<sdk default>"},
              paths_.app_root.empty() ? std::string{"<sdk default>"} : rex::string::PathToUTF8(paths_.app_root));
  return rex::Ok();
}

std::span<const rex::CLIAction> Port::Actions() const { return kActions; }

rex::Result<void> Port::Action(const rex::CLIActionHit& hit) {
  if (hit.action.name == kActionHostRoot) {
    paths_.app_root = hit.option.value ? std::filesystem::path(*hit.option.value) : std::filesystem::path{};
  } else if (hit.action.name == kActionHostGame) {
    paths_.game_root = hit.option.value ? std::optional<std::filesystem::path>(std::filesystem::path(*hit.option.value))
                                       : std::nullopt;
  } else if (hit.action.name == kActionGpuDriverDir) {
    paths_.gpu_driver_dir = hit.option.value ? *hit.option.value : std::string{};
  } else if (hit.action.name == kActionGpuDriverName) {
    paths_.gpu_driver_name = hit.option.value ? *hit.option.value : std::string{};
  } else if (hit.action.name == kActionGpuDriverId) {
    paths_.gpu_driver_id = hit.option.value ? *hit.option.value : std::string{};
  } else if (hit.action.name == kActionGpuDriverHook) {
    paths_.gpu_driver_hook = hit.option.value ? *hit.option.value : std::string{};
  } else if (hit.action.name == kActionGpuDriverTmp) {
    paths_.gpu_driver_tmp = hit.option.value ? *hit.option.value : std::string{};
  } else if (hit.action.name == kActionGpuDriverReady) {
    paths_.gpu_driver_ready = hit.option.value ? *hit.option.value : std::string{};
  } else if (hit.action.name == kActionGpuInbox) {
    paths_.gpu_inbox = hit.option.value ? *hit.option.value : std::string{};
  } else if (hit.action.name == kActionGpuRequest) {
    paths_.gpu_request = hit.option.value ? *hit.option.value : std::string{};
  } else if (hit.action.name == kActionGpuCurrentLabel) {
    paths_.gpu_current_label = hit.option.value ? *hit.option.value : std::string{};
  } else {
    return rex::Err<void>(rex::ErrorCategory::kConfig,
                          std::string{"unknown action --"} + std::string(hit.action.name));
  }
  // Written after the title layer of OnConfigure, still below the config file, the environment and
  // the command line: the layers are ranks, not the order of the writes.
  rex::SettingsRegistry& settings = REX_SETTINGS();
  if (!paths_.app_root.empty()) {
    SetAppRoot(settings, paths_.app_root);
  }
  if (paths_.game_root) {
    SetTitleDefault(settings, "title.game_root", rex::string::PathToUTF8(*paths_.game_root), true);
  }
  auto &gpu_ui = GpuDriverUi();
  gpu_ui.inbox = paths_.gpu_inbox;
  gpu_ui.request = paths_.gpu_request;
  gpu_ui.current_id = paths_.gpu_driver_id;
  gpu_ui.current_label =
      !paths_.gpu_current_label.empty()
          ? paths_.gpu_current_label
          : (paths_.gpu_driver_id.empty() ? std::string{} : paths_.gpu_driver_id);
  REXLOG_INFO("wos: host folders from the command line: app root '{}', game root '{}'",
              paths_.app_root.empty() ? std::string{"<none>"} : rex::string::PathToUTF8(paths_.app_root),
              paths_.game_root ? rex::string::PathToUTF8(*paths_.game_root) : std::string{"<none>"});
  return rex::Ok();
}

void Port::RegisterModules(std::vector<rex::IModule*>& modules) {
  boot::Mark("registering title modules");
  touch_module_ = touch::MakeTouchInputModule();
  modules.push_back(touch_module_.get());
}

bool Port::UseNativeRenderer() const noexcept {
#if defined(WOS_ENABLE_NATIVE_RENDERER)
  return native_renderer::ShouldEnableAtBoot();
#else
  return false;
#endif
}

rex::Result<void> Port::Init(rex::ui::IUISystem& ui, rex::gpu::IGraphicsSystem* graphics) {
  SetActiveGraphicsSystem(graphics);
#if defined(WOS_ENABLE_NATIVE_RENDERER)
  if (UseNativeRenderer()) {
    native_renderer::ConfigureGpuDriver(
        paths_.gpu_driver_dir, paths_.gpu_driver_name, paths_.gpu_driver_id,
        paths_.gpu_driver_hook, paths_.gpu_driver_tmp, paths_.gpu_driver_ready);
    if (!native_renderer::Start(ui)) {
      return rex::Err<void>(rex::ErrorCategory::kRuntime,
                            "Native Plume Vulkan renderer failed to initialize");
    }
  }
#endif
  LoadCrispOverlayFont(ui);
  boot::Mark("UI font ready");
  const rex::ui::OverlayConfig overlays[] = {
      {touch::kOverlayName, rex::KeyChord{}, &touch::TouchOverlay::Create},
  };
  if (auto added = ui.AddOverlays(overlays); !added) {
    return added;
  }
  touch_listener_ = std::make_unique<touch::TouchListener>();
  listener_guard_ = std::make_unique<rex::ScopeGuard>(ui.AddEventListener(*touch_listener_));
  // Keep the overlay registered & active even if touch controls are toggled off so Options-menu
  // integration and dynamic aspect/video sync keep working for physical-controller players too.
  ui.ShowOverlay(touch::kOverlayName, true);
  boot::Mark("touch overlay registered");
  {
    const std::filesystem::path app_root =
        !paths_.app_root.empty() ? paths_.app_root
                                 : REX_PATHS().config_file.Get().parent_path();
    const std::filesystem::path game_root =
        paths_.game_root && !paths_.game_root->empty() ? *paths_.game_root
                                                       : (app_root / "game");
    const std::filesystem::path cache_root = REX_PATHS().cache_root.Get();
    const std::filesystem::path mods_root = app_root / "mods";
    const std::filesystem::path legacy_tex = app_root / "user" / "mods" / "textures";
    wos::mods::Initialize(mods_root, game_root, cache_root, legacy_tex);
    const auto found_mods = wos::mods::ListMods();
    REXLOG_INFO("wos: [texmods] scanned {} -> {} mod(s) found", mods_root.string(),
                found_mods.size());
    const auto tpf_summary = wos::mods::tpf::GetSummary();
    if (tpf_summary.loaded_mods > 0 || tpf_summary.active_overrides > 0) {
      REXLOG_INFO("wos: [tpf] summary: loaded {} .tpf mods, {} active overrides, {} applied",
                  tpf_summary.loaded_mods, tpf_summary.active_overrides, tpf_summary.applied);
    }
  }
  touch::StartPhysicalControllerMonitor();
  {
    const auto android_pad = wos::hid_bridge::LooseGamepad().AndroidPhysicalPad();
    touch::SetAndroidGamepadConnected(android_pad.connected, android_pad.name,
                                      android_pad.vendor_id, android_pad.product_id);
    touch::SetLooseGamepadConnected(wos::hid_bridge::LooseGamepad().HasRealInput());
  }
#if defined(WOS_ENABLE_NATIVE_RENDERER)
  if (native_renderer::Enabled()) {
    // Boot-time [texmods] resync: never start the first guest frame on Touch prompt sheets while
    // a physical controller is already connected. The overlay re-asserts this every frame after.
    native_renderer::SetTouchPrompts(!touch::IsPhysicalControllerActive());
  }
#endif

  // The video mode is the size the title renders at (1280x720 on Android); the window is the
  // phone's panel in its current orientation and is known only once the window is up. The overlay
  // reads it from the UI system on every frame and logs it the first time it has it.
  const rex::VideoMode mode = ui.GetVideoMode();
  const rex::ui::WindowSize window = ui.GetWindowSize();
  // Anti-lockout safety recovery on Android: if a prior session persisted touch.enabled = false
  // and no OEM/loose controller is active at boot, auto-re-enable touch so touch-only players can
  // ALWAYS skip intro movies, tap PRESS START, and reach PORT OPTIONS. (If a physical gamepad is
  // later used, NotifyControllerInput() auto-hides the touch overlay cleanly.)
#if defined(__ANDROID__)
  if (!touch::Settings().enabled.Get() && !wos::hid_bridge::LooseGamepad().IsActive()) {
    (void)touch::Settings().enabled.Set(true);
    if (touch::IsPhysicalControllerActive()) {
      REXLOG_INFO("wos: auto-recovered touch controls on Android boot (hidden while the physical "
                  "controller is connected; restored when it disconnects)");
    } else {
      REXLOG_INFO("wos: auto-recovered touch controls on Android boot (no physical gamepad active)");
    }
  }
#endif
  REXLOG_INFO("wos: video mode {}x{}, window {}x{}, touch controls {}", mode.width, mode.height,
              window.width_px, window.height_px, touch::Settings().enabled.Get() ? "on" : "off");
  boot::Mark("window and video mode known");
  return rex::Ok();
}

rex::Result<void> Port::TitleLaunch(rex::kernel::TitleRuntime& title) {
  hooks::Install(title);
  boot::Mark("guest hooks installed");
  title_loaded_ = true;
  return rex::Ok();
}

void Port::Shutdown() {
  SetActiveGraphicsSystem(nullptr);
  touch::StopPhysicalControllerMonitor();
#if defined(WOS_ENABLE_NATIVE_RENDERER)
  native_renderer::Shutdown();
#endif
  if (title_loaded_) {
    hooks::Remove();
    title_loaded_ = false;
  }
  listener_guard_.reset();
  touch_listener_.reset();
  // Do NOT destroy touch_module_ here: OnShutdown() runs before rex::Stop(), and the SDK's
  // ModuleGroup still holds a raw IModule* to it and calls Shutdown()/Disconnect() during
  // rex::Stop(). Its member storage stays alive until Port is destroyed, which happens after
  // App::Shutdown() and rex::Stop() have disconnected every module.
}

}  // namespace wos
