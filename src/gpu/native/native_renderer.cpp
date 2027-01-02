#include "gpu/native/native_renderer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>

#if defined(__ANDROID__)
#include <dlfcn.h>
#include <SDL3/SDL_events.h>
#include <plume_vulkan.h>
#endif

#include <rex/cvar.h>
#include <rex/logging/log_category.h>
#include <rex/path_settings.h>
#include <rex/settings_registry.h>
#include <rex/ui/ui_event.h>
#include <rex/ui/ui_system.h>
#include "gpu/native/compat/rex/ui/window.h"

#include "gpu/device.h"
#include "gpu/frame_gen.h"
#include "gpu/imgui_overlay.h"
#include "gpu/native/native_overlay_renderer.h"
#include "gpu/patches/aspect_ratio.h"
#include "gpu/pipeline/pso_precache.h"
#include "gpu/shaders/guest_shaders.h"
#include "hooks/game_state_model.h"
#include "touch/controls.h"
#include "wos/boot_clock.h"
#include "wos/loose_gamepad.h"
#include "wos/video_settings.h"

extern "C" void wos_set_touch_prompts(bool touch);
extern "C" void wos_set_touch_prompt_mode(int mode);

namespace wos::native_renderer {

namespace {

std::atomic<bool> g_enabled{false};
std::atomic<bool> g_surface_suspended{false};

std::mutex g_stats_mutex;
std::chrono::steady_clock::time_point g_last_swap{};
double g_fps_ema = 0.0;
double g_ms_ema = 0.0;
uint64_t g_total_swaps = 0;

std::unique_ptr<rex::ui::Window> g_compat_window;
std::unique_ptr<NativeOverlayRenderer> g_overlay_renderer;
std::unique_ptr<rex::ScopeGuard> g_event_guard;
std::string g_state_root;

class SurfaceLifecycleListener final : public rex::ui::IUIEventListener {
 public:
  explicit SurfaceLifecycleListener(rex::ui::IUISystem& ui) : ui_(ui) {}

  void OnUIEvent(const rex::ui::UIEvent& event) override {
    switch (event.GetType()) {
      case rex::ui::UIEvent::Type::kMinimized:
        g_surface_suspended.store(true, std::memory_order_release);
        if (g_overlay_renderer) {
          g_overlay_renderer->ReleaseTextures();
        }
        eot::gpu::Video::SuspendSurface();
        break;
      case rex::ui::UIEvent::Type::kRestored: {
        auto win = ui_.GetNativeWindow();
        const rex::ui::WindowSize sz = ui_.GetWindowSize();
        if (win && win->window && g_compat_window) {
          g_compat_window->Update(win->window, sz.width_px, sz.height_px);
          eot::gpu::Video::ResumeSurface(g_compat_window.get());
          g_surface_suspended.store(false, std::memory_order_release);
        }
        break;
      }
      case rex::ui::UIEvent::Type::kResize: {
        const rex::ui::WindowSize sz = ui_.GetWindowSize();
        if (g_compat_window) {
          g_compat_window->Update(g_compat_window->GetNativeWindowHandle(), sz.width_px,
                                  sz.height_px);
        }
        eot::gpu::Video::RequestResize();
        break;
      }
      case rex::ui::UIEvent::Type::kClosing:
        g_surface_suspended.store(true, std::memory_order_release);
        break;
      default:
        break;
    }
  }

  void OnInputEvent(rex::InputEvent& /*event*/) override {}

