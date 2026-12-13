#pragma once

#include <rex/types.h>

namespace rex::ui {

class UIDrawContext {
 public:
  UIDrawContext(u32 width, u32 height) : width_(width), height_(height) {}
  virtual ~UIDrawContext() = default;

  u32 render_target_width() const { return width_; }
  u32 render_target_height() const { return height_; }

 private:
  u32 width_ = 0;
  u32 height_ = 0;
};

class AppUIDrawContext : public UIDrawContext {
 public:
  AppUIDrawContext(u32 width, u32 height) : UIDrawContext(width, height) {}
};

}  // namespace rex::ui
