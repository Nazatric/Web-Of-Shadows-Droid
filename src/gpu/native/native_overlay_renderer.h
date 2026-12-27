#pragma once

#include <deque>
#include <memory>
#include <unordered_map>
#include <vector>

#include <rex/overlay_renderer.h>
#include <rex/types.h>
#include <rex/ui/immediate_drawer.h>

struct ImDrawData;
struct ImTextureData;

namespace plume {
struct RenderCommandList;
struct RenderFramebuffer;
}  // namespace plume

namespace wos::native_renderer {

/** Adapts Dear ImGui draw data from UISystem into eot's swapchain-resolution ImmediateDrawer. */
class NativeOverlayRenderer final : public rex::IOverlayRenderer {
 public:
  explicit NativeOverlayRenderer(std::unique_ptr<rex::ui::ImmediateDrawer> drawer);
  ~NativeOverlayRenderer() override;

  void SetFrameContext(plume::RenderCommandList* cmd, plume::RenderFramebuffer* framebuffer,
                       u32 width, u32 height) noexcept {
    cmd_ = cmd;
    framebuffer_ = framebuffer;
    width_ = width;
    height_ = height;
  }

  void RenderOverlays(ImDrawData& draw_data) override;
  void ReplayLastOverlays();
  void ReleaseTextures();

 private:
  struct RetiredTexture {
    u64 frame = 0;
    std::unique_ptr<rex::ui::ImmediateTexture> texture;
  };
  struct CachedDrawList {
    std::vector<rex::ui::ImmediateVertex> vertices;
    std::vector<u16> indices;
    std::vector<rex::ui::ImmediateDraw> draws;
  };

  bool UploadTexture(ImTextureData& texture);
  void RetireTexture(ImTextureData& texture);
  void UpdateTextures(ImDrawData& draw_data);

  std::unique_ptr<rex::ui::ImmediateDrawer> drawer_;
  std::unordered_map<ImTextureData*, std::unique_ptr<rex::ui::ImmediateTexture>> textures_;
  std::deque<RetiredTexture> retired_;
  u64 frame_ = 0;

  plume::RenderCommandList* cmd_ = nullptr;
  plume::RenderFramebuffer* framebuffer_ = nullptr;
  u32 width_ = 0;
  u32 height_ = 0;

  std::vector<CachedDrawList> cached_lists_;
  float cached_display_w_ = 0.0f;
  float cached_display_h_ = 0.0f;
};

}  // namespace wos::native_renderer