 private:
  rex::ui::IUISystem& ui_;
};

std::unique_ptr<SurfaceLifecycleListener> g_surface_listener;
#if defined(__ANDROID__)
using SdlEventFilterFn = bool (*)(void* userdata, SDL_Event* event);
using SdlAddEventWatchFn = bool (*)(SdlEventFilterFn filter, void* userdata);
using SdlRemoveEventWatchFn = void (*)(SdlEventFilterFn filter, void* userdata);

rex::ui::IUISystem* g_registered_ui = nullptr;
bool g_event_watch_installed = false;

void SuspendNativeSurface() {
  g_surface_suspended.store(true, std::memory_order_release);
  if (g_overlay_renderer) {
    g_overlay_renderer->ReleaseTextures();
  }
  eot::gpu::Video::SuspendSurface();
}

void ResumeNativeSurface(rex::ui::IUISystem& ui, uint32_t width_px, uint32_t height_px) {
  auto win = ui.GetNativeWindow();
  const rex::ui::WindowSize sz = ui.GetWindowSize();
  const uint32_t w = width_px ? width_px : sz.width_px;
  const uint32_t h = height_px ? height_px : sz.height_px;
  if (win && win->window && g_compat_window) {
    g_compat_window->Update(win->window, w, h);
    eot::gpu::Video::ResumeSurface(g_compat_window.get());
    g_surface_suspended.store(false, std::memory_order_release);
  }
}

void RefreshNativeWindowFromUI(rex::ui::IUISystem& ui) {
  if (!g_compat_window) {
    return;
  }
  auto win = ui.GetNativeWindow();
  if (!win || !win->window) {
    return;
  }
  if (g_compat_window->GetNativeWindowHandle() != win->window) {
    const rex::ui::WindowSize sz = ui.GetWindowSize();
    g_compat_window->Update(win->window, sz.width_px, sz.height_px);
  }
  // Keeps VideoState::native_window current even if the Android surface was recreated without a
  // background/foreground transition, so automatic swap-chain recovery uses the new handle.
  eot::gpu::Video::UpdateNativeWindow(static_cast<plume::RenderWindow>(win->window));
}

bool SdlLifecycleWatch(void* /*userdata*/, SDL_Event* event) {
  if (!event || !g_enabled.load(std::memory_order_acquire)) {
    return true;
  }
  switch (event->type) {
    case SDL_EVENT_WILL_ENTER_BACKGROUND:
    case SDL_EVENT_DID_ENTER_BACKGROUND:
    case SDL_EVENT_WINDOW_MINIMIZED:
    case SDL_EVENT_WINDOW_HIDDEN:
    case SDL_EVENT_WINDOW_OCCLUDED:
    case SDL_EVENT_WINDOW_FOCUS_LOST:
      wos::touch::Controls().ReleaseAll();
      wos::hid_bridge::LooseGamepad().ReleaseAll();
      if (wos::touch::Controls().UiMode() == wos::hooks::GameUiMode::kGameplay) {
        wos::touch::Controls().PulseButton(wos::touch::kStart, 120);
      }
      if (event->type != SDL_EVENT_WINDOW_FOCUS_LOST &&
          event->type != SDL_EVENT_WINDOW_OCCLUDED) {
        SuspendNativeSurface();
      }
      break;
    case SDL_EVENT_WINDOW_DESTROYED:
    case SDL_EVENT_TERMINATING:
      wos::touch::Controls().ReleaseAll();
      wos::hid_bridge::LooseGamepad().ReleaseAll();
      SuspendNativeSurface();
      break;
    case SDL_EVENT_DID_ENTER_FOREGROUND:
    case SDL_EVENT_WINDOW_RESTORED:
    case SDL_EVENT_WINDOW_SHOWN:
    case SDL_EVENT_WINDOW_EXPOSED:
      if (g_registered_ui) {
        RefreshNativeWindowFromUI(*g_registered_ui);
        if (g_surface_suspended.load(std::memory_order_acquire) ||
            eot::gpu::state().surface_suspended.load(std::memory_order_acquire)) {
          ResumeNativeSurface(*g_registered_ui, 0, 0);
        }
      }
      break;
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
      if (g_registered_ui) {
        RefreshNativeWindowFromUI(*g_registered_ui);
      }
      break;
    default:
      break;
  }
  return true;
}
#endif

void PushSettingToEot(std::string_view sdk_key, std::string_view cvar_name) {
  if (auto found = REX_SETTINGS().Find(sdk_key); found && *found) {
    rex::cvar::SetFlagByName(cvar_name, (*found)->GetText());
  }
}

struct MobileBootOverrides {
  bool active = false;
  int32_t msaa = 0;
  int32_t shadow_map_size = 0;
  bool shadow_d32 = false;
  bool hdr_r11g11b10 = true;
};

void ApplyLiveEotTargetsAndTuning(bool mark_dirty,
                                  const MobileBootOverrides* boot_override = nullptr) {
  static double last_scale = -1.0;
  static int32_t last_msaa = -1;
  static int32_t last_aniso = -1;
  static std::string last_aspect_mode;

  const double scale = wos::Video().render_scale.Get();
  if (scale <= 0.01) {
    rex::cvar::SetFlagByName("eot_resolution", "display");
    rex::cvar::SetFlagByName("eot_render_scale", "1.0");
  } else {
    rex::cvar::SetFlagByName("eot_resolution", "native");
    rex::cvar::SetFlagByName("eot_render_scale", std::to_string(std::clamp(scale, 0.5, 2.0)));
  }

  const int32_t msaa = (boot_override && boot_override->active)
                           ? boot_override->msaa
                           : wos::Video().msaa.Get();
  const int32_t clean_msaa = (msaa == 2 || msaa == 4 || msaa == 8) ? msaa : 0;
  rex::cvar::SetFlagByName("wos_msaa", std::to_string(clean_msaa));

  const int32_t aniso = std::clamp(wos::Video().anisotropy.Get(), 0, 16);
  rex::cvar::SetFlagByName("wos_anisotropy", std::to_string(aniso));
  const std::string aa_mode = wos::Video().host_aa.Get();
  rex::cvar::SetFlagByName("eot_host_aa", aa_mode == "taa" ? "fxaa" : aa_mode);

  if (!mark_dirty) {
    // Format/scale-defining resources must stay immutable for the active session; mutating them
    // live mismatches already-allocated VkImages/VkPipelines and triggers Mali CSF GPU faults.
    // Apply explicit migrated boot values immediately (kRequiresRestart settings do not update
    // Get()/GetText() until the next launch).
    const int32_t shadow_size = (boot_override && boot_override->active)
                                    ? boot_override->shadow_map_size
                                    : wos::Video().shadow_map_size.Get();
    const int32_t clean_shadow =
        (shadow_size == 1024 || shadow_size == 2048 || shadow_size == 4096) ? shadow_size : 0;
    const bool shadow_d32 = (boot_override && boot_override->active)
                                ? boot_override->shadow_d32
                                : wos::Video().shadow_d32.Get();
    const bool hdr_r11 = (boot_override && boot_override->active)
                             ? boot_override->hdr_r11g11b10
                             : wos::Video().hdr_r11g11b10.Get();
    rex::cvar::SetFlagByName("eot_shadow_map_size", std::to_string(clean_shadow));
    rex::cvar::SetFlagByName("wos_shadow_d32", shadow_d32 ? "true" : "false");
    rex::cvar::SetFlagByName("wos_hdr_r11g11b10", hdr_r11 ? "true" : "false");
  }
  rex::cvar::SetFlagByName("wos_vrs_mode",
                           std::to_string(std::clamp(wos::Video().vrs_mode.Get(), 0, 3)));
  rex::cvar::SetFlagByName("eot_pip_scale",
                           std::to_string(std::clamp(wos::Video().pip_scale.Get(), 25, 100)));
  rex::cvar::SetFlagByName("eot_motion_blur", wos::Video().motion_blur.Get() ? "true" : "false");
  rex::cvar::SetFlagByName("wos_frame_gen", wos::Video().frame_gen.Get());
  rex::cvar::SetFlagByName("wos_fg_quality", wos::Video().fg_quality.Get());
  // Apply persisted host brightness ONLY to the game front-buffer blit (before RunOverlayDrawHook)
  // so menus/touch overlays stay crisp and un-washed while gameplay brightness persists across boots.
  const auto b_adj = wos::MapBrightnessToHostAdjust(wos::Video().brightness.Get());
  rex::cvar::SetFlagByName("eot_brightness", std::to_string(b_adj.offset));
  rex::cvar::SetFlagByName("eot_gamma", std::to_string(b_adj.gamma));

  const std::string cur_aspect = wos::Video().aspect_mode.Get();
  const bool aspect_changed =
      !last_aspect_mode.empty() && ((cur_aspect == "16:9") != (last_aspect_mode == "16:9"));
  if (mark_dirty && (std::abs(scale - last_scale) > 0.005 || clean_msaa != last_msaa ||
                     aniso != last_aniso || aspect_changed)) {
    auto &s = eot::gpu::state();
    const i64 now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::steady_clock::now().time_since_epoch())
                           .count();
    // Publish the new deadline before the epoch: a reader that observes the new
    // epoch with acquire therefore also observes its deadline (never an older,
    // already-expired deadline from the previous edit).
    s.live_targets_deadline_ns.store(now_ns + eot::gpu::kLiveTargetsSettleNs,
                                     std::memory_order_release);
    s.live_targets_epoch.fetch_add(1, std::memory_order_acq_rel);
  }
  last_scale = scale;
  last_msaa = clean_msaa;
  last_aniso = aniso;
  last_aspect_mode = cur_aspect;
}

void SyncInitialEotSettings(rex::ui::WindowSize win_size) {
  const std::string aspect = wos::Video().aspect_mode.Get();
  const bool stretch = (aspect == "stretch");
  const float panel_aspect = (win_size.width_px > 0 && win_size.height_px > 0)
                                 ? static_cast<float>(win_size.width_px) /
                                       static_cast<float>(win_size.height_px)
                                 : (16.0f / 9.0f);
  eot::gpu::SetTargetPanelAspect(panel_aspect);
  if (aspect == "16:9") {
    rex::cvar::SetFlagByName("eot_aspect_ratio", "16:9");
    eot::gpu::SetConfiguredAspectRatio(16.0f / 9.0f, false);
  } else {
    rex::cvar::SetFlagByName("eot_aspect_ratio", "auto");
    eot::gpu::SetConfiguredAspectRatio(panel_aspect, stretch);
  }

  PushSettingToEot("gpu.vsync", "eot_vsync");
  PushSettingToEot("gpu.frame_limit", "eot_fps_limit");
  MobileBootOverrides boot_override;
#if defined(__ANDROID__)
  // One-time migration off legacy heavy desktop defaults (main.138 021.log proved msaa=2 +
  // shadow=4096 + shadow_d32=1 + r11g11b10=0 cost +7.01 ms GPU: 22.85 ms vs 15.84 ms). v3 fixed
  // older configs; v4 also recovers configs that already carried the v3 marker but still contained
  // the legacy heavy tuple (main.187 090.log: heavy mobile config active msaa=4 shadow=4096 d32=1
  // r11g11b10=0 -> ~30 FPS).
  if (!wos::Video().mobile_defaults_v4.Get()) {
    const bool had_v3 = wos::Video().mobile_defaults_v3.Get();
    const int32_t cur_msaa = wos::Video().msaa.Get();
    const int32_t cur_shadow = wos::Video().shadow_map_size.Get();
    const bool cur_d32 = wos::Video().shadow_d32.Get();
    const bool cur_r11 = wos::Video().hdr_r11g11b10.Get();
    const bool legacy_heavy_after_v3 =
        had_v3 && cur_msaa >= 2 && cur_shadow >= 4096 && cur_d32 && !cur_r11;
    const bool reset_legacy = !had_v3 || legacy_heavy_after_v3;
    bool changed = false;
    int32_t new_msaa = cur_msaa;
    int32_t new_shadow = cur_shadow;
    bool new_d32 = cur_d32;
    bool new_r11 = cur_r11;
    if (reset_legacy) {
      if (cur_msaa >= 2) {
        new_msaa = 0;
        (void)wos::Video().msaa.Set(0);
        changed = true;
      }
      if (cur_shadow > 2048) {
        new_shadow = 1024;
        (void)wos::Video().shadow_map_size.Set(1024);
        changed = true;
      }
      if (cur_d32) {
        new_d32 = false;
        (void)wos::Video().shadow_d32.Set(false);
        changed = true;
      }
      if (!cur_r11) {
        new_r11 = true;
        (void)wos::Video().hdr_r11g11b10.Set(true);
        changed = true;
      }
      if (legacy_heavy_after_v3) {
        (void)wos::Video().perf_preset.Set("fast");
      }
    }
    (void)wos::Video().mobile_defaults_v2.Set(true);
    (void)wos::Video().mobile_defaults_v3.Set(true);
    (void)wos::Video().mobile_defaults_v4.Set(true);
    if (changed) {
      boot_override.active = true;
      boot_override.msaa = new_msaa;
      boot_override.shadow_map_size = new_shadow;
      boot_override.shadow_d32 = new_d32;
      boot_override.hdr_r11g11b10 = new_r11;
      REXLOG_INFO("wos: migrated legacy mobile config v4 (msaa {}->{}, shadow {}->{}, d32 {}->{}, "
                  "r11g11b10 {}->{}); users can still override manually",
                  cur_msaa, new_msaa, cur_shadow, new_shadow,
                  cur_d32 ? 1 : 0, new_d32 ? 1 : 0, cur_r11 ? 1 : 0, new_r11 ? 1 : 0);
    }
    const auto cfg_path = REX_PATHS().config_file.Get();
    if (!cfg_path.empty()) {
      (void)REX_SETTINGS().Save(cfg_path);
      // Guard against Save() persisting pre-restart Get() values for kRequiresRestart keys.
      if (changed) {
        std::ifstream in(cfg_path);
        if (in.is_open()) {
          std::string content;
          std::string line;
          auto replace_key = [&](const char* key, const std::string& val) -> bool {
            const std::string prefix = std::string(key) + " = ";
            if (line.rfind(prefix, 0) == 0) {
              line = prefix + val;
              return true;
            }
            return false;
          };
          while (std::getline(in, line)) {
            if (!replace_key("msaa", std::to_string(new_msaa)) &&
                !replace_key("shadow_map_size", std::to_string(new_shadow)) &&
                !replace_key("shadow_d32", new_d32 ? "true" : "false")) {
              if (!replace_key("hdr_r11g11b10", new_r11 ? "true" : "false") &&
                  legacy_heavy_after_v3) {
                (void)replace_key("perf_preset", "'fast'");
              }
            }
            content += line;
            content.push_back('\n');
          }
          in.close();
          std::ofstream out(cfg_path, std::ios::trunc);
          if (out.is_open()) {
            out.write(content.data(), static_cast<std::streamsize>(content.size()));
          }
        }
      }
    }
  }
  // One-time migration off the legacy washed-out Android brightness default (0.50 -> gamma=1.214,
  // bright=+0.023, which also forced blit_ps instead of blit_fast_ps). Reset only values sitting
  // on the old default so manual user tweaks are preserved.
  if (!wos::Video().brightness_neutral_v1.Get()) {
    const double cur_b = wos::Video().brightness.Get();
    const bool reset_b = std::abs(cur_b - 0.50) < 0.01;
    if (reset_b) {
      (void)wos::Video().brightness.Set(0.30);
      REXLOG_INFO("wos: migrated legacy Android brightness default {:.2f} -> 0.30 (exact console neutral)",
                  cur_b);
    }
    (void)wos::Video().brightness_neutral_v1.Set(true);
    const auto cfg_path = REX_PATHS().config_file.Get();
    if (!cfg_path.empty()) {
      (void)REX_SETTINGS().Save(cfg_path);
    }
  }
#endif
  ApplyLiveEotTargetsAndTuning(false, boot_override.active ? &boot_override : nullptr);
}

}  // namespace

