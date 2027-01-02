#pragma once

#include <span>
#include <string_view>

#include <imgui.h>

#include "touch/sprites.h"

struct ImTextureData;  // imgui_internal.h; the pointer is all the header needs

namespace wos::touch {

// The sprite atlas as one ImGui texture. ImGui 1.92 takes a texture as an ImTextureData whose
// status asks the renderer to create it; the rex UI system's renderer honours those requests
// through the overlay drawer (the same path its font atlas takes), so the atlas needs no GPU
// code here. Created on the UI thread inside a frame; released with the overlay, while the
// ImGui context still exists.
class Atlas {
 public:
  Atlas() = default;
  ~Atlas();
  Atlas(const Atlas&) = delete;
  Atlas& operator=(const Atlas&) = delete;

  // Decodes and registers the texture on the first call. True once a sprite can be drawn; a
  // failure is reported once through the rex log, is not retried, and leaves the overlay drawing
  // shapes without sprites.
  bool Ensure();
  bool EnsureWos();

  bool ready() const { return texture_ != nullptr; }
  // True only after ImGui's renderer has actually uploaded the texture to the GPU and assigned
  // a valid handle; prevents AddImage(ImTextureID_Invalid) from rendering plain white squares.
  bool gpu_ready() const;
  const ImTextureRef& texture() const { return ref_; }

  // The sprite by name once ready, else null.
  const sprites::Sprite* Find(std::string_view name) const;
  const sprites::Sprite* FindWos(std::string_view name) const;

 private:
  bool EnsureFromPng(std::span<const unsigned char> png, uint32_t expected_w, uint32_t expected_h,
                     const char* label);
  ImTextureData* texture_ = nullptr;
  ImTextureRef ref_;
  bool failed_ = false;
};

}  // namespace wos::touch
