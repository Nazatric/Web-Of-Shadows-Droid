#pragma once

#include <memory>

#include <rex/types.h>
#include <rex/ui/presenter.h>

namespace rex::ui {

enum class ImmediateTextureFilter : u8 {
  kNearest,
  kLinear,
};

enum class ImmediatePrimitiveType : u8 {
  kLines,
  kTriangles,
};

class ImmediateTexture {
 public:
  ImmediateTexture(u32 width, u32 height) : width_(width), height_(height) {}
  virtual ~ImmediateTexture() = default;

  u32 width() const { return width_; }
  u32 height() const { return height_; }

 private:
  u32 width_ = 0;
  u32 height_ = 0;
};

struct ImmediateVertex {
  f32 x = 0.0f;
  f32 y = 0.0f;
  f32 u = 0.0f;
  f32 v = 0.0f;
  u32 color = 0;
};

struct ImmediateDrawBatch {
  const ImmediateVertex* vertices = nullptr;
  u32 vertex_count = 0;
  const u16* indices = nullptr;
  u32 index_count = 0;
};

struct ImmediateDraw {
  ImmediatePrimitiveType primitive_type = ImmediatePrimitiveType::kTriangles;
  u32 count = 0;
  u32 index_offset = 0;
  i32 base_vertex = 0;
  const ImmediateTexture* texture = nullptr;
  bool scissor = false;
  f32 scissor_left = 0.0f;
  f32 scissor_top = 0.0f;
  f32 scissor_right = 0.0f;
  f32 scissor_bottom = 0.0f;
};

class ImmediateDrawer {
 public:
  virtual ~ImmediateDrawer() = default;

  virtual std::unique_ptr<ImmediateTexture> CreateTexture(
      u32 width, u32 height, ImmediateTextureFilter filter, bool is_repeated,
      const u8* data) = 0;

  virtual void Begin(UIDrawContext& ctx, float coord_width, float coord_height) {
    (void)ctx;
    coord_w_ = coord_width;
    coord_h_ = coord_height;
  }
  virtual void BeginDrawBatch(const ImmediateDrawBatch& batch) = 0;
  virtual void Draw(const ImmediateDraw& draw) = 0;
  virtual void EndDrawBatch() = 0;
  virtual void End() {}

 protected:
  float coordinate_space_width() const { return coord_w_; }
  float coordinate_space_height() const { return coord_h_; }

 private:
  float coord_w_ = 0.0f;
  float coord_h_ = 0.0f;
};

}  // namespace rex::ui
