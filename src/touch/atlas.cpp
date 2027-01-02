#include "touch/atlas.h"
#include "touch/wos_touch_sprites.h"

#include <cstring>

#include <imgui_internal.h>  // ImTextureData, ImGui::RegisterUserTexture (ImGui 1.92's texture API)
#include <rex/logging/log_category.h>

// The SDK ships stb_image (thirdparty/stb) and compiles it into rexui for its own image decoding;
// this is a private, PNG-only copy for the host, so the two never share a symbol.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#define STBI_ONLY_PNG
#define STBI_NO_FAILURE_STRINGS
#include <stb_image.h>

namespace wos::touch {

Atlas::~Atlas() {
  if (texture_ != nullptr) {
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (ctx != nullptr && ImGui::GetPlatformIO().Textures.Data != nullptr &&
        ImGui::GetPlatformIO().Textures.Size > 0 &&
        texture_->Status != ImTextureStatus_Destroyed) {
      ImGui::UnregisterUserTexture(texture_);
    }
    IM_DELETE(texture_);
    texture_ = nullptr;
  }
}

bool Atlas::EnsureFromPng(std::span<const unsigned char> png, uint32_t expected_w,
                          uint32_t expected_h, const char* label) {
  if (texture_ != nullptr) {
    return true;
  }
  if (failed_ || !ImGui::GetCurrentContext()) {
    return false;
  }
  int width = 0;
  int height = 0;
  int channels = 0;
  stbi_uc* pixels = stbi_load_from_memory(png.data(), static_cast<int>(png.size()), &width, &height,
                                          &channels, 4);
  if (pixels == nullptr || width != static_cast<int>(expected_w) ||
      height != static_cast<int>(expected_h)) {
    REXLOG_ERROR("touch: {} atlas did not decode ({}x{} expected {}x{})", label, width, height,
                 expected_w, expected_h);
    if (pixels != nullptr) {
      stbi_image_free(pixels);
    }
    failed_ = true;
    return false;
  }
  ImTextureData* texture = IM_NEW(ImTextureData);
  texture->Create(ImTextureFormat_RGBA32, width, height);
  std::memcpy(texture->GetPixels(), pixels,
              static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
  texture->UseColors = true;
  texture->SetStatus(ImTextureStatus_WantCreate);
  stbi_image_free(pixels);
  ImGui::RegisterUserTexture(texture);
  texture_ = texture;
  ref_ = texture->GetTexRef();
  REXLOG_INFO("touch: {} atlas {}x{} registered", label, width, height);
  return true;
}

bool Atlas::Ensure() {
  return EnsureFromPng(sprites::AtlasPng(), sprites::kAtlasWidth, sprites::kAtlasHeight, "kenney");
}

bool Atlas::EnsureWos() {
  return EnsureFromPng(wos_sprites::AtlasPng(), wos_sprites::kAtlasWidth,
                       wos_sprites::kAtlasHeight, "wos-gameplay");
}

bool Atlas::gpu_ready() const {
  return texture_ != nullptr && texture_->Status == ImTextureStatus_OK &&
         texture_->TexID != ImTextureID_Invalid;
}

const sprites::Sprite* Atlas::Find(std::string_view name) const {
  return gpu_ready() ? sprites::Find(name) : nullptr;
}

const sprites::Sprite* Atlas::FindWos(std::string_view name) const {
  return gpu_ready() ? wos_sprites::Find(name) : nullptr;
}

}  // namespace wos::touch
