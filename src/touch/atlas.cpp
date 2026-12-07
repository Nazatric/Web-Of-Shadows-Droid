#include "touch/atlas.h"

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
    ImGui::UnregisterUserTexture(texture_);
    IM_DELETE(texture_);
    texture_ = nullptr;
  }
}

bool Atlas::Ensure() {
  if (texture_ != nullptr) {
    return true;
  }
  if (failed_ || !ImGui::GetCurrentContext()) {
    return false;
  }
  const std::span<const unsigned char> png = sprites::AtlasPng();
  int width = 0;
  int height = 0;
  int channels = 0;
  stbi_uc* pixels = stbi_load_from_memory(png.data(), static_cast<int>(png.size()), &width, &height,
                                          &channels, 4);
  if (pixels == nullptr || width != static_cast<int>(sprites::kAtlasWidth) ||
      height != static_cast<int>(sprites::kAtlasHeight)) {
    REXLOG_ERROR("touch: the sprite atlas did not decode ({}x{} expected {}x{})", width, height,
                 sprites::kAtlasWidth, sprites::kAtlasHeight);
    if (pixels != nullptr) {
      stbi_image_free(pixels);
    }
    failed_ = true;
    return false;
  }
  ImTextureData* texture = IM_NEW(ImTextureData);
  texture->Create(ImTextureFormat_RGBA32, width, height);
  std::memcpy(texture->GetPixels(), pixels, static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
  texture->UseColors = true;
  texture->SetStatus(ImTextureStatus_WantCreate);
  stbi_image_free(pixels);
  ImGui::RegisterUserTexture(texture);
  texture_ = texture;
  ref_ = texture->GetTexRef();
  REXLOG_INFO("touch: sprite atlas {}x{} registered", width, height);
  return true;
}

const sprites::Sprite* Atlas::Find(std::string_view name) const {
  return texture_ != nullptr ? sprites::Find(name) : nullptr;
}

}  // namespace wos::touch
