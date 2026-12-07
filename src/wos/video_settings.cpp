#include "wos/video_settings.h"

#include <atomic>

namespace wos {

namespace {
std::atomic<rex::gpu::IGraphicsSystem*> g_graphics{nullptr};
}  // namespace

VideoSettings::VideoSettings() : rex::SettingOwner("wos") {}

VideoSettings& Video() {
  static VideoSettings settings;
  return settings;
}

void SetActiveGraphicsSystem(rex::gpu::IGraphicsSystem* graphics) noexcept {
  g_graphics.store(graphics, std::memory_order_release);
}

rex::gpu::FrameStats QueryActiveFrameStats() noexcept {
  rex::gpu::IGraphicsSystem* gpu = g_graphics.load(std::memory_order_acquire);
  return gpu ? gpu->GetFrameStats() : rex::gpu::FrameStats{};
}

}  // namespace wos
