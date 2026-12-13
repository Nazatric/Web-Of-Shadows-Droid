// Monotonic boot stamps.
//
// A cold start of Web of Shadows on a phone spends its time in a handful of stages — settings, the
// Vulkan device, the guest's first pipelines, the first front-end screen — and the only way to tell
// which one is holding the black screen is to timestamp each of them on the same clock. `Mark` logs
// milliseconds since the first stamp, which is taken at the very first line of SDL_main.

#pragma once

#include <chrono>

#include <rex/logging/log_category.h>

namespace wos::boot {

/** The stamp everything else is measured from; the first caller fixes it. */
inline std::chrono::steady_clock::time_point& Origin() {
  static std::chrono::steady_clock::time_point origin = std::chrono::steady_clock::now();
  return origin;
}

/** Logs one stage as monotonic milliseconds since Origin(). */
inline void Mark(const char* stage) {
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - Origin())
                      .count();
  REXLOG_INFO("wos: boot {} ms  {}", ms, stage);
}

}  // namespace wos::boot
