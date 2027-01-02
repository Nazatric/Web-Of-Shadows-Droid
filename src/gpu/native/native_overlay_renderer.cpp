#include "gpu/native/native_overlay_renderer.h"

#include <bit>
#include <cstdint>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>
#include <rex/logging/log_category.h>

#include "gpu/imgui_overlay.h"

namespace wos::native_renderer {

namespace {

constexpr u64 kRetireFrames = 4;

static_assert(sizeof(ImDrawVert) == sizeof(rex::ui::ImmediateVertex));
static_assert(sizeof(ImDrawIdx) == sizeof(u16));

}  // namespace

NativeOverlayRenderer::NativeOverlayRenderer(std::unique_ptr<rex::ui::ImmediateDrawer> drawer)
    : drawer_(std::move(drawer)) {}

NativeOverlayRenderer::~NativeOverlayRenderer() {
  ReleaseTextures();
}

bool NativeOverlayRenderer::UploadTexture(ImTextureData& texture) {
  const u32 width = static_cast<u32>(texture.Width);
  const u32 height = static_cast<u32>(texture.Height);
  if (!drawer_ || texture.Pixels == nullptr || width == 0 || height == 0) {
    return false;
  }
  const u8* src_pixels = static_cast<const u8*>(texture.GetPixels());
  std::vector<u8> expanded;
  if (texture.Format == ImTextureFormat_Alpha8) {
    const size_t count = static_cast<size_t>(width) * height;
    expanded.resize(count * 4);
    for (size_t i = 0; i < count; ++i) {
      expanded[i * 4 + 0] = 0xFF;
      expanded[i * 4 + 1] = 0xFF;
      expanded[i * 4 + 2] = 0xFF;
      expanded[i * 4 + 3] = src_pixels[i];
    }
    src_pixels = expanded.data();
  }
  auto created = drawer_->CreateTexture(width, height, rex::ui::ImmediateTextureFilter::kLinear,
                                        true, src_pixels);
  if (!created) {
    static uint32_t s_upload_fail_logs = 0;
    if (s_upload_fail_logs < 8) {
      ++s_upload_fail_logs;
      REXLOG_ERROR("overlay: GPU texture upload failed for {}x{} (fmt={}); keeping WantCreate",
                   width, height, static_cast<int>(texture.Format));
    }
    return false;
  }
  std::unique_ptr<rex::ui::ImmediateTexture>& slot = textures_[&texture];
  if (slot) {
    retired_.push_back({frame_, std::move(slot)});
  }
  slot = std::move(created);
  texture.SetTexID(static_cast<ImTextureID>(std::bit_cast<std::uintptr_t>(slot.get())));
  texture.SetStatus(ImTextureStatus_OK);
  return true;
}

void NativeOverlayRenderer::RetireTexture(ImTextureData& texture) {
  if (auto found = textures_.find(&texture); found != textures_.end()) {
    retired_.push_back({frame_, std::move(found->second)});
    textures_.erase(found);
  }
  texture.SetTexID(ImTextureID_Invalid);
  texture.SetStatus(ImTextureStatus_Destroyed);
}

void NativeOverlayRenderer::UpdateTextures(ImDrawData& draw_data) {
  ++frame_;
  while (!retired_.empty() && frame_ - retired_.front().frame >= kRetireFrames) {
    retired_.pop_front();
  }
  if (draw_data.Textures == nullptr) {
    return;
  }
  for (ImTextureData* texture : *draw_data.Textures) {
    switch (texture->Status) {
      case ImTextureStatus_WantCreate:
      case ImTextureStatus_WantUpdates:
        UploadTexture(*texture);
        break;
      case ImTextureStatus_WantDestroy:
        RetireTexture(*texture);
        break;
      default:
        break;
    }
  }
}

void NativeOverlayRenderer::RenderOverlays(ImDrawData& draw_data) {
  cached_lists_.clear();
  cached_display_w_ = draw_data.DisplaySize.x;
  cached_display_h_ = draw_data.DisplaySize.y;
  if (!drawer_ || !cmd_ || !framebuffer_ || width_ == 0 || height_ == 0) {
    return;
  }
  eot::gpu::OverlayVideoLockScope lock_scope;
  UpdateTextures(draw_data);
  if (draw_data.CmdListsCount == 0 || draw_data.DisplaySize.x <= 0.0f ||
      draw_data.DisplaySize.y <= 0.0f) {
    return;
  }

  cached_lists_.reserve(draw_data.CmdLists.size());
  eot::gpu::OverlayDrawContext ctx(width_, height_, cmd_, framebuffer_);
  drawer_->Begin(ctx, draw_data.DisplaySize.x, draw_data.DisplaySize.y);
  for (const ImDrawList* list : draw_data.CmdLists) {
    CachedDrawList cached;
    const auto* vtx_ptr = reinterpret_cast<const rex::ui::ImmediateVertex*>(list->VtxBuffer.Data);
    const u32 vtx_cnt = static_cast<u32>(list->VtxBuffer.Size);
    const u16* idx_ptr = list->IdxBuffer.Data;
    const u32 idx_cnt = static_cast<u32>(list->IdxBuffer.Size);
    cached.vertices.assign(vtx_ptr, vtx_ptr + vtx_cnt);
    cached.indices.assign(idx_ptr, idx_ptr + idx_cnt);
    rex::ui::ImmediateDrawBatch batch;
    batch.vertices = vtx_ptr;
    batch.vertex_count = vtx_cnt;
    batch.indices = idx_ptr;
    batch.index_count = idx_cnt;
    drawer_->BeginDrawBatch(batch);
    for (const ImDrawCmd& cmd : list->CmdBuffer) {
      if (cmd.UserCallback != nullptr || cmd.ElemCount == 0) {
        continue;
      }
      rex::ui::ImmediateDraw draw;
      draw.primitive_type = rex::ui::ImmediatePrimitiveType::kTriangles;
      draw.count = cmd.ElemCount;
      draw.index_offset = cmd.IdxOffset;
      draw.base_vertex = static_cast<i32>(cmd.VtxOffset);
      const ImTextureID tex_id = cmd.GetTexID();
      draw.texture = tex_id == ImTextureID_Invalid
                         ? nullptr
                         : std::bit_cast<rex::ui::ImmediateTexture*>(
                               static_cast<std::uintptr_t>(tex_id));
      draw.scissor = true;
      draw.scissor_left = cmd.ClipRect.x - draw_data.DisplayPos.x;
      draw.scissor_top = cmd.ClipRect.y - draw_data.DisplayPos.y;
      draw.scissor_right = cmd.ClipRect.z - draw_data.DisplayPos.x;
      draw.scissor_bottom = cmd.ClipRect.w - draw_data.DisplayPos.y;
      cached.draws.push_back(draw);
      drawer_->Draw(draw);
    }
    drawer_->EndDrawBatch();
    cached_lists_.push_back(std::move(cached));
  }
  drawer_->End();
}

void NativeOverlayRenderer::ReplayLastOverlays() {
  if (!drawer_ || !cmd_ || !framebuffer_ || width_ == 0 || height_ == 0 ||
      cached_lists_.empty() || cached_display_w_ <= 0.0f || cached_display_h_ <= 0.0f) {
    return;
  }
  eot::gpu::OverlayVideoLockScope lock_scope;
  eot::gpu::OverlayDrawContext ctx(width_, height_, cmd_, framebuffer_);
  drawer_->Begin(ctx, cached_display_w_, cached_display_h_);
  for (const CachedDrawList& list : cached_lists_) {
    rex::ui::ImmediateDrawBatch batch;
    batch.vertices = list.vertices.data();
    batch.vertex_count = static_cast<u32>(list.vertices.size());
    batch.indices = list.indices.data();
    batch.index_count = static_cast<u32>(list.indices.size());
    drawer_->BeginDrawBatch(batch);
    for (const rex::ui::ImmediateDraw& draw : list.draws) {
      drawer_->Draw(draw);
    }
    drawer_->EndDrawBatch();
  }
  drawer_->End();
}

void NativeOverlayRenderer::ReleaseTextures() {
  cached_lists_.clear();
  eot::gpu::OverlayVideoLockScope lock_scope;
  // Reset every ImGui texture back to WantCreate so the very next frame after surface resume
  // cleanly re-uploads the font atlas, gameplay/menu atlases, and all UI skin textures instead of
  // rendering freed dangling OverlayTexture* pointers as solid black.
  if (ImGui::GetCurrentContext() != nullptr) {
    ImGuiPlatformIO& pio = ImGui::GetPlatformIO();
    for (ImTextureData* texture : pio.Textures) {
      if (texture != nullptr && texture->Status != ImTextureStatus_Destroyed &&
          texture->Status != ImTextureStatus_WantDestroy) {
        texture->SetTexID(ImTextureID_Invalid);
        texture->SetStatus(ImTextureStatus_WantCreate);
      }
    }
  }
  for (auto& [texture, _] : textures_) {
    if (texture != nullptr && texture->Status != ImTextureStatus_Destroyed &&
        texture->Status != ImTextureStatus_WantDestroy) {
      texture->SetTexID(ImTextureID_Invalid);
      texture->SetStatus(ImTextureStatus_WantCreate);
    }
  }
  textures_.clear();
  retired_.clear();
}

}  // namespace wos::native_renderer
