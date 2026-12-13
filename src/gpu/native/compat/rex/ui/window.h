#pragma once

#if defined(__has_include_next)
#if __has_include_next(<rex/ui/window.h>)
#include_next <rex/ui/window.h>
#endif
#endif

#include <rex/types.h>

namespace rex::ui {

class Window {
 public:
  Window(void* native_handle, u32 width, u32 height)
      : native_handle_(native_handle), width_(width), height_(height) {}

  void* GetNativeWindowHandle() const { return native_handle_; }
  u32 GetActualPhysicalWidth() const { return width_; }
  u32 GetActualPhysicalHeight() const { return height_; }

  void Update(void* native_handle, u32 width, u32 height) {
    native_handle_ = native_handle;
    width_ = width;
    height_ = height;
  }

 private:
  void* native_handle_ = nullptr;
  u32 width_ = 0;
  u32 height_ = 0;
};

}  // namespace rex::ui
