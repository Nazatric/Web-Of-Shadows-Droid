#include "wos/ui_assets.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <filesystem>

#include <imgui_internal.h>  // ImTextureData, ImGui::RegisterUserTexture (ImGui 1.92's texture API)
#include <rex/logging/log_category.h>

#include "wos/asset_pack.h"

namespace wos::ui {

namespace {

// The wordmark and the web backdrop are authored on solid black for an additive blend, which is how
// the game composites them over its banners. ImGui's pipeline only alpha-blends, so the black is
// keyed out into alpha; drawn over a dark band the result matches the shipped look.
void ScreenToAlpha(std::vector<uint8_t>& rgba) {
  for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
    const uint8_t m = std::max(std::max(rgba[i], rgba[i + 1]), rgba[i + 2]);
    if (m == 0) {
      rgba[i] = 0;
      rgba[i + 1] = 0;
      rgba[i + 2] = 0;
      rgba[i + 3] = 0;
      continue;
    }
    const uint32_t scale = (255u << 8) / m;
    for (size_t c = 0; c < 3; ++c) {
      rgba[i + c] = static_cast<uint8_t>(std::min<uint32_t>(255u, (rgba[i + c] * scale) >> 8));
    }
    rgba[i + 3] = m;
  }
}

bool ScreenBlended(std::string_view name) {
  return name == kTitleWordmark || name == kWebBackdrop;
}

}  // namespace

Skin::~Skin() { Release(); }

bool Skin::has_font() const { return atlas_ != nullptr && atlas_->has_font; }

void Skin::Release() {
  for (ImTextureData* texture : textures_) {
    if (texture == nullptr) {
      continue;
    }
    ImGui::UnregisterUserTexture(texture);
    IM_DELETE(texture);
  }
  textures_.clear();
  registered_.clear();
  atlas_.reset();
}

bool Skin::Ensure(const std::string& game_root, const std::string& cache_dir) {
  if (atlas_ != nullptr) {
    return true;
  }
  if (failed_ || game_root.empty() || !ImGui::GetCurrentContext()) {
    return false;
  }
  // A folder without the pack is not a failure, it is the wrong folder: the caller may be trying
  // the config folder before the game folder the player picked. Only an unreadable pack is final,
  // so a second Ensure with the real root still works.
  std::error_code ec;
  const std::filesystem::path pack_path =
      std::filesystem::path(game_root) / "game" / "packs" / "GAME.XEPACK";
  if (!std::filesystem::exists(pack_path, ec)) {
    return false;
  }
  std::string error;
  atlas_ = pack::LoadUiAtlas(game_root, cache_dir, &error);
  if (atlas_ == nullptr) {
    REXLOG_WARN("wos: the authentic UI assets are unavailable: {}", error);
    failed_ = true;
    return false;
  }
  for (const auto& entry : atlas_->textures) {
    const pack::Texture& source = entry.second;
    if (!source.valid()) {
      continue;
    }
    std::vector<uint8_t> pixels = source.rgba;
    if (ScreenBlended(entry.first)) {
      ScreenToAlpha(pixels);
    }
    ImTextureData* texture = IM_NEW(ImTextureData);
    texture->Create(ImTextureFormat_RGBA32, source.width, source.height);
    std::memcpy(texture->GetPixels(), pixels.data(), pixels.size());
    texture->UseColors = true;
    texture->SetStatus(ImTextureStatus_WantCreate);
    ImGui::RegisterUserTexture(texture);
    textures_.push_back(texture);

    SkinTexture& slot = registered_[entry.first];
    slot.ref = texture->GetTexRef();
    slot.width = source.width;
    slot.height = source.height;
  }
  if (!atlas_->missing.empty()) {
    std::string names;
    for (const std::string& name : atlas_->missing) {
      if (!names.empty()) {
        names += ", ";
      }
      names += name;
    }
    REXLOG_INFO("wos: UI pack lacks some decorations ({}); the menu draws without them: {}",
                atlas_->missing.size(), names);
  }
  REXLOG_INFO("wos: authentic UI skin ready: {} textures, bitmap font {}", textures_.size(),
              atlas_->has_font ? "present" : "missing");
  return true;
}

const SkinTexture& Skin::Texture(std::string_view name) const {
  if (!registered_.empty()) {
    const auto hit = registered_.find(std::string(name));
    if (hit != registered_.end()) {
      return hit->second;
    }
  }
  return empty_;
}

void Skin::SetPixelRatio(float ratio) {
  if (!(ratio > 0.0f) || !std::isfinite(ratio)) {
    return;
  }
  pixel_ratio_ = std::clamp(ratio, 1.0f, 8.0f);
}

float Skin::CrispSize() const {
  if (!has_font()) {
    return FLT_MAX;
  }
  const float units = atlas_->font.baseline - atlas_->font.top;
  if (!(units > 0.0f)) {
    return FLT_MAX;
  }
  return units / pixel_ratio_;
}