bool ShouldEnableAtBoot() noexcept {
  return wos::Video().renderer.Get() == "native_vulkan";
}

bool Enabled() noexcept {
  return g_enabled.load(std::memory_order_acquire);
}

void ConfigureGpuDriver(const std::string &driverDir, const std::string &driverName,
                        const std::string &driverId, const std::string &hookLibDir,
                        const std::string &tmpLibDir, const std::string &readyMarker) {
  const bool custom = !driverDir.empty() && !driverName.empty();
  eot::gpu::SetCustomGpuDriverId(custom ? driverId : std::string(), readyMarker);
#if defined(__ANDROID__)
  plume::setAndroidCustomDriverConfig(tmpLibDir, hookLibDir, custom ? driverDir : std::string(),
                                      custom ? driverName : std::string());
  REXLOG_INFO("wos: GPU driver configured: mode={}, dir={}, library={}, hooks={}, tmp={}",
              custom ? "custom" : "system", custom ? driverDir : std::string{},
              custom ? driverName : std::string{}, hookLibDir, tmpLibDir);
#else
  (void)hookLibDir;
  (void)tmpLibDir;
  REXLOG_INFO("wos: GPU driver configured: mode=system");
#endif
}

bool Start(rex::ui::IUISystem& ui) {
  if (g_enabled.load(std::memory_order_acquire)) {
    return true;
  }
  if (!ShouldEnableAtBoot()) {
    REXLOG_INFO("wos: renderer setting is '{}', using emulated Xenos Vulkan",
                wos::Video().renderer.Get());
    return false;
  }
  auto native_win = ui.GetNativeWindow();
  if (!native_win || !native_win->window) {
    REXLOG_ERROR("wos: native_renderer::Start failed — no native ANativeWindow");
    return false;
  }

  const rex::ui::WindowSize sz = ui.GetWindowSize();
  g_state_root = REX_PATHS().user_root.Get().string();
  if (g_state_root.empty()) {
    g_state_root = ".";
  }

  SyncInitialEotSettings(sz);
  g_compat_window = std::make_unique<rex::ui::Window>(native_win->window, sz.width_px, sz.height_px);

  wos::boot::Mark("native Plume device init start");
  if (!eot::gpu::Video::CreateHostDevice(g_compat_window.get())) {
    REXLOG_ERROR("wos: native_renderer::Start failed in Video::CreateHostDevice");
    g_compat_window.reset();
    return false;
  }
  wos::boot::Mark("native Plume device ready");

  if (!eot::gpu::GuestShadersInit()) {
    REXLOG_ERROR("wos: native_renderer: GuestShadersInit failed");
  } else {
    REXLOG_INFO("wos: native_renderer loaded {} pre-translated guest shaders",
                eot::gpu::GuestShaderCacheCount());
  }
  eot::gpu::PsoCachePrecache();
  eot::gpu::GuestShadersStartPrewarm(eot::gpu::state());
  wos::boot::Mark("native Plume shaders & PSO cache ready");

  g_overlay_renderer = std::make_unique<NativeOverlayRenderer>(eot::gpu::CreateOverlayDrawer());
  eot::gpu::SetOverlayDrawHook(
      [&ui](plume::RenderCommandList* cmd, plume::RenderFramebuffer* fb, u32 width, u32 height) {
        if (!g_overlay_renderer || g_surface_suspended.load(std::memory_order_acquire)) {
          return;
        }
        g_overlay_renderer->SetFrameContext(cmd, fb, width, height);
        ui.DrawOverlays(*g_overlay_renderer);
      });
  eot::gpu::SetOverlayReplayHook(
      [](plume::RenderCommandList* cmd, plume::RenderFramebuffer* fb, u32 width, u32 height) {
        if (!g_overlay_renderer || g_surface_suspended.load(std::memory_order_acquire)) {
          return;
        }
        g_overlay_renderer->SetFrameContext(cmd, fb, width, height);
        g_overlay_renderer->ReplayLastOverlays();
      });

#if defined(__ANDROID__)
  g_registered_ui = &ui;
  if (!g_event_watch_installed) {
    if (auto* add_watch =
            reinterpret_cast<SdlAddEventWatchFn>(dlsym(RTLD_DEFAULT, "SDL_AddEventWatch"))) {
      g_event_watch_installed = add_watch(&SdlLifecycleWatch, nullptr);
    }
  }
#endif
  g_surface_listener = std::make_unique<SurfaceLifecycleListener>(ui);
  g_event_guard = std::make_unique<rex::ScopeGuard>(ui.AddEventListener(*g_surface_listener));
  g_enabled.store(true, std::memory_order_release);
  REXLOG_INFO("wos: native Plume Vulkan renderer started ({}x{} panel)",
              eot::gpu::Video::OutputWidth(), eot::gpu::Video::OutputHeight());
  return true;
}

