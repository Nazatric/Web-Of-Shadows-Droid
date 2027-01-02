// Display and runtime video helpers for Web of Shadows: wos.aspect_mode / wos.fmv_fill settings
// and optional frame-stat readout from the active graphics system.

#pragma once

#include <algorithm>
#include <cmath>
#include <rex/gpu/graphics_system.h>
#include <rex/setting.h>

namespace wos {

class VideoSettings final : public rex::SettingOwner {
 public:
  VideoSettings();

  REX_SETTING(std::string, language, "en",
              "Game text language: en (English), pt_br, es, fr, de, it, or auto (system)",
              rex::Allowed("en", "pt_br", "es", "fr", "de", "it", "auto"), rex::kRequiresRestart);
  REX_SETTING(std::string, aspect_mode, "ultrawide",
              "Fullscreen aspect mode: ultrawide (Hor+), 16:9 (classic), or stretch",
              rex::Allowed("ultrawide", "16:9", "stretch"));
  REX_SETTING(bool, fmv_fill, false,
              "Expand 16:9 pre-rendered FMVs to fill ultrawide displays instead of keeping "
              "unstretched 16:9");
  REX_SETTING(bool, fps_overlay, false,
              "Show a compact real-time FPS and frame-time HUD badge");
  REX_SETTING(std::string, fps_style, "fps_ms",
              "On-screen FPS counter style: off, fps (compact), or fps_ms",
              rex::Allowed("off", "fps", "fps_ms"));
  REX_SETTING(bool, developer_diagnostics, false,
              "Show guest state, load gates and cache paths in the options menu; off for players");
  REX_SETTING(bool, skip_launcher, false,
              "Skip the Android launcher Play screen and boot straight into the game "
              "(auto-disables if a launch fails or game files are missing)");
  REX_SETTING(std::string, perf_preset,
#if defined(__ANDROID__)
              "fast",
#else
              "high",
#endif
              "Graphics preset: fast, console, high (legacy: performance, balanced, quality)",
              rex::Allowed("fast", "console", "high", "performance", "balanced", "quality"));
  REX_SETTING(double, render_scale,
#if defined(__ANDROID__)
              0.70,
#else
              1.0,
#endif
              "Internal render scale multiplier (0.5..2.0, or 0.0 for panel native)",
              rex::Range(0.0, 2.0));
  REX_SETTING(int32_t, msaa, 0,
              "Multisample anti-aliasing sample count for Native Vulkan (0, 2, 4)",
              rex::Range(0, 8));
  REX_SETTING(int32_t, anisotropy,
#if defined(__ANDROID__)
              1,
#else
              2,
#endif
              "Anisotropic filtering override for Native Vulkan (0=auto, 1=off, 2..16)",
              rex::Range(0, 16));
  REX_SETTING(std::string, host_aa, "off",
              "Post-process anti-aliasing for Native Vulkan: off or fxaa",
              rex::Allowed("off", "fxaa", "taa"));
  REX_SETTING(int32_t, shadow_map_size, 0,
              "Shadow map resolution for Native Vulkan (0=auto, 1024, 2048, 4096)",
              rex::Range(0, 4096), rex::kRequiresRestart);
  REX_SETTING(bool, shadow_d32, false,
              "Use 32-bit float depth for shadow maps (higher precision, more bandwidth)",
              rex::kRequiresRestart);
  REX_SETTING(bool, hdr_r11g11b10,
#if defined(__ANDROID__)
              true,
#else
              false,
#endif
              "Use 32-bit R11G11B10F for 7e3 HDR color targets (cfmt 3/12) to halve bandwidth",
              rex::kRequiresRestart);
  REX_SETTING(bool, mobile_defaults_v2, false,
              "Internal marker: legacy v2 migration (superseded by v3)");
  REX_SETTING(bool, mobile_defaults_v3, false,
              "Internal marker: one-time migration off legacy heavy desktop mobile defaults");
  REX_SETTING(bool, mobile_defaults_v4, false,
              "Internal marker: one-time recovery of heavy configs left after the v3 migration");
  REX_SETTING(bool, brightness_neutral_v1, false,
              "Internal marker: one-time migration off washed-out Android 0.50 brightness default");
  REX_SETTING(int32_t, vrs_mode, 0,
              "Variable Rate Shading mode on supported GPUs "
              "(0=off, 1=vfx 2x2 blended, 2=balanced 2x1/2x2, 3=max 2x2)",
              rex::Range(0, 3));
  REX_SETTING(int32_t, pip_scale, 50,
              "Picture-in-picture mirror resolution percent (25..100)",
              rex::Range(25, 100));
  REX_SETTING(bool, motion_blur, true,
              "Enable camera/object motion blur pass");
  REX_SETTING(double, brightness, 0.30,
              "In-game brightness (0.0..1.0; persisted host-side, 0.30 = exact console neutral)",
              rex::Range(0.0, 1.0));
  REX_SETTING(std::string, frame_gen, "off",
              "2X Frame Generation (off or 2x; auto-selects ZeroFG on Vulkan 1.3 or Win-FG on "
              "Vulkan 1.1/1.2)",
              rex::Allowed("off", "2x"));
  REX_SETTING(std::string, fg_quality, "balanced",
              "ZeroFG interpolation quality: fast (ReallyZero dense flow), balanced (Zero Light "
              "layered), or quality (full Zero layered)",
              rex::Allowed("fast", "balanced", "quality"));
  REX_SETTING(std::string, renderer,
#if defined(__ANDROID__)
              "native_vulkan",
#else
              "xenos_fallback",
#endif
              "Graphics backend: native_vulkan (Plume native D3D hooks) or xenos_fallback",
              rex::Allowed("native_vulkan", "xenos_fallback"), rex::kRequiresRestart);
};

VideoSettings& Video();

/** Maps legacy preset names to canonical fast / console / high values. */
inline constexpr std::string_view NormalizePerfPreset(std::string_view value) noexcept {
  if (value == "performance") return "fast";
  if (value == "balanced") return "console";
  if (value == "quality") return "high";
  return value;
}

struct BrightnessAdjust {
  double offset;  // eot_brightness (-0.5..0.5)
  double gamma;   // eot_gamma (0.4..2.5)
};

// Maps persisted wos.brightness (0.0..1.0) to game-only blit_ps ColorAdjust parameters:
//   0.00 -> (-0.06, 0.65) darker
//   0.30 -> ( 0.00, 1.00) exact console neutral (default; keeps blit_fast_ps enabled)
//   0.50 -> (+0.02, 1.21) brighter
//   1.00 -> (+0.08, 1.75) brightest
inline BrightnessAdjust MapBrightnessToHostAdjust(double brightness) noexcept {
  const double t = std::clamp(brightness, 0.0, 1.0);
  if (std::abs(t - 0.30) < 0.005) {
    return {0.0, 1.0};
  }
  const double offset =
      (t <= 0.30) ? ((t - 0.30) / 0.30) * 0.06 : ((t - 0.30) / 0.70) * 0.08;
  const double gamma =
      (t <= 0.30) ? (0.65 + (t / 0.30) * 0.35) : (1.00 + ((t - 0.30) / 0.70) * 0.75);
  return {offset, gamma};
}

/** Registers the active graphics system for live FPS / frame-time telemetry in Options. */
void SetActiveGraphicsSystem(rex::gpu::IGraphicsSystem* graphics) noexcept;
rex::gpu::FrameStats QueryActiveFrameStats() noexcept;

}  // namespace wos
