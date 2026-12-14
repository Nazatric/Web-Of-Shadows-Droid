// WoS port of EdgeOfTimeRecomp's renderer: what the renderer reads from Edge of Time's
// game patches (gpu/patches/aspect_ratio.cpp there: its aspect-ratio and movie patches,
// which reach into Edge of Time's own code). Web of Shadows has none of them: the picture
// keeps the game's 16:9, and no movie needs its resolve skipped.
#pragma once

#include <atomic>

namespace eot::gpu {

inline std::atomic<float>& AspectRatioStorage() {
  static std::atomic<float> value{16.0f / 9.0f};
  return value;
}

inline std::atomic<bool>& StretchModeStorage() {
  static std::atomic<bool> value{false};
  return value;
}

inline std::atomic<float>& PanelAspectStorage() {
  static std::atomic<float> value{16.0f / 9.0f};
  return value;
}

inline void SetConfiguredAspectRatio(float aspect, bool stretch) {
  AspectRatioStorage().store(aspect, std::memory_order_relaxed);
  StretchModeStorage().store(stretch, std::memory_order_relaxed);
}

inline void SetTargetPanelAspect(float panel_aspect) {
  if (panel_aspect > 0.5f && panel_aspect < 4.5f) {
    PanelAspectStorage().store(panel_aspect, std::memory_order_relaxed);
  }
}

inline float TargetPanelAspect() {
  return PanelAspectStorage().load(std::memory_order_relaxed);
}

inline float ConfiguredAspectRatio() {
  return AspectRatioStorage().load(std::memory_order_relaxed);
}
inline bool ConfiguredStretchMode() {
  return StretchModeStorage().load(std::memory_order_relaxed);
}
inline void ApplyAspectRatio() {}
inline bool LayoutIsWidescreen() { return true; }
inline bool MacWide() { return false; }
inline float ViewWidening() { return 1.0f; }
inline bool WidenedViewEye(float (&)[3]) { return false; }
inline bool TakeMovieDrawnFlag() { return false; }
inline bool TakeMovieResolveSkip() { return false; }

}
