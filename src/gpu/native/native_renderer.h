#pragma once

#include <rex/gpu/graphics_system.h>
#include <rex/types.h>

#include <string>

namespace rex::ui {
class IUISystem;
}  // namespace rex::ui

namespace wos::native_renderer {

/** True if native Plume Vulkan should run instead of emulated Xenos for this process. */
bool ShouldEnableAtBoot() noexcept;

/** True once the native Plume Vulkan renderer has been initialized and is active. */
bool Enabled() noexcept;

/** Starts native Plume Vulkan device, shader cache, PSO precache, and UI overlay bridge. */
bool Start(rex::ui::IUISystem& ui);

/** Configures the optional Android custom GPU driver before the Vulkan device is created. */
void ConfigureGpuDriver(const std::string &driverDir, const std::string &driverName,
                        const std::string &driverId, const std::string &hookLibDir,
                        const std::string &tmpLibDir, const std::string &readyMarker);

/** Stops and frees native renderer resources cleanly on app exit. */
void Shutdown();

/** Pushes live video/graphics settings from REX_SETTINGS() into eot cvars. */
void SyncSettings();

/** Updates the active presenter aspect ratio and stretch flag for Native Vulkan. */
void SyncAspect(float present_aspect, bool stretch, float panel_aspect = 0.0f) noexcept;

/** Records a Swap interval for FPS / frame-time telemetry on the native renderer path. */
void RecordSwapTiming() noexcept;

/** Returns latest smoothed FPS and frame time for the HUD badge. */
rex::gpu::FrameStats GetFrameStats() noexcept;

/** Toggles live Xbox 360 <-> Touch in-game button prompt sheets (ui_buttons_flat_1..4). */
void SetTouchPrompts(bool touch) noexcept;
// mode: 0 = Xbox 360, 1 = Touch Gameplay (action icons), 2 = Touch Menus (UI nav glyphs).
void SetTouchPromptMode(int mode) noexcept;

/** Reports whether the guest is currently in active 3D gameplay (not menus/cutscenes). */
void SetGameplayActive(bool active) noexcept;

/** Updates Frame Generation's UI bypass/history-reset state (GameUiMode int + Port Options open). */
void SetFrameGenUiState(int ui_mode, bool options_open) noexcept;

/** False only if Frame Gen init was attempted and neither ZeroFG nor Win-FG succeeded. */
bool FrameGenAvailable() noexcept;

/** Active Frame Gen backend label ("zerofg-auto", "zerofg-compat", "winfg", "none", "off"). */
const char* FrameGenBackendName() noexcept;

/** True when Frame Gen is actively generating 2X frames (so HUD shows displayed 2X FPS). */
bool FrameGenGenerating() noexcept;

struct ShaderPrewarmProgress {
  bool active = false;
  bool finished = false;
  bool cache_warm = false;
  uint32_t done = 0;
  uint32_t total = 0;
  uint32_t shaders_done = 0;
  uint32_t shaders_total = 0;
  uint32_t pipelines_done = 0;
  uint32_t pipelines_total = 0;
};

/** Returns live background shader & PSO precompilation progress (lock-free). */
ShaderPrewarmProgress GetShaderPrewarmProgress() noexcept;

}  // namespace wos::native_renderer