void Shutdown() {
  const bool was_enabled = g_enabled.exchange(false, std::memory_order_acq_rel);
  eot::gpu::SetOverlayDrawHook({});
  eot::gpu::SetOverlayReplayHook({});
#if defined(__ANDROID__)
  if (g_event_watch_installed) {
    if (auto* rem_watch =
            reinterpret_cast<SdlRemoveEventWatchFn>(dlsym(RTLD_DEFAULT, "SDL_RemoveEventWatch"))) {
      rem_watch(&SdlLifecycleWatch, nullptr);
    }
    g_event_watch_installed = false;
  }
  g_registered_ui = nullptr;
#endif
  g_event_guard.reset();
  g_surface_listener.reset();
  if (was_enabled) {
    eot::gpu::Video::BeginShutdown();
    if (g_overlay_renderer) {
      g_overlay_renderer->ReleaseTextures();
      g_overlay_renderer.reset();
    }
    eot::gpu::Video::Shutdown();
  }
  g_compat_window.reset();
}

void SyncSettings() {
  if (!Enabled()) {
    return;
  }
  const std::string aspect = wos::Video().aspect_mode.Get();
  rex::cvar::SetFlagByName("eot_aspect_ratio", aspect == "16:9" ? "16:9" : "auto");
  PushSettingToEot("gpu.vsync", "eot_vsync");
  PushSettingToEot("gpu.frame_limit", "eot_fps_limit");
  ApplyLiveEotTargetsAndTuning(true);
}

