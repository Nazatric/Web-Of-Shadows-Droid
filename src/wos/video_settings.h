// Display and runtime video helpers for Web of Shadows: wos.aspect_mode / wos.fmv_fill settings
// and optional frame-stat readout from the active graphics system.

#pragma once

#include <rex/gpu/graphics_system.h>
#include <rex/setting.h>

namespace wos {

class VideoSettings final : public rex::SettingOwner {
 public:
  VideoSettings();

  REX_SETTING(std::string, aspect_mode, "ultrawide",
              "Fullscreen aspect mode: ultrawide (Hor+), 16:9 (classic), or stretch",
              rex::Allowed("ultrawide", "16:9", "stretch"));
  REX_SETTING(bool, fmv_fill, false,
              "Expand 16:9 pre-rendered FMVs to fill ultrawide displays instead of keeping "
              "unstretched 16:9");
  REX_SETTING(bool, fps_overlay, false,
              "Show a compact real-time FPS and frame-time HUD badge");
  REX_SETTING(bool, developer_diagnostics, false,
              "Show guest state, load gates and cache paths in the options menu; off for players");
  REX_SETTING(std::string, perf_preset,
#if defined(__ANDROID__)
              "performance",
#else
              "quality",
#endif
              "Graphics performance preset: performance, balanced, or quality",
              rex::Allowed("performance", "balanced", "quality"));
  REX_SETTING(std::string, renderer,
#if defined(__ANDROID__)
              "native_vulkan",
#else
              "xenos_fallback",
#endif
              "Graphics backend: native_vulkan (Plume native D3D hooks) or xenos_fallback",
              rex::Allowed("native_vulkan", "xenos_fallback"), rex::kInitOnly);
};

VideoSettings& Video();

/** Registers the active graphics system for live FPS / frame-time telemetry in Options. */
void SetActiveGraphicsSystem(rex::gpu::IGraphicsSystem* graphics) noexcept;
rex::gpu::FrameStats QueryActiveFrameStats() noexcept;

}  // namespace wos
