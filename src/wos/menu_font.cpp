#include "wos/menu_font.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include <rex/logging/log_category.h>

#include "wos/menu_font_data.h"

namespace wos::ui {
namespace {

ImFont* g_menu_font = nullptr;

}  // namespace

ImFont* MenuFont() { return g_menu_font; }

bool LoadMenuFont(ImGuiIO& io, float pixel_ratio) {
  // ImGui 1.92 bakes glyphs at `size * FontRasterizerDensity`, and a backend that scales its draw
  // list by the window-to-logical ratio wants that density to be that same ratio. Without this the
  // atlas rasterises a 18-unit run at 18 pixels and the projection stretches it over ~58 device
  // pixels, which is the blockiness the device audit saw.
  const float ratio = (pixel_ratio > 0.0f && std::isfinite(pixel_ratio)) ? pixel_ratio : 1.0f;
  io.DisplayFramebufferScale = ImVec2(ratio, ratio);

  const std::span<const unsigned char> bytes = MenuFontTtf();
  if (bytes.empty()) {
    REXLOG_WARN("wos: the bundled menu font is empty");
    return false;
  }

  ImFontConfig config;
  config.FontDataOwnedByAtlas = false;
  // Three glyphs of horizontal oversampling keep the stems of a squared techno face even; ImGui
  // 1.92 clamps these against the rasterisation density, so they never waste atlas space.
  config.OversampleH = 3;
  config.OversampleV = 2;
  config.PixelSnapH = false;
  static constexpr ImWchar kLatinRanges[] = {0x0020, 0x00FF, 0x2013, 0x2014, 0x2018, 0x2019,
                                             0x201C, 0x201D, 0x2022, 0x2026, 0};
  ImFontAtlas& fonts = *io.Fonts;
  ImFont* font = fonts.AddFontFromMemoryTTF(const_cast<unsigned char*>(bytes.data()),
                                            static_cast<int>(bytes.size()), kMenuBodySize, &config,
                                            kLatinRanges);
  if (font == nullptr) {
    REXLOG_WARN("wos: ImGui refused the bundled menu font ({} bytes)", bytes.size());
    return false;
  }
  io.FontDefault = font;
  g_menu_font = font;
  REXLOG_INFO(
      "wos: vector UI font 'Chakra Petch Regular' at {:.1f} logical px, rasterised at {:.2f}x "
      "({:.1f} device px) for a {:.2f}x panel scale",
      kMenuBodySize, ratio, kMenuBodySize * ratio, ratio);
  return true;
}

}  // namespace wos::ui