void SyncAspect(float present_aspect, bool stretch, float panel_aspect) noexcept {
  if (!Enabled()) {
    return;
  }
  if (panel_aspect > 0.5f) {
    eot::gpu::SetTargetPanelAspect(panel_aspect);
  }
  eot::gpu::SetConfiguredAspectRatio(present_aspect, stretch);
}

void RecordSwapTiming() noexcept {
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> lock(g_stats_mutex);
  ++g_total_swaps;
  if (g_last_swap != std::chrono::steady_clock::time_point{}) {
    const double dt_ms = std::chrono::duration<double, std::milli>(now - g_last_swap).count();
    if (dt_ms > 0.05 && dt_ms < 5000.0) {
      const double inst_fps = 1000.0 / dt_ms;
      g_ms_ema = g_ms_ema <= 0.0 ? dt_ms : (g_ms_ema * 0.85 + dt_ms * 0.15);
      g_fps_ema = g_fps_ema <= 0.0 ? inst_fps : (g_fps_ema * 0.85 + inst_fps * 0.15);
    }
  }
  g_last_swap = now;
}

rex::gpu::FrameStats GetFrameStats() noexcept {
  rex::gpu::FrameStats stats{};
  std::lock_guard<std::mutex> lock(g_stats_mutex);
  stats.fps = g_fps_ema;
  stats.frame_time_ms = g_ms_ema;
  stats.frame_count = g_total_swaps;
  return stats;
}