float Skin::LineHeight(float size) const {
  if (!has_font() || size <= 0.0f) {
    return size * 1.2f;
  }
  const float units = atlas_->font.baseline - atlas_->font.top;
  if (units <= 0.0f) {
    return size * 1.2f;
  }
  return size * atlas_->font.line_height / units;
}

float Skin::TextWidth(std::string_view text, float size) const {
  if (!has_font() || size <= 0.0f) {
    return 0.0f;
  }
  const pack::Font& font = atlas_->font;
  const float units = font.baseline - font.top;
  if (units <= 0.0f) {
    return 0.0f;
  }
  const float scale = size / units;
  float pen = 0.0f;
  for (const char ch : text) {
    if (ch == '\n') {
      break;
    }
    const pack::Glyph* glyph = font.Find(static_cast<char32_t>(static_cast<unsigned char>(ch)));
    pen += (glyph != nullptr ? glyph->advance : units * 0.5f) * scale;
  }
  return pen;
}

void Skin::Text(ImDrawList& dl, ImVec2 pos, std::string_view text, float size, ImU32 color) const {
  if (!has_font() || size <= 0.0f || text.empty()) {
    return;
  }
  const pack::Font& font = atlas_->font;
  const SkinTexture& page = Texture(font.atlas);
  if (!page.valid()) {
    return;
  }
  const float units = font.baseline - font.top;
  if (units <= 0.0f) {
    return;
  }
  const float scale = size / units;
  const float u = 1.0f / static_cast<float>(page.width);
  const float v = 1.0f / static_cast<float>(page.height);
  // Glyphs are authored on whole pixels: land them on whole device pixels so the sampler copies the
  // atlas instead of interpolating between texels.
  const float ratio = pixel_ratio_;
  auto snap = [ratio](float value) { return std::round(value * ratio) / ratio; };
  const float origin_x = snap(pos.x);
  const float origin_y = snap(pos.y);
  float pen = 0.0f;
  for (const char ch : text) {
    if (ch == '\n') {
      break;
    }
    const pack::Glyph* glyph = font.Find(static_cast<char32_t>(static_cast<unsigned char>(ch)));
    if (glyph == nullptr) {
      pen += units * 0.5f * scale;
      continue;
    }
    if (glyph->w > 1.0f && glyph->h > 1.0f) {
      const ImVec2 q0(snap(origin_x + pen), origin_y + glyph->y_offset * scale);
      const ImVec2 q1(q0.x + glyph->w * scale, q0.y + glyph->h * scale);
      dl.AddImage(page.ref, q0, q1, ImVec2(glyph->x * u, glyph->y * v),
                  ImVec2((glyph->x + glyph->w) * u, (glyph->y + glyph->h) * v), color);
    }
    pen += glyph->advance * scale;
  }
}

void Skin::TextAligned(ImDrawList& dl, ImVec2 pos, std::string_view text, float size, ImU32 color,
                       TextAlign align) const {
  if (align != TextAlign::kLeft) {
    const float width = TextWidth(text, size);
    pos.x -= align == TextAlign::kCenter ? width * 0.5f : width;
  }
  Text(dl, pos, text, size, color);
}

void Skin::Image(ImDrawList& dl, std::string_view name, ImVec2 p0, ImVec2 p1, ImU32 tint) const {
  const SkinTexture& texture = Texture(name);
  if (!texture.valid()) {
    return;
  }
  dl.AddImage(texture.ref, p0, p1, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), tint);
}

void Skin::ImageUv(ImDrawList& dl, std::string_view name, ImVec2 p0, ImVec2 p1, ImVec2 uv0,
                   ImVec2 uv1, ImU32 tint) const {
  const SkinTexture& texture = Texture(name);
  if (!texture.valid()) {
    return;
  }
  dl.AddImage(texture.ref, p0, p1, uv0, uv1, tint);
}

void Skin::ImageTiled(ImDrawList& dl, std::string_view name, ImVec2 p0, ImVec2 p1, float tile,
                      ImU32 tint) const {
  const SkinTexture& texture = Texture(name);
  if (!texture.valid() || tile <= 0.5f || p1.x <= p0.x || p1.y <= p0.y) {
    return;
  }
  const float tile_w = tile * static_cast<float>(texture.width) / static_cast<float>(texture.height);
  if (tile_w <= 0.5f) {
    return;
  }
  dl.PushClipRect(p0, p1, true);
  for (float y = p0.y; y < p1.y; y += tile) {
    for (float x = p0.x; x < p1.x; x += tile_w) {
      dl.AddImage(texture.ref, ImVec2(x, y), ImVec2(x + tile_w, y + tile), ImVec2(0.0f, 0.0f),
                  ImVec2(1.0f, 1.0f), tint);
    }
  }
  dl.PopClipRect();
}

namespace {
Skin* g_skin = nullptr;
}  // namespace

Skin& Global() {
  if (g_skin == nullptr) {
    g_skin = new Skin();
  }
  return *g_skin;
}

void ResetGlobal() {
  delete g_skin;
  g_skin = nullptr;
}

}  // namespace wos::ui