void SetTouchPrompts(bool touch) noexcept {
  wos_set_touch_prompts(touch);
}

void SetTouchPromptMode(int mode) noexcept {
  wos_set_touch_prompt_mode(mode);
}

void SetGameplayActive(bool active) noexcept {
  if (Enabled()) {
    eot::gpu::Video::SetGameplayActive(active);
  }
}

void SetFrameGenUiState(int ui_mode, bool options_open) noexcept {
  if (Enabled()) {
    eot::gpu::FrameGenSetUiState(ui_mode, options_open);
  }
}

bool FrameGenAvailable() noexcept {
  return !Enabled() || eot::gpu::FrameGenIsAvailable();
}

const char* FrameGenBackendName() noexcept {
  return Enabled() ? eot::gpu::FrameGenBackendName() : "off";
}

bool FrameGenGenerating() noexcept {
  return Enabled() && eot::gpu::FrameGenIsCurrentlyGenerating();
}

ShaderPrewarmProgress GetShaderPrewarmProgress() noexcept {
  ShaderPrewarmProgress out{};
  if (!Enabled()) {
    return out;
  }
  const eot::gpu::ShaderPrewarmStats st = eot::gpu::GuestShadersGetPrewarmStats();
  out.active = st.active;
  out.finished = st.finished;
  out.cache_warm = st.cache_warm;
  out.done = st.done;
  out.total = st.total;
  out.shaders_done = st.shaders_done;
  out.shaders_total = st.shaders_total;
  out.pipelines_done = st.pipelines_done;
  out.pipelines_total = st.pipelines_total;
  return out;
}

}  // namespace wos::native_renderer

extern "C" const char* prospero_state_root() {
  static std::string fallback = ".";
  const std::string& p = wos::native_renderer::g_state_root;
  return p.empty() ? fallback.c_str() : p.c_str();
}

extern "C" int wos_debug_null_slots() { return 0; }
extern "C" bool wos_facade_reflections() { return false; }
extern "C" bool wos_diag_extra() { return false; }
extern "C" int wos_facade_max_distance() { return 0; }
extern "C" int wos_facade_occlusion() { return 0; }
extern "C" int wos_strip_fast_path() { return 2; }
extern "C" int wos_strip_merge() { return 1; }
extern "C" bool wos_debug_cube_faces() { return false; }
extern "C" bool wos_debug_no_shadow_maps() { return false; }
extern "C" bool wos_depth_float24() { return true; }
extern "C" bool wos_fix_reused_resolve_memory() { return true; }
extern "C" bool wos_texture_slice_check() { return true; }
extern "C" bool wos_debug_skip_shadow_casters() { return false; }
extern "C" int wos_dump_every() { return 0; }
extern "C" int wos_dump_max() { return 0; }
extern "C" bool wos_vertex_frame_memo() { return true; }
extern "C" bool wos_stack_garbage_zero() { return true; }
extern "C" bool wos_stale_alias_white() { return true; }
extern "C" bool wos_debug_no_cull() { return false; }
extern "C" bool wos_debug_depth_always() { return false; }
extern "C" bool wos_debug_no_stencil() { return false; }
extern "C" bool wos_debug_no_zshift() { return false; }
extern "C" bool wos_debug_depth_clamp() { return false; }
extern "C" bool wos_dump_small() { return false; }
extern "C" int wos_dump_small_from() { return 0; }
extern "C" int wos_dump_small_to() { return 0; }
extern "C" const char* wos_skip_shaders() { return ""; }
extern "C" bool wos_window_wide() { return true; }
extern "C" bool wos_layout_signature() { return true; }
extern "C" bool wos_instancing() { return true; }
extern "C" bool wos_defer_vertices() { return true; }
extern "C" bool wos_defer_constants() { return true; }
extern "C" bool wos_defer_verify() { return false; }
extern "C" bool wos_capture_prefetch() { return true; }
extern "C" bool wos_fast_capture_on() { return true; }
extern "C" bool wos_lean_stream_on() { return true; }
extern "C" bool wos_depth_shells() { return true; }
