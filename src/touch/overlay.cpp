#include "touch/overlay.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <imgui.h>

#include <rex/app/app.h>
#include <rex/logging/log_category.h>
#include <rex/path_settings.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>

#include "hooks/game_state.h"
#include "hooks/game_state_model.h"
#include "hooks/menu_options_hooks.h"
#include "hooks/pause_menu_data.h"
#include "touch/atlas.h"
#include "touch/controller_mode.h"
#include "touch/controls.h"
#include "touch/layout.h"
#include "touch/settings.h"
#include "wos/menu_font.h"
#include "touch/sprites.h"
#include "touch/wos_touch_sprites.h"
#include "wos/loose_gamepad.h"
#include "wos/gpu_driver_ui.h"
#include "wos/paths.h"
#include "wos/ui_assets.h"
#include "wos/video_settings.h"
#if defined(WOS_ENABLE_NATIVE_RENDERER)
#include "gpu/native/native_renderer.h"
#endif

namespace wos::touch {

namespace {

constexpr ImU32 kControlColor = IM_COL32(255, 255, 255, 255);
constexpr ImU32 kPressedColor = IM_COL32(225, 45, 57, 255);    // Spider-Man crimson active glow
constexpr ImU32 kSprintColor = IM_COL32(139, 92, 246, 255);    // Symbiote violet outer-rim sprint
constexpr ImU32 kStickColor = IM_COL32(255, 255, 255, 255);

// The shipped menu palette, taken from the textures themselves: ui_shell_red is a solid (191,32,0)
// fill, ui_shell_panel_black_opa is (57,57,57) at 46% alpha and ui_shell_white_opa is white at 67%.
constexpr ImU32 kMenuRed = IM_COL32(191, 32, 0, 255);
constexpr ImU32 kMenuText = IM_COL32(238, 241, 246, 255);
constexpr ImU32 kMenuTextDim = IM_COL32(166, 176, 190, 235);
constexpr ImU32 kMenuInk = IM_COL32(8, 10, 14, 255);
constexpr ImU32 kMenuHairline = IM_COL32(255, 255, 255, 26);

constexpr ImGuiWindowFlags kTransparentWindow =
    ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings |
    ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoBringToFrontOnFocus |
    ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
    ImGuiWindowFlags_NoMove;

constexpr ImGuiWindowFlags kPanelWindow =
    ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
    ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
    ImGuiWindowFlags_NoFocusOnAppearing;

ImU32 WithAlpha(ImU32 color, float alpha) {
  return IM_COL32((color >> IM_COL32_R_SHIFT) & 0xFF, (color >> IM_COL32_G_SHIFT) & 0xFF,
                  (color >> IM_COL32_B_SHIFT) & 0xFF, static_cast<int>(alpha * 255.0f));
}

ImU32 Rgb(uint32_t rgb, float alpha) {
  return IM_COL32((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF,
                  static_cast<int>(std::clamp(alpha, 0.0f, 1.0f) * 255.0f));
}

// --- The authentic menu type and palette -------------------------------------------------------
//
// The menu is drawn with the port's bundled vector face (wos/menu_font.cpp, Chakra Petch Regular
// from assets/fonts), rasterised by ImGui at `size * pixel_ratio` and projected back down by the
// same ratio: every run lands on whole device pixels of the 2712x1220 swap chain instead of being
// magnified from a bitmap. The pack's `i_positec` atlas stays in wos/ui_assets for the artwork and
// as a last-resort fallback if the vector face cannot be parsed.

const wos::ui::Skin& MenuSkin() { return wos::ui::Global(); }

// The overlay draws in ImGui's logical space, which the host divides by the panel's display density
// (a 2712-pixel-wide phone gives ~834-904 ImGui units). `io.DisplayFramebufferScale` carries that
// density, so ImGui bakes each glyph at the physical size while the layout stays in logical units.
float g_menu_pixel_ratio = 1.0f;

struct SwipeScrollState {
  bool active = false;
  bool dragging_v = false;
  bool dragging_h = false;
  bool just_released_drag = false;
  bool released_h = false;
  float start_x = 0.0f;
  float start_y = 0.0f;
  float last_x = 0.0f;
  float last_y = 0.0f;
  float horiz_accum = 0.0f;
  float velocity_y = 0.0f;
  int64_t last_ms = 0;
};

SwipeScrollState g_rows_swipe;
SwipeScrollState g_sidebar_swipe;
SwipeScrollState* g_active_swipe = nullptr;
int g_active_horiz_steps = 0;
bool g_setting_changed_this_frame = false;
int64_t g_pending_save_deadline_ms = 0;

float MenuPixelRatio() { return g_menu_pixel_ratio; }

/** The size the body run is authored at; the panel ratio turns it into device pixels. */
float MenuCrisp() { return wos::ui::kMenuBodySize; }

/** The scale the layout is derived from. */
float MenuBase() {
  const float wanted = std::max(12.0f, ImGui::GetFontSize());
  return std::max(8.0f, std::min(wanted, MenuCrisp()));
}

/** Clamps a requested size to the menu's type scale. */
float MenuFit(float size) { return std::min(size, MenuBase()); }

/** A thickness given in device pixels, expressed in the overlay's logical units. */
float MenuPx(float device_px) { return device_px / std::max(1.0f, MenuPixelRatio()); }

float MenuLineHeight(float size) {
  const float fitted = MenuFit(size);
  const wos::ui::Skin& skin = MenuSkin();
  if (wos::ui::MenuFont() == nullptr && skin.has_font()) {
    return skin.LineHeight(fitted);
  }
  return ImGui::GetFont()->CalcTextSizeA(fitted, FLT_MAX, 0.0f, "Ag").y;
}

float MenuTextWidth(const char* text, float size) {
  if (text == nullptr || *text == '\0' || size <= 0.0f) {
    return 0.0f;
  }
  const float fitted = MenuFit(size);
  const wos::ui::Skin& skin = MenuSkin();
  if (wos::ui::MenuFont() == nullptr && skin.has_font()) {
    return skin.TextWidth(text, fitted);
  }
  return ImGui::GetFont()->CalcTextSizeA(fitted, FLT_MAX, 0.0f, text).x;
}

/** Shrinks a text run slightly (never below 68%) when it would overflow its column. */
float FitTextSize(const char* text, float size, float max_w) {
  if (text == nullptr || *text == '\0' || max_w <= 0.0f || size <= 0.0f) {
    return size;
  }
  const float w = MenuTextWidth(text, size);
  if (w <= max_w || w <= 0.0f) {
    return size;
  }
  return std::max(size * 0.68f, size * max_w / w);
}

/** `pos.y` is the top of the text row, `pos.x` the left/centre/right edge. */
void MenuText(ImDrawList& dl, ImVec2 pos, const char* text, float size, ImU32 color,
              wos::ui::TextAlign align = wos::ui::TextAlign::kLeft) {
  if (text == nullptr || *text == '\0' || size <= 0.0f) {
    return;
  }
  const float fitted = MenuFit(size);
  const wos::ui::Skin& skin = MenuSkin();
  if (wos::ui::MenuFont() == nullptr && skin.has_font()) {
    skin.TextAligned(dl, pos, text, fitted, color, align);
    return;
  }
  ImFont* font = ImGui::GetFont();
  const ImVec2 extent = font->CalcTextSizeA(fitted, FLT_MAX, 0.0f, text);
  float x = pos.x;
  if (align == wos::ui::TextAlign::kCenter) {
    x -= extent.x * 0.5f;
  } else if (align == wos::ui::TextAlign::kRight) {
    x -= extent.x;
  }
  // Whole-device-pixel text origin: the projection multiplies by the panel ratio, so snapping in
  // logical units keeps the glyph phase stable while the menu moves.
  const float ratio = std::max(1.0f, MenuPixelRatio());
  x = std::round(x * ratio) / ratio;
  const float y = std::round(pos.y * ratio) / ratio;
  dl.AddText(font, fitted, ImVec2(x, y), color, text);
}


/** A one-line informational note inside the row pane, in the game's font. */
void MenuNote(const char* text, ImU32 color) {
  if (text == nullptr || *text == '\0') {
    return;
  }
  const float size = MenuBase() * 0.78f;
  const float line = MenuLineHeight(size);
  const ImVec2 p0 = ImGui::GetCursorScreenPos();
  const float avail = ImGui::GetContentRegionAvail().x;
  MenuText(*ImGui::GetWindowDrawList(), ImVec2(p0.x + 12.0f, p0.y + 1.0f), text, size, color);
  ImGui::Dummy(ImVec2(avail, line + 5.0f));
}

/** A word-wrapped paragraph in the game's font. */
void MenuParagraph(const char* text, ImU32 color) {
  if (text == nullptr || *text == '\0') {
    return;
  }
  const float size = MenuBase() * 0.78f;
  const float line = MenuLineHeight(size);
  const float avail = std::max(80.0f, ImGui::GetContentRegionAvail().x - 24.0f);
  const ImVec2 p0 = ImGui::GetCursorScreenPos();
  ImDrawList& dl = *ImGui::GetWindowDrawList();
  float y = p0.y;
  std::string current;
  const char* word = text;
  while (*word != '\0') {
    while (*word == ' ') {
      ++word;
    }
    const char* start = word;
    while (*word != '\0' && *word != ' ') {
      ++word;
    }
    if (word == start) {
      break;
    }
    std::string candidate(current);
    if (!candidate.empty()) {
      candidate += ' ';
    }
    candidate.append(start, static_cast<size_t>(word - start));
    if (!current.empty() && MenuTextWidth(candidate.c_str(), size) > avail) {
      MenuText(dl, ImVec2(p0.x + 12.0f, y), current.c_str(), size, color);
      y += line;
      current.assign(start, static_cast<size_t>(word - start));
    } else {
      current.swap(candidate);
    }
  }
  if (!current.empty()) {
    MenuText(dl, ImVec2(p0.x + 12.0f, y), current.c_str(), size, color);
    y += line;
  }
  ImGui::Dummy(ImVec2(avail, std::max(line, y - p0.y) + 5.0f));
}

/** printf-style MenuNote, standing in for ImGui::TextDisabled across the section bodies. */
void MenuNoteF(const char* format, ...) {
  char buffer[512];
  va_list args;
  va_start(args, format);
  std::vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);
  MenuNote(buffer, kMenuTextDim);
}

/** printf-style wrapped paragraph, standing in for ImGui::TextWrapped. */
void MenuParagraphF(const char* format, ...) {
  char buffer[1024];
  va_list args;
  va_start(args, format);
  std::vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);
  MenuParagraph(buffer, kMenuTextDim);
}

/** A one-line caution in the shipped palette's warm accent. */
void MenuWarn(const char* text) { MenuNote(text, IM_COL32(226, 148, 74, 240)); }

void DrawLabel(ImDrawList& dl, const char* text, ImVec2 center, float size, ImU32 color) {
  if (text == nullptr || *text == '\0') {
    return;
  }
  ImFont* font = ImGui::GetFont();
  const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
  dl.AddText(font, size, ImVec2(center.x - extent.x * 0.5f, center.y - extent.y * 0.5f), color,
             text);
}

void DrawSprite(ImDrawList& dl, const Atlas& atlas, const sprites::Sprite& sprite, float cx,
                float cy, float height, ImU32 color) {
  const float width = height * static_cast<float>(sprite.w) / static_cast<float>(sprite.h);
  const float u0 =
      (static_cast<float>(sprite.x) + 0.5f) / static_cast<float>(sprites::kAtlasWidth);
  const float v0 =
      (static_cast<float>(sprite.y) + 0.5f) / static_cast<float>(sprites::kAtlasHeight);
  const float u1 = (static_cast<float>(sprite.x) + static_cast<float>(sprite.w) - 0.5f) /
                   static_cast<float>(sprites::kAtlasWidth);
  const float v1 = (static_cast<float>(sprite.y) + static_cast<float>(sprite.h) - 0.5f) /
                   static_cast<float>(sprites::kAtlasHeight);
  dl.AddImage(atlas.texture(), ImVec2(cx - width * 0.5f, cy - height * 0.5f),
              ImVec2(cx + width * 0.5f, cy + height * 0.5f), ImVec2(u0, v0), ImVec2(u1, v1),
              color);
}

bool DrawSpriteControl(ImDrawList& dl, const Atlas& atlas, const DrawItem& item, const Control& c,
                       float alpha, bool labels, float font_size) {
  const ImU32 white = Rgb(0xFFFFFF, alpha);
  const ImU32 glyph_tint = Rgb(sprites::GlyphColor(c.label), alpha);
  const float visibility = item.floating && !item.pressed ? alpha * 0.45f : alpha;
  const ImU32 shape_tint = Rgb(0xFFFFFF, visibility);
  const ImVec2 center(item.x, item.y);
  if (c.IsStick()) {
    const sprites::Sprite* pad = atlas.Find(sprites::ShapeFor(c));
    if (pad == nullptr) {
      return false;
    }
    const float pad_size = item.radius * 2.0f;
    DrawSprite(dl, atlas, *pad, item.x, item.y, pad_size, shape_tint);
    const sprites::Sprite* nub = atlas.Find(sprites::NubFor(pad->name));
    if (nub != nullptr) {
      const float nub_size = pad_size * static_cast<float>(nub->h) / static_cast<float>(pad->h);
      const float nx = item.x + item.knob_dx;
      const float ny = item.y + item.knob_dy;
      DrawSprite(dl, atlas, *nub, nx, ny, nub_size, shape_tint);
      if (item.pressed) {
        if (const sprites::Sprite* glow = atlas.Find(sprites::NubHighlightFor(pad->name))) {
          DrawSprite(dl, atlas, *glow, nx, ny, nub_size, shape_tint);
        }
      }
    }
    return true;
  }
  const sprites::Sprite* shape = atlas.Find(sprites::ShapeFor(c));
  if (shape == nullptr) {
    return false;
  }
  const float flash = item.pressed ? 1.0f : std::clamp(item.press_flash, 0.0f, 1.0f);
  const bool is_dpad =
      c.kind == ControlKind::kButton && (c.button & (kDPadUp | kDPadDown | kDPadLeft | kDPadRight));
  const int tint_r = static_cast<int>(255.0f + (180.0f - 255.0f) * flash);
  const int tint_g = static_cast<int>(255.0f + (225.0f - 255.0f) * flash);
  const int tint_b = 255;
  const ImU32 active_shape_tint = IM_COL32(
      tint_r, tint_g, tint_b,
      static_cast<int>(std::min(1.0f, visibility * (1.0f + 0.30f * flash)) * 255.0f));
  float height = item.radius * 2.0f;
  if (shape->w > shape->h) {
    height *= 0.75f;
  } else if (is_dpad) {
    height *= 1.15f;
  }
  const float draw_h = height * (1.0f + 0.12f * flash);
  // Dedicated AAA mobile Spider-Man touch styling: smoked dark-glass medallions with subtle
  // crimson/steel accents (crimson on combat actions, clean steel on traversal/utility).
  const bool is_combat =
      c.kind == ControlKind::kButton && (c.button & (kX | kY | kB)) != 0;
  const bool is_utility =
      c.kind == ControlKind::kButton && (c.button & (kRightThumb | kBack | kStart)) != 0;
  const float base_glass_alpha = is_utility ? (alpha * 0.56f) : (alpha * 0.78f);
  const float glass_r = item.radius * (is_dpad ? 0.86f : 0.94f) * (1.0f + 0.06f * flash);
  dl.AddCircleFilled(center, glass_r,
                     IM_COL32(8, 11, 18, static_cast<int>(std::min(1.0f, base_glass_alpha + 0.20f * flash) * 255.0f)));
  const ImU32 idle_rim =
      is_combat ? IM_COL32(215, 68, 78, static_cast<int>(alpha * 145.0f))
                : IM_COL32(210, 224, 242, static_cast<int>(alpha * (is_utility ? 85.0f : 120.0f)));
  dl.AddCircle(center, glass_r,
               flash > 0.01f ? IM_COL32(235, 58, 70, static_cast<int>((0.75f + 0.25f * flash) * 255.0f))
                             : idle_rim,
               0, is_dpad ? 1.3f : (flash > 0.01f ? 2.2f : 1.5f));
  DrawSprite(dl, atlas, *shape, item.x, item.y, draw_h, active_shape_tint);
  if (flash > 0.01f) {
    if (const sprites::Sprite* glow = atlas.Find(sprites::HighlightFor(shape->name))) {
      DrawSprite(dl, atlas, *glow, item.x, item.y, draw_h, Rgb(0xFFFFFF, std::min(1.0f, alpha * 1.25f) * flash));
    }
  }
  if (is_dpad) {
    // Crisp directional chevron vector triangle instead of overflowing UP/LEFT/RIGHT/DOWN text.
    const float cr = item.radius * 0.44f * (1.0f + 0.12f * flash);
    const ImU32 arrow_col = Rgb(flash > 0.01f ? 0xFFFFFF : 0xE6EEF8, std::min(1.0f, alpha + 0.22f));
    if (c.button == kDPadUp) {
      dl.AddTriangleFilled(ImVec2(center.x, center.y - cr),
                           ImVec2(center.x - cr * 0.85f, center.y + cr * 0.65f),
                           ImVec2(center.x + cr * 0.85f, center.y + cr * 0.65f), arrow_col);
    } else if (c.button == kDPadDown) {
      dl.AddTriangleFilled(ImVec2(center.x, center.y + cr),
                           ImVec2(center.x - cr * 0.85f, center.y - cr * 0.65f),
                           ImVec2(center.x + cr * 0.85f, center.y - cr * 0.65f), arrow_col);
    } else if (c.button == kDPadLeft) {
      dl.AddTriangleFilled(ImVec2(center.x - cr, center.y),
                           ImVec2(center.x + cr * 0.65f, center.y - cr * 0.85f),
                           ImVec2(center.x + cr * 0.65f, center.y + cr * 0.85f), arrow_col);
    } else {
      dl.AddTriangleFilled(ImVec2(center.x + cr, center.y),
                           ImVec2(center.x - cr * 0.65f, center.y - cr * 0.85f),
                           ImVec2(center.x - cr * 0.65f, center.y + cr * 0.85f), arrow_col);
    }
    return true;
  }
  if (!labels) {
    return true;
  }
  if (const sprites::Sprite* glyph = atlas.Find(sprites::GlyphFor(c.label))) {
    const bool show_sub = !c.label.empty() &&
                          (c.kind != ControlKind::kButton ||
                           (c.button & (kA | kB | kX | kY | kLeftShoulder | kRightShoulder |
                                        kLeftThumb | kRightThumb | kBack | kStart)) != 0);
    const float icon_y = show_sub ? (item.y - item.radius * 0.14f) : item.y;
    const float shape_w = draw_h * static_cast<float>(shape->w) / static_cast<float>(shape->h);
    const float max_glyph_h_for_w =
        shape_w * 0.56f * static_cast<float>(glyph->h) / static_cast<float>(glyph->w);
    const float glyph_h = std::min(draw_h * (show_sub ? 0.44f : 0.56f), max_glyph_h_for_w);
    DrawSprite(dl, atlas, *glyph, item.x, icon_y, glyph_h, glyph_tint);
    if (show_sub) {
      const float sub_sz = std::clamp(font_size * 0.56f, 9.5f, 14.0f);
      DrawLabel(dl, c.label.c_str(), ImVec2(item.x, item.y + item.radius * 0.54f), sub_sz,
                WithAlpha(IM_COL32(232, 240, 250, 255), std::min(1.0f, alpha * 0.92f)));
    }
  } else {
    DrawLabel(dl, c.label.c_str(), center, font_size * 0.78f, white);
  }
  return true;
}

std::string ReadSettingText(std::string_view name, std::string_view fallback = "") {
  if (auto found = REX_SETTINGS().Find(name); found && *found) {
    return (*found)->GetText();
  }
  return std::string(fallback);
}

bool WriteSettingText(std::string_view name, std::string_view value) {
  auto wr = REX_SETTINGS().SetText(name, value);
  if (!wr) {
    REXLOG_WARN("wos: could not set '{}'='{}': {}", name, value, wr.error().message);
    return false;
  }
  return true;
}

void SaveAllSettingsToConfig() {
  const std::filesystem::path file = REX_PATHS().config_file.Get();
  if (file.empty()) {
    return;
  }
  if (auto written = REX_SETTINGS().Save(file); !written) {
    REXLOG_WARN("wos: could not save settings to {}: {}", file.string(),
                written.error().message);
  }
}

// Restart-scoped settings stage Set() into GetText() while Get() stays at the boot-time value.
// Reading GetText() keeps rows from snapping back to the old value after the player taps them.
template <typename SettingT>
int32_t ReadStagedInt(const SettingT& setting) {
  const std::string text = setting.GetText();
  char* end = nullptr;
  const long val = std::strtol(text.c_str(), &end, 10);
  return (end != nullptr && end != text.c_str()) ? static_cast<int32_t>(val) : setting.Get();
}

template <typename SettingT>
bool ReadStagedBool(const SettingT& setting) {
  const std::string text = setting.GetText();
  if (text == "true" || text == "1") {
    return true;
  }
  if (text == "false" || text == "0") {
    return false;
  }
  return setting.Get();
}

void PushNativeCardStyle(const ImGuiIO& io) {
  const float base = std::max(12.0f, ImGui::GetFontSize());
  // Spider-Man: Web of Shadows native Xbox 360 tactical UI aesthetic: sharp geometric panels,
  // smoked obsidian backing, hairline steel borders, and white/crimson selection highlights.
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.2f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(base * 0.85f, base * 0.65f));
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(base * 0.60f, base * 0.40f));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(base * 0.45f, base * 0.42f));
  ImGui::PushStyleVar(ImGuiStyleVar_GrabMinSize, std::max(14.0f, io.DisplaySize.y * 0.036f));
  ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, std::max(7.0f, io.DisplaySize.y * 0.012f));

  ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.035f, 0.043f, 0.062f, 0.93f));
  ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.62f, 0.70f, 0.82f, 0.60f));
  ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.09f, 0.11f, 0.16f, 0.94f));
  ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.16f, 0.20f, 0.28f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.24f, 0.28f, 0.36f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.09f, 0.11f, 0.16f, 0.96f));
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.22f, 0.26f, 0.34f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.80f, 0.14f, 0.20f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.86f, 0.16f, 0.22f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, ImVec4(0.95f, 0.97f, 1.0f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_CheckMark, ImVec4(0.92f, 0.20f, 0.26f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.92f, 0.95f, 0.99f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0.05f, 0.06f, 0.09f, 0.75f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(0.48f, 0.54f, 0.64f, 0.65f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ImVec4(0.76f, 0.82f, 0.90f, 0.85f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, ImVec4(0.94f, 0.96f, 1.0f, 1.0f));
  ImGui::PushStyleColor(ImGuiCol_Separator, ImVec4(0.45f, 0.52f, 0.64f, 0.42f));
}

void PopNativeCardStyle() {
  ImGui::PopStyleColor(17);
  ImGui::PopStyleVar(11);
}

// The rows pane is the one scrolled surface in our menu, so it gets the shipped scrollbar instead of
// the SDK style's neon green: a charcoal track and a muted crimson thumb that goes to Spider-Man red
// while it is dragged.
void PushMenuScrollbarStyle() {
  ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0.043f, 0.051f, 0.067f, 0.92f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(0.42f, 0.16f, 0.13f, 0.88f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ImVec4(0.58f, 0.21f, 0.16f, 0.95f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, ImVec4(0.749f, 0.125f, 0.0f, 1.0f));
}

void PopMenuScrollbarStyle() { ImGui::PopStyleColor(4); }

}  // namespace

std::unique_ptr<rex::ui::IDialog> TouchOverlay::Create(rex::ui::IUISystem& ui) {
  return std::unique_ptr<rex::ui::IDialog>(new TouchOverlay(ui));
}

TouchOverlay::~TouchOverlay() {
  // The authentic skin's textures are ImGui user textures: they must go while the context lives.
  wos::ui::ResetGlobal();
}

bool TouchOverlay::NeedsContinuousPaint() const {
  if (options_open_ || Settings().edit_mode.Get() ||
      wos::hooks::IsMainMenuOptionsOpen() || wos::hooks::IsInOptionsMenu()) {
    return true;
  }
#if defined(WOS_ENABLE_NATIVE_RENDERER)
  const auto pw = native_renderer::GetShaderPrewarmProgress();
  if (!pw.cache_warm &&
      (pw.active || (pw.finished && shader_prewarm_finished_ms_ != 0 &&
                     ControlState::NowMs() < shader_prewarm_finished_ms_ + 1600))) {
    return true;
  }
#endif
  return controls_.HasActiveAnimation();
}

void TouchOverlay::ApplyTouchSettings() {
  const std::string& text = Settings().layout.Get();
  if (!layout_initialized_ || text != applied_layout_) {
    layout_initialized_ = true;
    applied_layout_ = text;
    Layout layout = DefaultLayout();
    if (!text.empty()) {
      if (auto parsed = LayoutFromJson(text)) {
        layout = *parsed;
      } else {
        REXLOG_WARN("touch: the touch.layout setting is not a layout JSON object; using default");
      }
    }
    controls_.SetLayout(layout);
  }

  TouchSettings& settings = Settings();
  controls_.SetEnabled(settings.enabled.Get());
  controls_.SetStickDeadzone(static_cast<float>(settings.deadzone.Get()));
  controls_.SetCameraSensitivity(static_cast<float>(settings.camera_sensitivity.Get()));
  controls_.SetAutoSprint(settings.auto_sprint.Get());
  controls_.SetStickMode(ParseStickMode(settings.stick_mode.Get()));
  controls_.SetInvertCameraY(settings.invert_camera_y.Get());
  controls_.SetIdleDimming(settings.idle_dimming.Get());
  controls_.SetAutoHideSeconds(settings.auto_hide_seconds.Get());
  controls_.SetSwingBoostAssist(settings.swing_boost_assist.Get());
  controls_.SetHapticsEnabled(settings.haptics.Get());
  controls_.SetSnapGrid(settings.snap_grid.Get());
  controls_.SetSmartMorph(settings.smart_morph.Get());
  controls_.SetDeadzoneCompensate(settings.deadzone_compensate.Get());
  controls_.SetStickCurve(ParseStickCurve(settings.stick_curve.Get()));
  controls_.SetSwingCameraSensitivity(static_cast<float>(settings.swing_camera_sensitivity.Get()));
  controls_.SetDoubleTapRecenter(settings.double_tap_recenter.Get());
  controls_.SetQteAssistHighlight(settings.qte_assist_highlight.Get());
  controls_.SetQteChordButton(settings.qte_chord_button.Get());
  controls_.SetQteStickAssist(settings.qte_stick_assist.Get());
  controls_.SetSpecialWheelEnabled(settings.special_wheel.Get());
  controls_.SetIconTheme(ParseIconTheme(settings.icon_theme.Get()));

  const Layout current_layout = controls_.GetLayout();
  const bool physical_controller_connected = controls_.PhysicalControllerConnected();
  // Sync customizable in-game HUD widgets (O(1): only writes guest memory when changed!).
  // In physical controller mode, restore authentic native Xbox 360 HUD & minimap placement/scale;
  // disconnecting restores the mobile touch-friendly layout dynamically with zero restart.
  wos::hooks::HudWidgetsConfig hud_cfg;
  if (physical_controller_connected) {
    hud_cfg.minimap = {0.140f, 0.813f, 1.0f};
    hud_cfg.health = {0.795f, 0.870f, 1.0f};
    hud_cfg.boss_bar = {0.180f, 0.120f, 1.0f};
  } else {
    hud_cfg.minimap = {current_layout.hud_minimap.x, current_layout.hud_minimap.y,
                       current_layout.hud_minimap.scale};
    hud_cfg.health = {current_layout.hud_health.x, current_layout.hud_health.y,
                      current_layout.hud_health.scale};
    hud_cfg.boss_bar = {current_layout.hud_boss_bar.x, current_layout.hud_boss_bar.y,
                        current_layout.hud_boss_bar.scale};
  }
  wos::hooks::SyncGuestHudWidgets(hud_cfg);
  if (std::fabs(settings.opacity.Get() - static_cast<double>(current_layout.opacity)) > 1e-4 ||
      std::fabs(settings.scale.Get() - static_cast<double>(current_layout.scale)) > 1e-4 ||
      settings.labels.Get() != current_layout.labels ||
      settings.left_handed.Get() != current_layout.left_handed) {
    Layout layout = current_layout;
    layout.opacity = static_cast<float>(settings.opacity.Get());
    layout.scale = static_cast<float>(settings.scale.Get());
    layout.labels = settings.labels.Get();
    layout.left_handed = settings.left_handed.Get();
    controls_.SetLayout(layout);
  }
}

void TouchOverlay::SyncAspectSettings(bool movie_playing) {
  // Ignore embedded preview Bink clips (e.g. 448x336 Upgrades previews) while in Pause/Menus so
  // Hor+ aspect stays locked at native panel ratio instead of flipping 2.2230 <-> 1.7778.
  const wos::hooks::GuestSnapshot cur_snap = wos::hooks::CurrentGuestSnapshot();
  if (movie_playing &&
      (cur_snap.pause_widget_visible || cur_snap.map_or_upgrade_visible ||
       wos::hooks::CurrentGameUiMode() == wos::hooks::GameUiMode::kMenu)) {
    movie_playing = false;
  }
  const rex::ui::WindowSize win = ui_->GetWindowSize();
  const wos::hooks::AspectMode mode = wos::hooks::ParseAspectMode(Video().aspect_mode.Get());
  const bool fmv_fill = Video().fmv_fill.Get();
  const wos::hooks::PresentAspectPlan plan = wos::hooks::ComputePresentAspectPlan(
      mode, movie_playing, fmv_fill, static_cast<int32_t>(win.width_px),
      static_cast<int32_t>(win.height_px));

  if (
#if defined(WOS_ENABLE_NATIVE_RENDERER)
      !native_renderer::Enabled()
#else
      true
#endif
  ) {
    if (!aspect_initialized_ || plan.letterbox != last_letterbox_) {
      if (WriteSettingText("gpu.xenos.present_letterbox", plan.letterbox ? "true" : "false")) {
        last_letterbox_ = plan.letterbox;
      }
    }
    if (!aspect_initialized_ || plan.present_aspect != last_present_aspect_) {
      if (WriteSettingText("gpu.xenos.present_aspect", plan.present_aspect)) {
        last_present_aspect_ = plan.present_aspect;
      }
    }
  } else {
#if defined(WOS_ENABLE_NATIVE_RENDERER)
    const float panel_aspect = (win.width_px > 0 && win.height_px > 0)
                                   ? static_cast<float>(win.width_px) /
                                         static_cast<float>(win.height_px)
                                   : (16.0f / 9.0f);
    const bool stretch = !plan.letterbox || (movie_playing && fmv_fill);
    const float present_aspect = (plan.present_aspect == "16:9" && !stretch)
                                     ? (16.0f / 9.0f)
                                     : panel_aspect;
    native_renderer::SyncAspect(present_aspect, stretch, panel_aspect);
    native_renderer::SyncSettings();
#endif
  }
  aspect_initialized_ = true;

  const wos::hooks::GuestSnapshot snap = wos::hooks::CurrentGuestSnapshot();
  if (snap.memory_ready) {
    wos::hooks::SyncGuestAspectRatio(plan.guest_aspect);
  }
}

bool TouchOverlay::Draw(ImGuiIO& io) {
  // Promote Android InputManager physical gamepads and JNI loose controllers (e.g. MIUI/OEM
  // bridges invisible to SDL3) into the single physical-controller truth so touch controls hide
  // and ALL button prompts lock to Xbox.
  {
    const auto android_pad = wos::hid_bridge::LooseGamepad().AndroidPhysicalPad();
    SetAndroidGamepadConnected(android_pad.connected, android_pad.name, android_pad.vendor_id,
                               android_pad.product_id);
  }
  SetLooseGamepadConnected(wos::hid_bridge::LooseGamepad().HasRealInput());
  // Retry SDL3 gamepad enumeration periodically while no physical controller is tracked yet
  // (covers controllers opened by rexhid-sdl3 after StartPhysicalControllerMonitor() ran at boot).
  if (!controls_.PhysicalControllerConnected()) {
    static int64_t s_next_controller_sync_ms = 0;
    const int64_t now_sync_ms = ControlState::NowMs();
    if (now_sync_ms >= s_next_controller_sync_ms) {
      s_next_controller_sync_ms = now_sync_ms + 500;
      SyncPhysicalControllerMonitor();
    }
  }
  ApplyTouchSettings();

  wos::hooks::RefreshProcessGameState();
  const wos::hooks::GuestSnapshot snapshot = wos::hooks::CurrentGuestSnapshot();

#if defined(WOS_ENABLE_NATIVE_RENDERER)
  if (native_renderer::Enabled()) {
    const wos::hooks::GameUiMode cur_mode = wos::hooks::CurrentGameUiMode();
    native_renderer::SetGameplayActive(cur_mode == wos::hooks::GameUiMode::kGameplay);
    // Keep Xbox 360 glyphs on Start Screen & full Menus (Pause / Main Menu, where Touch mode
    // uses A/B/LB/RB pills). Keep Touch glyphs on Gameplay, Cutscenes, Loading tips, AND in-game
    // tutorial/hint dialogs (dialog_visible without Pause/Main Menu) to avoid evicting and
    // re-uploading both 256x256 prompt sheets whenever a hint modal opens or closes.
    const bool in_game_dialog =
        cur_mode == wos::hooks::GameUiMode::kMenu && snapshot.dialog_visible &&
        !snapshot.pause_widget_visible && !snapshot.main_menu_visible;
    const bool in_menu_ui =
        cur_mode == wos::hooks::GameUiMode::kStartScreen ||
        (cur_mode == wos::hooks::GameUiMode::kMenu && !in_game_dialog);
    native_renderer::SetTouchPrompts(controls_.WantsTouchPrompts(in_menu_ui));
  }
#endif
  const bool main_menu_options = wos::hooks::IsMainMenuOptionsOpen();
  const bool pause_options = wos::hooks::IsPauseOptionsOpen();
  const bool pause_visible = snapshot.pause_visible_byte != 0;
  // Start belongs to the game: opening the pause menu never hands the screen to us. Our menu opens
  // when the player picks our native PORT OPTIONS row in the Pause OPTIONS list, presses Y while
  // paused, or picks the main menu's OPTIONS row.
  const bool entry_pressed = PadOptionsEntryPressed();
  if (main_menu_options || (pause_visible && pause_options)) {
    options_open_ = true;
  } else if (pause_visible && pause_visible_prev_ && entry_pressed) {
    options_open_ = true;
  }
  // The guest drops its own flags for a frame while the front end rebuilds a page. Holding the menu
  // open across that gap is what stops the artwork behind it from flashing between the two.
  const int64_t now_ms_entry = ControlState::NowMs();
  if (pause_visible || main_menu_options) {
    options_last_seen_ms_ = now_ms_entry;
  } else if (options_open_ && now_ms_entry - options_last_seen_ms_ > 400) {
    options_open_ = false;
    wos::hooks::ClosePauseOptions();
  }
  // WoS-City-style native Pause Hub: opens automatically when the player pauses or taps Map,
  // unless they explicitly dismissed it ("Original pause menu" / "Resume game") for this session.
  if (pause_visible && !main_menu_options && !options_open_) {
    pause_hub_last_seen_ms_ = now_ms_entry;
    if (!pause_dismissed_ && !pause_hub_open_) {
      pause_hub_open_ = true;
    }
  } else if (!pause_visible && now_ms_entry - pause_hub_last_seen_ms_ > 400) {
    pause_hub_open_ = false;
    pause_dismissed_ = false;
  }
  if (options_open_ || main_menu_options) {
    pause_hub_open_ = false;
  }
  if (pause_hub_open_ && !pause_hub_was_open_) {
    pause_data_ = wos::hooks::SamplePauseMenuSnapshot();
    pause_data_last_poll_ms_ = now_ms_entry;
    pause_hub_tab_ = PauseHubTab::kMap;
    pause_nav_hi_pos_ = 0.0f;
    pause_list_hi_y_ = 0.0f;
    pause_map_sel_ = 0;
    pause_map_selected_marker_ = -1;
    pause_map_initialized_ = false;
    pause_skill_suit_ = pause_data_.is_black_suit ? 1 : 0;
    pause_skill_cat_ = 0;
    pause_skill_sel_idx_ = -1;
    pause_ally_sel_ = 0;
    pause_game_sel_ = 0;
    pause_game_confirm_ = 0;
    pause_game_confirm_deadline_ms_ = 0;
    active_section_ = MenuSection::kGraphics;
    section_changed_ = true;
    selected_row_ = 0;
    focus_ = MenuFocus::kPane;
    g_rows_swipe = {};
    g_sidebar_swipe = {};
    g_pending_save_deadline_ms = 0;
    wos::hooks::RequestPlayUiSfx("ui_SCREEN_SWITCH");
  }
  pause_hub_was_open_ = pause_hub_open_;
  last_pause_tab_ = pause_visible ? snapshot.pause_active_tab : -1;
  pause_visible_prev_ = pause_visible;
  const bool in_options = options_open_;
  const bool in_pause_hub = pause_hub_open_ && !in_options;
  wos::hooks::SetPauseHubInputBlocked(in_pause_hub || in_options);
  if (in_options && !was_in_options_) {
    focus_ = MenuFocus::kPane;
    selected_row_ = 0;
    section_changed_ = true;
    exit_confirm_ = 0;
    restart_needed_ = false;
    g_rows_swipe = {};
    g_sidebar_swipe = {};
    g_pending_save_deadline_ms = 0;
  }
  was_in_options_ = in_options;

  SyncAspectSettings(wos::hooks::IsMoviePlaying(snapshot));

  const bool physical_controller_connected = controls_.PhysicalControllerConnected();
  // Physical controller mode hides 100% of touch visuals, including the touch layout editor.
  const bool edit_mode = Settings().edit_mode.Get() && !physical_controller_connected;
  controls_.SetEditingLayout(edit_mode);

  const wos::hooks::GameUiMode observed_mode = wos::hooks::CurrentGameUiMode();
#if defined(WOS_ENABLE_NATIVE_RENDERER)
  if (native_renderer::Enabled()) {
    native_renderer::SetFrameGenUiState(static_cast<int>(observed_mode), in_options);
  }
#endif
  const bool bink_movie =
      observed_mode == wos::hooks::GameUiMode::kCutscene && wos::hooks::IsMoviePlaying(snapshot);
  const bool boot_curtain = observed_mode == wos::hooks::GameUiMode::kUnknown ||
                            observed_mode == wos::hooks::GameUiMode::kLoading ||
                            snapshot.game_ptr == 0;
  const bool hide_fps = boot_curtain || bink_movie;
  const bool auto_hide = Settings().auto_hide.Get();
  const bool in_menu_or_cs =
      observed_mode == wos::hooks::GameUiMode::kStartScreen ||
      observed_mode == wos::hooks::GameUiMode::kMenu ||
      observed_mode == wos::hooks::GameUiMode::kCutscene;
  const bool touch_enabled = Settings().enabled.Get();
  // Anti-lockout invariant: NEVER kill touch navigation on Start Screen, Menus, Cutscenes, or
  // Port Options even if gameplay touch controls were toggled OFF!
  const bool ui_touch_allowed =
      !physical_controller_connected && !boot_curtain &&
      (in_menu_or_cs || in_options || in_pause_hub);
  controls_.SetUiTouchAllowed(ui_touch_allowed);
  const bool hide_pad = physical_controller_connected ||
                        (!touch_enabled && !ui_touch_allowed) || in_options || in_pause_hub ||
                        edit_mode || boot_curtain;
  controls_.SetPortOptionsOpen(options_open_ || in_pause_hub);
  controls_.SetOverlayHidden(hide_pad);
  controls_.SetAutoHideInMenus(auto_hide);
  // kStartScreen, kMenu, and kCutscene always allow contextual touch pills when on touch (with
  // kCutscene revealing Skip/Pause on tap); ControlState::PillsActiveLocked hides them automatically
  // whenever a physical controller is driving input, while kLoading/boot_curtain stay 100% hidden.
  const bool show_pills = !hide_pad && in_menu_or_cs;
  controls_.SetUiPillsVisible(show_pills);

  const wos::hooks::GameUiMode effective_mode =
      edit_mode ? wos::hooks::GameUiMode::kGameplay : observed_mode;
  controls_.SetUiContext(effective_mode, snapshot);


  const rex::ui::WindowSize window = ui_->GetWindowSize();
  if (window.width_px > 0 && window.height_px > 0) {
    controls_.SetWindowSize(static_cast<float>(window.width_px),
                            static_cast<float>(window.height_px));
  }
  const DrawList list = controls_.Snapshot();
  if (list.width <= 0.0f || list.height <= 0.0f || io.DisplaySize.x <= 0.0f) {
    return true;
  }

  const float sx = io.DisplaySize.x / list.width;
  const float sy = io.DisplaySize.y / list.height;

  DrawList logical = list;
  logical.width = io.DisplaySize.x;
  logical.height = io.DisplaySize.y;
  for (DrawItem& item : logical.items) {
    item.x *= sx;
    item.y *= sy;
    item.radius *= std::min(sx, sy);
    item.knob_dx *= sx;
    item.knob_dy *= sy;
  }

  if ((touch_enabled || ui_touch_allowed) && !in_options && !in_pause_hub && !edit_mode) {
    if (!size_logged_) {
      size_logged_ = true;
      REXLOG_INFO("touch: controls laid out for a {}x{} window, drawn at {}x{} ({:.2f}x scale)",
                  static_cast<int>(list.width), static_cast<int>(list.height),
                  static_cast<int>(io.DisplaySize.x), static_cast<int>(io.DisplaySize.y), sx);
    }
    if (touch_enabled && !logical.items.empty()) {
      DrawControls(io, logical);
    }
    if (!logical.ui_pills.empty()) {
      DrawContextUi(io, logical);
    }
  }

  // Gameplay touch-OFF recovery pill: if the user disabled touch controls mid-session and no
  // physical controller is driving input, tapping anywhere reveals a sleek top-right recovery pill
  // for 4.5s so they can ALWAYS turn touch controls back ON in one tap.
  if (!touch_enabled && observed_mode == wos::hooks::GameUiMode::kGameplay && !in_options &&
      !in_pause_hub && !edit_mode && !boot_curtain && !physical_controller_connected &&
      controls_.Modality() != InputModality::kController) {
    const int64_t now_ms = ControlState::NowMs();
    if (io.MouseClicked[0]) {
      recovery_pill_until_ms_ = now_ms + 4500;
    }
    if (now_ms < recovery_pill_until_ms_) {
      const float pill_w = 240.0f;
      ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - pill_w - 16.0f, 16.0f), ImGuiCond_Always);
      ImGui::SetNextWindowSize(ImVec2(pill_w, 0.0f), ImGuiCond_Always);
      ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.06f, 0.07f, 0.11f, 0.88f));
      ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.84f, 0.16f, 0.22f, 0.90f));
      ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.5f);
      ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);
      if (ImGui::Begin("##touch-recovery", nullptr, kPanelWindow | ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.84f, 0.16f, 0.22f, 0.92f));
        if (ImGui::Button("TOUCH OFF - TAP TO ENABLE", ImVec2(pill_w - 18.0f, 34.0f))) {
          (void)Settings().enabled.Set(true);
          SaveAllSettingsToConfig();
          recovery_pill_until_ms_ = 0;
        }
        ImGui::PopStyleColor();
      }
      ImGui::End();
      ImGui::PopStyleVar(2);
      ImGui::PopStyleColor(2);
    }
  } else {
    recovery_pill_until_ms_ = 0;
  }

  if (edit_mode) {
    if (!editor_was_open_) {
      editor_was_open_ = true;
      editor_backup_ = controls_.GetLayout();
      editor_preview_ctx_ = GameplayContext::kDefault;
      controls_.SetPreviewContext(editor_preview_ctx_);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
      controls_.SetLayout(editor_backup_);
      controls_.SetPreviewContext(std::nullopt);
      (void)Settings().edit_mode.Set(false);
      return true;
    }
    ReleaseGuestNav();
    DrawEditor(io, logical, observed_mode != wos::hooks::GameUiMode::kGameplay);
    DrawEditorBar(io);
    return true;  // Never draw FPS badge over the Customize Layout editor toolbar!
  } else if (in_options) {
    editor_was_open_ = false;
    controls_.SetPreviewContext(std::nullopt);
    // Our menu owns the pad and the whole screen while it is up: no guest nav, no touch drops.
    controls_.SetOptionsNavActive(true, true);
    DrawOptionsHub(io, true);
    DrawShaderPrewarmHud(io);
    return true;
  } else if (in_pause_hub) {
    editor_was_open_ = false;
    controls_.SetPreviewContext(std::nullopt);
    controls_.SetOptionsNavActive(true, true);
    DrawPauseHub(io, snapshot);
    DrawShaderPrewarmHud(io);
    return true;
  } else if (logical.ui_mode == wos::hooks::GameUiMode::kGameplay && Settings().enabled.Get()) {
    editor_was_open_ = false;
    controls_.SetPreviewContext(std::nullopt);
    ReleaseGuestNav();
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
      controls_.TriggerBackAction();
    }
    if (!hide_fps) {
      DrawFpsHud(io);
    }
    DrawShaderPrewarmHud(io);
    return true;
  } else {
    editor_was_open_ = false;
    controls_.SetPreviewContext(std::nullopt);
  }
  ReleaseGuestNav();
  if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) &&
      (observed_mode == wos::hooks::GameUiMode::kGameplay ||
       observed_mode == wos::hooks::GameUiMode::kMenu)) {
    controls_.TriggerBackAction();
  }
  controls_.SetUiBlockerRect(0.0f, 0.0f, 0.0f, 0.0f);
  // Never over the boot curtain, a loading screen or a Bink movie: the meter is gameplay telemetry,
  // not part of the game, and it was the only thing visible on the black frame at 01:06.
  if (!hide_fps) {
    DrawFpsHud(io);
  }
  DrawShaderPrewarmHud(io);
  return true;
}

void TouchOverlay::DrawShaderPrewarmHud(const ImGuiIO& io) {
#if defined(WOS_ENABLE_NATIVE_RENDERER)
  const auto pw = native_renderer::GetShaderPrewarmProgress();
  // Warm launches already have a populated VkPipelineCache on disk for this GPU/driver, so keep
  // lightweight in-memory module loading silent instead of nagging the user every time.
  if (pw.total == 0 || pw.cache_warm) {
    return;
  }
  const int64_t now_ms = ControlState::NowMs();
  const bool complete = pw.finished && pw.done >= pw.total;
  float alpha = 1.0f;
  if (complete) {
    if (shader_prewarm_finished_ms_ == 0) {
      shader_prewarm_finished_ms_ = now_ms;
    }
    const int64_t elapsed = now_ms - shader_prewarm_finished_ms_;
    if (elapsed >= 1600) {
      return;
    }
    if (elapsed > 1000) {
      alpha = std::clamp(1.0f - static_cast<float>(elapsed - 1000) / 600.0f, 0.0f, 1.0f);
    }
  } else {
    shader_prewarm_finished_ms_ = 0;
    if (!pw.active) {
      return;
    }
  }

  const float frac = std::clamp(static_cast<float>(pw.done) /
                                    static_cast<float>(std::max<uint32_t>(1u, pw.total)),
                                0.0f, 1.0f);
  const int pct = static_cast<int>(std::lround(frac * 100.0f));
  const float base = std::max(11.0f, ImGui::GetFontSize());
  const float title_sz = std::max(11.0f, base * 0.80f);
  const float warn_sz = std::max(10.0f, base * 0.68f);
  const float pad_x = base * 0.85f;
  const float pad_y = base * 0.42f;
  const float bar_h = std::max(4.0f, base * 0.28f);
  const float panel_w = std::clamp(io.DisplaySize.x * 0.56f, 280.0f, 520.0f);
  const float gap = base * 0.24f;
  const float panel_h = pad_y * 2.0f + title_sz + gap + bar_h + gap + warn_sz;
  const float x0 = (io.DisplaySize.x - panel_w) * 0.5f;
  const float y0 = std::max(8.0f, io.DisplaySize.y * 0.014f);
  const float x1 = x0 + panel_w;
  const float y1 = y0 + panel_h;

  ImDrawList& dl = *ImGui::GetForegroundDrawList();
  ImFont* font = ImGui::GetFont();
  const ImU32 bg = WithAlpha(IM_COL32(10, 12, 18, 232), alpha);
  const ImU32 border = WithAlpha(IM_COL32(170, 184, 206, 130), alpha);
  const ImU32 accent = WithAlpha(complete ? IM_COL32(72, 224, 130, 255) : kMenuRed, alpha);
  const ImU32 text_col = WithAlpha(kMenuText, alpha);
  const ImU32 warn_col =
      WithAlpha(complete ? IM_COL32(150, 235, 180, 255) : IM_COL32(250, 198, 78, 255), alpha);

  dl.AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), bg, 0.0f);
  dl.AddRect(ImVec2(x0, y0), ImVec2(x1, y1), border, 0.0f, 0, 1.0f);
  dl.AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + 3.5f, y1), accent);

  const float inner_x0 = x0 + pad_x;
  const float inner_x1 = x1 - pad_x;
  const float row0_y = y0 + pad_y;
  const char* left_label = complete ? "SHADERS READY" : "COMPILING SHADERS";
  char right_buf[96];
  if (pw.pipelines_total > 0) {
    std::snprintf(right_buf, sizeof(right_buf), "%u / %u (%d%%)  |  PSO %u/%u", pw.done, pw.total,
                  pct, pw.pipelines_done, pw.pipelines_total);
  } else {
    std::snprintf(right_buf, sizeof(right_buf), "%u / %u (%d%%)", pw.done, pw.total, pct);
  }
  dl.AddText(font, title_sz, ImVec2(inner_x0, row0_y), text_col, left_label);
  const ImVec2 rsz = font->CalcTextSizeA(title_sz, FLT_MAX, 0.0f, right_buf);
  dl.AddText(font, title_sz, ImVec2(inner_x1 - rsz.x, row0_y), accent, right_buf);

  const float bar_y0 = row0_y + title_sz + gap;
  const float bar_y1 = bar_y0 + bar_h;
  dl.AddRectFilled(ImVec2(inner_x0, bar_y0), ImVec2(inner_x1, bar_y1),
                   WithAlpha(IM_COL32(36, 40, 50, 255), alpha), 0.0f);
  const float fill_x1 = inner_x0 + (inner_x1 - inner_x0) * frac;
  if (fill_x1 > inner_x0 + 1.0f) {
    dl.AddRectFilled(ImVec2(inner_x0, bar_y0), ImVec2(fill_x1, bar_y1), accent, 0.0f);
  }

  const float warn_y = bar_y1 + gap;
  const char* warn_text = complete ? "All precompiled shaders ready. Enjoy the game!"
                                   : "First-time shader setup - do not enter the 3D world yet.";
  dl.AddText(font, warn_sz, ImVec2(inner_x0, warn_y), warn_col, warn_text);
#else
  (void)io;
#endif
}

void TouchOverlay::DrawFpsHud(const ImGuiIO& io) {
  const std::string style = Video().fps_style.Get();
  if (!Video().fps_overlay.Get() || style == "off") {
    return;
  }
  const rex::gpu::FrameStats stats = QueryActiveFrameStats();
  const double real_fps = stats.fps > 0.1 ? stats.fps : static_cast<double>(io.Framerate);
  const double real_ft_ms = stats.frame_time_ms > 0.0 ? stats.frame_time_ms
                                                      : (real_fps > 0.1 ? 1000.0 / real_fps : 0.0);
  const bool fg_active =
#if defined(WOS_ENABLE_NATIVE_RENDERER)
      wos::native_renderer::FrameGenGenerating();
#else
      false;
#endif
  const double display_fps = fg_active ? (real_fps * 2.0) : real_fps;
  const double display_ft_ms = fg_active ? (real_ft_ms * 0.5) : real_ft_ms;

  ImDrawList& dl = *ImGui::GetForegroundDrawList();
  ImFont* font = ImGui::GetFont();
  const Layout cur_layout = controls_.GetLayout();
  const float fps_scale = std::clamp(cur_layout.hud_fps.scale, 0.60f, 1.50f);
  const float font_sz = std::max(12.0f, ImGui::GetFontSize() * 0.94f * fps_scale);
  char buf[64];
  if (fg_active) {
    if (style == "fps") {
      std::snprintf(buf, sizeof(buf), "%.0f FPS (%.0fx2)", display_fps, real_fps);
    } else {
      std::snprintf(buf, sizeof(buf), "%.0f FPS (%.0fx2) | %.1f ms", display_fps, real_fps,
                    display_ft_ms);
    }
  } else if (style == "fps") {
    std::snprintf(buf, sizeof(buf), "%.0f FPS", display_fps);
  } else {
    std::snprintf(buf, sizeof(buf), "%.0f FPS | %.1f ms", display_fps, display_ft_ms);
  }
  const ImVec2 tsz = font->CalcTextSizeA(font_sz, FLT_MAX, 0.0f, buf);
  const float pad_x = 11.0f * fps_scale;
  const float pad_y = 4.5f * fps_scale;
  const float box_w = tsz.x + pad_x * 2.0f;
  const float box_h = tsz.y + pad_y * 2.0f;
  // Positioned by customizable hud_fps (default clears Main Menu < Back, Cutscene Skip/Pause,
  // Tutorial Banner, Boss Bar, and right-hand Suit/Sense buttons).
  const float cx = std::clamp(cur_layout.hud_fps.x, 0.05f, 0.95f) * io.DisplaySize.x;
  const float cy = std::clamp(cur_layout.hud_fps.y, 0.05f, 0.95f) * io.DisplaySize.y;
  const float x0 = std::clamp(cx - box_w * 0.5f, 4.0f, std::max(4.0f, io.DisplaySize.x - box_w - 4.0f));
  const float y0 = std::clamp(cy - box_h * 0.5f, 4.0f, std::max(4.0f, io.DisplaySize.y - box_h - 4.0f));
  const float x1 = x0 + box_w;
  const float y1 = y0 + box_h;

  const ImU32 accent =
      display_fps >= 45.0 ? IM_COL32(72, 224, 130, 255)
                          : (display_fps >= 25.0 ? IM_COL32(250, 195, 65, 255)
                                                 : IM_COL32(235, 75, 85, 255));
  dl.AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(9, 11, 16, 220), 0.0f);
  dl.AddRect(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(150, 168, 194, 150), 0.0f, 0, 1.0f);
  dl.AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + 3.0f * fps_scale, y1), accent);
  dl.AddText(font, font_sz, ImVec2(x0 + pad_x, y0 + pad_y), accent, buf);
}

namespace {
void BlitWosSprite(ImDrawList& dl, const Atlas& atlas, std::string_view name,
                   ImVec2 center, float half_size, ImU32 tint) {
  const sprites::Sprite* s = atlas.FindWos(name);
  if (!s || wos_sprites::kAtlasWidth == 0 || wos_sprites::kAtlasHeight == 0) {
    return;
  }
  const float inv_w = 1.0f / static_cast<float>(wos_sprites::kAtlasWidth);
  const float inv_h = 1.0f / static_cast<float>(wos_sprites::kAtlasHeight);
  const ImVec2 uv0(static_cast<float>(s->x) * inv_w, static_cast<float>(s->y) * inv_h);
  const ImVec2 uv1(static_cast<float>(s->x + s->w) * inv_w,
                   static_cast<float>(s->y + s->h) * inv_h);
  dl.AddImage(atlas.texture(), ImVec2(center.x - half_size, center.y - half_size),
              ImVec2(center.x + half_size, center.y + half_size), uv0, uv1, tint);
}

std::string_view MapManifestSlotName(std::string_view logical) noexcept {
  if (logical == "icon_suit_red" || logical == "icon_suit_black") return "icon_suit_switch";
  if (logical == "icon_throw") return "icon_car_throw";
  if (logical == "icon_map") return "icon_map_upgrades";
  return logical;
}

// Draws a full-color custom dual-suit artist button (BLUE/ = Classic, RED'S/ = Symbiote) with
// instant _pressed swap and ZERO tint wash. Returns true if a baked full-color plate PNG was
// rendered (caller must NOT draw plate_default behind it!). Returns false if a legacy white
// silhouette sprite was drawn instead.
bool BlitDualSuitIcon(ImDrawList& dl, const Atlas& atlas, std::string_view logical_name,
                      bool symbiote, bool pressed, ImVec2 center, float half_size, float alpha,
                      ImU32 legacy_tint) {
  const std::string_view slot = MapManifestSlotName(logical_name);
  char key[96]{};
  auto try_blit = [&](std::string_view base, bool sym, bool pr) -> bool {
    const int n = std::snprintf(key, sizeof(key), "%.*s__%s%s",
                                static_cast<int>(base.size()), base.data(),
                                sym ? "symbiote" : "classic", pr ? "_pressed" : "");
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(key)) {
      return false;
    }
    const std::string_view sv(key, static_cast<size_t>(n));
    if (atlas.FindWos(sv) != nullptr) {
      // Full-color: white tint only (NO tint wash, alpha controls opacity/dimming).
      BlitWosSprite(dl, atlas, sv, center, half_size,
                    WithAlpha(IM_COL32(255, 255, 255, 255), alpha));
      return true;
    }
    return false;
  };
  if (pressed && try_blit(slot, symbiote, true)) return true;
  if (try_blit(slot, symbiote, false)) return true;
  // Cross-suit fallback for suit-exclusive icons (e.g. icon_car_throw -> Symbiote/fallback icon_grab)
  if (slot == "icon_car_throw") {
    if (pressed && try_blit("icon_grab", symbiote, true)) return true;
    if (try_blit("icon_grab", symbiote, false)) return true;
  }
  if (pressed && try_blit(slot, !symbiote, true)) return true;
  if (try_blit(slot, !symbiote, false)) return true;
  // Legacy white silhouette fallback (for missing artist icons like pause/camera/call/dismiss).
  BlitWosSprite(dl, atlas, logical_name, center, half_size * 0.62f, legacy_tint);
  return false;
}

void DrawQteRotateArcHint(ImDrawList& dl, ImVec2 center, float radius, int32_t anim_id,
                          float alpha, float time_s) {
  if (!IsStickRotateAnim(anim_id)) {
    return;
  }
  constexpr float kPi = 3.14159265f;
  const bool cw = IsStickRotateCw(anim_id);
  const float dir = cw ? 1.0f : -1.0f;
  const float sweep = 1.45f * kPi;
  const float start = std::fmod(time_s * 3.2f * dir, 2.0f * kPi);
  const ImU32 gold = WithAlpha(IM_COL32(255, 200, 61, 255), alpha * 0.95f);
  dl.PathClear();
  dl.PathArcTo(center, radius, start, start + sweep * dir, 36);
  dl.PathStroke(gold, 0, 4.0f);
  // Crisp arrowhead at leading edge
  const float tip_a = start + sweep * dir;
  const ImVec2 tip(center.x + std::cos(tip_a) * radius, center.y + std::sin(tip_a) * radius);
  const float tx = -std::sin(tip_a) * dir;
  const float ty = std::cos(tip_a) * dir;
  const float nx = std::cos(tip_a);
  const float ny = std::sin(tip_a);
  const float ah = std::max(10.0f, radius * 0.16f);
  dl.AddTriangleFilled(tip,
                       ImVec2(tip.x - tx * ah + nx * ah * 0.65f, tip.y - ty * ah + ny * ah * 0.65f),
                       ImVec2(tip.x - tx * ah - nx * ah * 0.65f, tip.y - ty * ah - ny * ah * 0.65f),
                       gold);
}

void DrawTierNotches(ImDrawList& dl, ImVec2 center, float radius, uint8_t tiers, ImU32 col) {
  if (tiers == 0) {
    return;
  }
  constexpr float kPi = 3.14159265f;
  for (uint8_t i = 0; i < tiers; ++i) {
    const float a = -kPi * 0.5f + (static_cast<float>(i) + 1.0f) * (2.0f * kPi / static_cast<float>(tiers));
    const ImVec2 p0(center.x + std::cos(a) * (radius - 3.5f),
                    center.y + std::sin(a) * (radius - 3.5f));
    const ImVec2 p1(center.x + std::cos(a) * (radius + 3.5f),
                    center.y + std::sin(a) * (radius + 3.5f));
    dl.AddLine(p0, p1, col, 2.2f);
  }
}

std::string_view QteLabelForButtonId(int32_t bid) {
  switch (bid) {
    case wos::hooks::guest_addrs::kGameBtnRT: return "WEB-ZIP";
    case wos::hooks::guest_addrs::kGameBtnLT: return "LOCK";
    case wos::hooks::guest_addrs::kGameBtnA: return "JUMP";
    case wos::hooks::guest_addrs::kGameBtnB: return "WEB SHOT";
    case wos::hooks::guest_addrs::kGameBtnY: return "STRIKE";
    case wos::hooks::guest_addrs::kGameBtnX: return "MASH";
    case wos::hooks::guest_addrs::kGameBtnLB: return "SPRINT";
    case wos::hooks::guest_addrs::kGameBtnRB: return "CLIMB";
    case wos::hooks::guest_addrs::kGameBtnDPad:
    case wos::hooks::guest_addrs::kGameBtnDPadAlias:
      return "D-PAD";
    case wos::hooks::guest_addrs::kGameBtnLS: return "MOVE";
    case wos::hooks::guest_addrs::kGameBtnRS: return "LOOK";
    default: return "TAP";
  }
}

std::string_view QteIconForButtonId(int32_t bid) {
  switch (bid) {
    case wos::hooks::guest_addrs::kGameBtnA: return "icon_jump";
    case wos::hooks::guest_addrs::kGameBtnY: return "icon_strike";
    case wos::hooks::guest_addrs::kGameBtnX: return "icon_attack";
    case wos::hooks::guest_addrs::kGameBtnB: return "icon_shot";
    case wos::hooks::guest_addrs::kGameBtnLB: return "icon_sprint";
    case wos::hooks::guest_addrs::kGameBtnRB: return "icon_shield";
    case wos::hooks::guest_addrs::kGameBtnLT: return "icon_sense";
    case wos::hooks::guest_addrs::kGameBtnRT: return "icon_zip";
    case wos::hooks::guest_addrs::kGameBtnDPad:
    case wos::hooks::guest_addrs::kGameBtnDPadAlias:
      return "icon_dpad_arrow";
    case wos::hooks::guest_addrs::kGameBtnLS: return "stick_thumb";
    case wos::hooks::guest_addrs::kGameBtnRS: return "icon_camera";
    default: return "icon_repeat";
  }
}

void DrawArcProgress(ImDrawList& dl, ImVec2 center, float radius, float frac, ImU32 col,
                     float thickness) {
  if (frac <= 0.005f) {
    return;
  }
  constexpr float kPi = 3.14159265f;
  const float a0 = -kPi * 0.5f;
  const float a1 = a0 + std::clamp(frac, 0.0f, 1.0f) * 2.0f * kPi;
  dl.PathClear();
  dl.PathArcTo(center, radius, a0, a1, 32);
  dl.PathStroke(col, 0, thickness);
}
}  // namespace

void TouchOverlay::DrawSpecialWheel(ImDrawList& dl, const DrawList& list, float alpha) {
  const Control* sp = nullptr;
  for (const DrawItem& item : list.items) {
    if (item.control && item.control->id == "special") {
      sp = item.control;
      break;
    }
  }
  const float cx = (sp ? sp->x : 0.625f) * list.width;
  const float cy = (sp ? sp->y : 0.410f) * list.height;
  const float min_dim = std::min(list.width, list.height);
  const float r = min_dim * 0.155f;
  const ImU32 accent = list.use_symbiote_icons ? IM_COL32(216, 220, 255, 255)
                                               : IM_COL32(255, 57, 74, 255);
  const char* icons[3] = {"icon_attack", "icon_strike",
                          list.use_symbiote_icons ? "icon_grab" : "icon_shot"};
  const char* names[3] = {
      list.use_symbiote_icons ? "POUND" : "RISING",
      list.use_symbiote_icons ? "BEATDOWN" : "FURY",
      list.use_symbiote_icons ? "GRASP" : "BLIZZARD",
  };
  const ImVec2 offsets[3] = {ImVec2(-1.02f * r, -0.10f * r), ImVec2(-0.76f * r, 0.72f * r),
                             ImVec2(0.02f * r, 0.98f * r)};
  for (int i = 0; i < 3; ++i) {
    if (!list.special_slots_unlocked[i]) {
      continue;  // Never display locked Special Attack slots (Doc 02 §2).
    }
    const ImVec2 pos(cx + offsets[i].x, cy + offsets[i].y);
    const float br = min_dim * 0.052f;
    const bool hover = (list.special_hover_sector == i);
    const bool baked = BlitDualSuitIcon(dl, wos_atlas_, icons[i], list.use_symbiote_icons, hover,
                                        pos, br, hover ? 1.0f : alpha,
                                        WithAlpha(IM_COL32(255, 255, 255, 255), alpha));
    if (!baked) {
      BlitWosSprite(dl, wos_atlas_, hover ? "plate_primary" : "plate_default", pos, br,
                    WithAlpha(IM_COL32(255, 255, 255, 255), alpha));
      BlitWosSprite(dl, wos_atlas_, icons[i], pos, br * 0.60f,
                    hover ? WithAlpha(accent, alpha) : WithAlpha(IM_COL32(255, 255, 255, 255), alpha));
    }
    if (hover) {
      dl.AddCircle(pos, br * 1.06f, WithAlpha(accent, 1.0f), 36, 2.8f);
      const float fsz = std::max(10.5f, min_dim * 0.019f);
      MenuText(dl, ImVec2(pos.x, pos.y + br * 1.12f), names[i], fsz,
               IM_COL32(255, 244, 210, 255), wos::ui::TextAlign::kCenter);
    }
  }
}

void TouchOverlay::DrawQtePrompt(ImDrawList& dl, const DrawList& list, float alpha) {
  const float min_dim = std::min(list.width, list.height);
  const float time_s = static_cast<float>(ControlState::NowMs()) * 0.001f;
  const float pulse = 0.5f + 0.5f * std::sin(time_s * 11.0f);
  const ImU32 crimson = IM_COL32(255, 46, 46, 255);
  const ImU32 warm_gold = IM_COL32(255, 200, 61, 255);

  // Cutscene Dual-Button QTE pair + glowing tappable Chord Bridge (Doc 06 §4)!
  if (list.qte_is_dual_chord && list.qte_prompt_count >= 2 && list.qte_bridge_nr > 0.0f) {
    const ImVec2 p0(list.qte_p0_nx * list.width, list.qte_p0_ny * list.height);
    const ImVec2 p1(list.qte_p1_nx * list.width, list.qte_p1_ny * list.height);
    const ImVec2 bc(list.qte_bridge_nx * list.width, list.qte_bridge_ny * list.height);
    const float br = list.qte_bridge_nr * min_dim;
    const float btn_r = min_dim * 0.088f * (1.0f + 0.07f * pulse);
    if (list.qte_chord_button_enabled) {
      dl.AddLine(p0, p1, WithAlpha(warm_gold, alpha * (0.45f + 0.35f * pulse)), 9.0f);
      dl.AddLine(p0, p1, WithAlpha(IM_COL32(255, 255, 240, 255), alpha * 0.85f), 2.8f);
      dl.AddCircleFilled(bc, br * 0.92f, WithAlpha(IM_COL32(22, 16, 20, 225), alpha), 32);
      dl.AddCircle(bc, br * (0.96f + 0.05f * pulse), WithAlpha(warm_gold, alpha), 32, 3.2f);
      MenuText(dl, ImVec2(bc.x, bc.y - MenuLineHeight(min_dim * 0.022f) * 0.5f), "BOTH",
               std::max(12.0f, min_dim * 0.022f), IM_COL32(255, 246, 210, 255),
               wos::ui::TextAlign::kCenter);
    }
    for (int i = 0; i < 2; ++i) {
      const ImVec2 cp = (i == 0) ? p0 : p1;
      const auto& qp = list.qte_prompts[i];
      dl.AddCircleFilled(cp, btn_r * 1.18f, WithAlpha(crimson, alpha * (0.14f + 0.10f * pulse)), 40);
      dl.AddCircle(cp, btn_r * (1.08f + 0.07f * pulse), WithAlpha(warm_gold, alpha), 40, 3.4f);
      const bool baked = BlitDualSuitIcon(dl, wos_atlas_, QteIconForButtonId(qp.btn_id),
                                          list.use_symbiote_icons, false, cp, btn_r, alpha,
                                          WithAlpha(IM_COL32(255, 255, 255, 255), alpha));
      if (!baked) {
        BlitWosSprite(dl, wos_atlas_, "plate_qte", cp, btn_r, WithAlpha(IM_COL32(255, 255, 255, 255), alpha));
        BlitWosSprite(dl, wos_atlas_, QteIconForButtonId(qp.btn_id), cp, btn_r * 0.62f,
                      WithAlpha(IM_COL32(255, 255, 255, 255), alpha));
      }
      if (qp.x_rejected) {
        BlitDualSuitIcon(dl, wos_atlas_, "icon_reject_x", list.use_symbiote_icons, false, cp,
                         btn_r * 0.90f, 0.95f, WithAlpha(crimson, 0.95f));
      }
    }
    return;
  }

  const ImVec2 center(list.width * 0.82f, list.height * 0.65f);
  const float base_r = min_dim * 0.125f;
  const float r = base_r * (1.00f + 0.08f * pulse);
  dl.AddCircleFilled(center, r * 1.18f, WithAlpha(crimson, alpha * (0.14f + 0.10f * pulse)), 48);
  dl.AddCircle(center, r * (1.14f + 0.10f * pulse),
               WithAlpha(crimson, alpha * (0.35f + 0.30f * pulse)), 48, 4.2f);
  dl.AddCircle(center, r * (1.04f + 0.05f * pulse),
               WithAlpha(warm_gold, alpha * (0.72f + 0.28f * pulse)), 48, 2.8f);
  const bool baked = BlitDualSuitIcon(dl, wos_atlas_, QteIconForButtonId(list.qte_button_id),
                                      list.use_symbiote_icons, false, center, r, alpha,
                                      WithAlpha(IM_COL32(255, 255, 255, 255), alpha));
  if (!baked) {
    BlitWosSprite(dl, wos_atlas_, "plate_qte", center, r, WithAlpha(IM_COL32(255, 255, 255, 255), alpha));
    dl.AddCircleFilled(center, r * 0.92f, WithAlpha(crimson, alpha * (0.16f + 0.10f * pulse)), 40);
    BlitWosSprite(dl, wos_atlas_, QteIconForButtonId(list.qte_button_id), center, r * 0.62f,
                  WithAlpha(IM_COL32(255, 255, 255, 255), alpha));
  }
  if (list.qte_x_rejected) {
    BlitDualSuitIcon(dl, wos_atlas_, "icon_reject_x", list.use_symbiote_icons, false, center,
                     r * 0.92f, 0.95f, WithAlpha(crimson, 0.95f));
  }
  const std::string_view label =
      !list.qte_label.empty() ? list.qte_label : QteLabelForButtonId(list.qte_button_id);
  const float fsz = std::max(13.0f, min_dim * 0.026f);
  const std::string label_str(label);
  const float tw = MenuTextWidth(label_str.c_str(), fsz);
  const float th = MenuLineHeight(fsz);
  const ImVec2 badge_c(center.x, center.y + r * 1.24f);
  const float pad_x = 10.0f;
  const float pad_y = 3.0f;
  dl.AddRectFilled(ImVec2(badge_c.x - tw * 0.5f - pad_x, badge_c.y - th * 0.5f - pad_y),
                   ImVec2(badge_c.x + tw * 0.5f + pad_x, badge_c.y + th * 0.5f + pad_y),
                   WithAlpha(IM_COL32(18, 12, 16, 225), alpha), 6.0f);
  dl.AddRect(ImVec2(badge_c.x - tw * 0.5f - pad_x, badge_c.y - th * 0.5f - pad_y),
             ImVec2(badge_c.x + tw * 0.5f + pad_x, badge_c.y + th * 0.5f + pad_y),
             WithAlpha(warm_gold, alpha * 0.85f), 6.0f, 0, 1.4f);
  MenuText(dl, ImVec2(badge_c.x, badge_c.y - th * 0.5f), label_str.c_str(), fsz,
           WithAlpha(IM_COL32(255, 246, 220, 255), alpha), wos::ui::TextAlign::kCenter);
}

void TouchOverlay::DrawStoryChoice(ImDrawList& dl, const DrawList& list, float alpha) {
  const float min_dim = std::min(list.width, list.height);
  const float r = min_dim * 0.105f;
  const ImVec2 left(list.width * 0.325f, list.height * 0.68f);
  const ImVec2 right(list.width * 0.675f, list.height * 0.68f);
  const ImU32 red_accent = IM_COL32(255, 57, 74, 255);
  const ImU32 black_accent = IM_COL32(216, 220, 255, 255);
  const float ring_w = std::clamp(r * 0.045f, 2.2f, 3.5f);
  dl.AddCircle(left, r * 1.06f, WithAlpha(red_accent, alpha), 40, ring_w);
  BlitDualSuitIcon(dl, wos_atlas_, "icon_choice_red", false, false, left, r, alpha,
                   WithAlpha(red_accent, alpha));
  dl.AddCircle(right, r * 1.06f, WithAlpha(black_accent, alpha), 40, ring_w);
  BlitDualSuitIcon(dl, wos_atlas_, "icon_choice_black", true, false, right, r, alpha,
                   WithAlpha(black_accent, alpha));
}

void TouchOverlay::DrawAlliesDrawer(ImDrawList& dl, const DrawList& list, float alpha) {
  const float min_dim = std::min(list.width, list.height);
  const float br = min_dim * 0.044f;
  const float y = list.height * 0.44f;
  const char* icons[4] = {"icon_previous", "icon_call", "icon_dismiss", "icon_next"};
  for (int i = 0; i < 4; ++i) {
    const ImVec2 p(list.width * (0.065f + 0.068f * static_cast<float>(i)), y);
    BlitWosSprite(dl, wos_atlas_, "plate_default", p, br,
                  WithAlpha(IM_COL32(255, 255, 255, 255), alpha));
    BlitWosSprite(dl, wos_atlas_, icons[i], p, br * 0.58f,
                  WithAlpha(IM_COL32(255, 255, 255, 255), alpha));
  }
}

void TouchOverlay::DrawControls(ImGuiIO& io, const DrawList& list, bool behind_windows) {
  (void)io;
  const float hide_alpha = std::clamp(list.auto_hide_alpha, 0.0f, 1.0f);
  if (hide_alpha <= 0.001f && !list.qte_active && !list.story_choice_active) {
    return;  // Fully auto-hidden after idle timeout (wakes instantly on any touch or QTE).
  }
  ImDrawList& dl = behind_windows ? *ImGui::GetBackgroundDrawList()
                                  : *ImGui::GetForegroundDrawList();
  const float base_alpha = std::clamp(list.opacity * list.idle_dim, 0.20f, 1.0f) * hide_alpha;
  // Keep stroke thickness in crisp logical pixels (never multiply by DisplayFramebufferScale —
  // doing so turned a 2px active rim into a giant 40px opaque red donut on 3x Android panels).
  constexpr float kThinRim = 2.2f;
  const bool have_wos = wos_atlas_.EnsureWos();
  const bool auto_sprint = Settings().auto_sprint.Get();
  const ImU32 accent = list.is_black_suit ? IM_COL32(216, 220, 255, 255)
                                          : IM_COL32(255, 57, 74, 255);
  const ImU32 white = IM_COL32(255, 255, 255, 255);
  const ImU32 pressed_col = IM_COL32(255, 232, 234, 255);
  const ImU32 warm_gold = IM_COL32(255, 224, 150, 255);
  const float qte_pulse =
      list.qte_active
          ? (0.5f + 0.5f * std::sin(static_cast<float>(ControlState::NowMs()) * 0.011f))
          : 0.0f;

  // Render illuminated QTE target LAST so its glow halo and action badge never sit behind neighbors.
  for (int pass = 0; pass < 2; ++pass) {
    for (const DrawItem& item : list.items) {
      if ((pass == 1) != item.is_qte_target) {
        continue;
      }
      const Control& c = *item.control;
      if (c.IsStick() && !item.stick_visible) {
        continue;
      }
      const float alpha = item.is_qte_target
                              ? 1.0f
                              : std::clamp(base_alpha * item.opacity, 0.20f, 1.0f);
      const ImVec2 center(item.x, item.y);
      const float flash = item.pressed ? 1.0f : std::clamp(item.press_flash, 0.0f, 1.0f);
      const float scale_anim =
          c.IsStick() ? 1.0f
                      : (item.pressed ? 0.94f
                                      : (item.is_qte_target ? (1.00f + 0.08f * qte_pulse) : 1.0f));
      const float r = item.radius * scale_anim;

      if (have_wos) {
        const bool symbiote = list.use_symbiote_icons;
        if (c.IsStick()) {
          if (!BlitDualSuitIcon(dl, wos_atlas_, "stick_base", symbiote, item.pressed, center, r,
                                alpha, WithAlpha(white, alpha))) {
            BlitWosSprite(dl, wos_atlas_, "stick_base", center, r, WithAlpha(white, alpha));
          }
          if (list.ls_qte_rotate_active) {
            DrawQteRotateArcHint(dl, center, r * 1.10f, list.ls_qte_anim, 1.0f,
                                 static_cast<float>(ControlState::NowMs()) * 0.001f);
          } else if (auto_sprint && item.pressed) {
            const float travel = std::hypot(item.knob_dx, item.knob_dy);
            if (item.radius > 1.0f && travel >= item.radius * 0.86f) {
              dl.AddCircle(center, r * 1.04f, WithAlpha(accent, alpha * 0.90f), 40, kThinRim);
            }
          }
          const ImVec2 knob(item.x + item.knob_dx * 0.72f, item.y + item.knob_dy * 0.72f);
          if (!BlitDualSuitIcon(dl, wos_atlas_, "stick_thumb", symbiote, item.pressed, knob,
                                r * 0.42f, alpha, WithAlpha(white, alpha))) {
            BlitWosSprite(dl, wos_atlas_, "stick_thumb", knob, r * 0.42f, WithAlpha(white, alpha));
          }
        } else {
          // Outer rings ONLY — never cover the glossy custom artist icon inside!
          if (item.is_qte_target && list.qte_assist_highlight) {
            dl.AddCircleFilled(center, r * 1.24f,
                               WithAlpha(accent, 0.14f + 0.10f * qte_pulse), 44);
            dl.AddCircle(center, r * (1.14f + 0.10f * qte_pulse),
                         WithAlpha(accent, 0.40f + 0.28f * qte_pulse), 44, 4.0f);
            dl.AddCircle(center, r * (1.05f + 0.04f * qte_pulse),
                         WithAlpha(warm_gold, 0.80f + 0.20f * qte_pulse), 44, 2.8f);
            if (item.qte_is_mash) {
              dl.AddCircle(center, r * (1.22f + 0.08f * qte_pulse),
                           WithAlpha(warm_gold, 0.65f), 44, 2.0f);
            }
          } else if (item.dual_suit_ring) {
            // TOTAL_SUIT_CONTROL mid-combo switch glow (crimson <-> indigo).
            dl.AddCircle(center, r * 1.09f, WithAlpha(IM_COL32(255, 57, 74, 255), alpha * 0.90f),
                         36, 2.4f);
            dl.AddCircle(center, r * 1.16f, WithAlpha(IM_COL32(165, 145, 255, 255), alpha * 0.72f),
                         36, 1.8f);
          } else if (item.pulse_ready) {
            const float p = 0.5f + 0.5f * std::sin(static_cast<float>(ControlState::NowMs()) * 0.008f);
            dl.AddCircle(center, r * (1.05f + 0.05f * p),
                         WithAlpha(warm_gold, alpha * (0.55f + 0.40f * p)), 36, 2.6f);
          } else if (item.show_hold_ring) {
            dl.AddCircle(center, r * 1.06f, WithAlpha(accent, alpha * 0.42f), 36, 2.0f);
            if (item.hold_tiers > 0) {
              DrawTierNotches(dl, center, r * 1.06f, item.hold_tiers,
                              WithAlpha(warm_gold, alpha * 0.85f));
            }
          }
          // Full-color custom dual-suit artist icon with _pressed swap & NO baked double plate!
          const ImU32 legacy_tint =
              item.is_qte_target
                  ? white
                  : ((item.pressed || item.active)
                         ? WithAlpha(accent, alpha)
                         : WithAlpha(flash > 0.1f ? pressed_col : white, alpha));
          const bool drew_baked = BlitDualSuitIcon(dl, wos_atlas_, item.icon_name, symbiote,
                                                   item.pressed, center, r, alpha, legacy_tint);
          if (!drew_baked) {
            const std::string_view plate =
                item.is_qte_target ? "plate_qte"
                                   : (item.is_prompt ? "plate_prompt" : "plate_default");
            BlitWosSprite(dl, wos_atlas_, plate, center, r, WithAlpha(white, alpha));
            if (item.pressed || item.active || item.is_qte_target) {
              dl.AddCircleFilled(center, r * 0.92f,
                                 WithAlpha(accent, item.is_qte_target ? 0.22f : alpha * 0.16f), 36);
              if (!item.is_qte_target) {
                dl.AddCircle(center, r * 0.97f, WithAlpha(accent, alpha * 0.95f), 40, kThinRim);
              }
            }
            BlitWosSprite(dl, wos_atlas_, item.icon_name, center, r * 0.60f, legacy_tint);
          } else if (item.active && !item.pressed && !item.is_qte_target) {
            dl.AddCircle(center, r * 1.04f, WithAlpha(accent, alpha * 0.88f), 40, kThinRim);
          }
          if (item.hold_progress > 0.01f) {
            DrawArcProgress(dl, center, r * 1.08f, item.hold_progress,
                            WithAlpha(accent, alpha * 0.98f), kThinRim + 0.6f);
          }
          if (item.qte_x_rejected) {
            BlitDualSuitIcon(dl, wos_atlas_, "icon_reject_x", symbiote, false, center, r * 0.88f,
                             0.95f, WithAlpha(IM_COL32(255, 46, 46, 255), 0.95f));
          }
          const std::string_view badge =
              (item.is_qte_target && !item.qte_label.empty()) ? item.qte_label : item.morph_badge;
          if (!badge.empty()) {
            const float min_dim = std::min(list.width, list.height);
            const float fsz = std::max(11.0f, min_dim * 0.020f);
            const std::string badge_str(badge);
            const float tw = MenuTextWidth(badge_str.c_str(), fsz);
            const float th = MenuLineHeight(fsz);
            const float badge_y = (center.y - r * 1.48f > 18.0f) ? (center.y - r * 1.38f)
                                                                  : (center.y + r * 1.38f);
            const ImVec2 badge_c(center.x, badge_y);
            const float pad_x = 8.0f;
            const float pad_y = 2.5f;
            dl.AddRectFilled(
                ImVec2(badge_c.x - tw * 0.5f - pad_x, badge_c.y - th * 0.5f - pad_y),
                ImVec2(badge_c.x + tw * 0.5f + pad_x, badge_c.y + th * 0.5f + pad_y),
                IM_COL32(18, 12, 16, 232), 5.0f);
            dl.AddRect(
                ImVec2(badge_c.x - tw * 0.5f - pad_x, badge_c.y - th * 0.5f - pad_y),
                ImVec2(badge_c.x + tw * 0.5f + pad_x, badge_c.y + th * 0.5f + pad_y),
                WithAlpha(warm_gold, 0.90f), 5.0f, 0, 1.3f);
            MenuText(dl, ImVec2(badge_c.x, badge_c.y - th * 0.5f), badge_str.c_str(), fsz,
                     IM_COL32(255, 246, 220, 255), wos::ui::TextAlign::kCenter);
          }
        }
        continue;
      }

      // Minimal geometric fallback if PNG failed to decode.
      if (c.IsStick()) {
        dl.AddCircleFilled(center, r, WithAlpha(white, alpha * 0.18f));
        dl.AddCircle(center, r, WithAlpha(white, alpha * 0.72f), 32, kThinRim);
        const ImVec2 knob(item.x + item.knob_dx * 0.72f, item.y + item.knob_dy * 0.72f);
        dl.AddCircleFilled(knob, r * 0.42f, WithAlpha(white, alpha * 0.65f));
      } else {
        if (item.is_qte_target) {
          dl.AddCircle(center, r * (1.12f + 0.08f * qte_pulse), WithAlpha(warm_gold, 0.90f), 36,
                       3.0f);
        }
        dl.AddCircleFilled(center, r, WithAlpha(IM_COL32(9, 14, 28, 255), alpha * 0.72f));
        dl.AddCircle(center, r, WithAlpha(item.active || item.is_qte_target ? accent : white,
                                          alpha * 0.80f),
                     32, kThinRim);
      }
    }
  }

  // Gameplay dual-button ST[3] chord bridge (tappable center emits BOTH bits atomically!)
  if (have_wos && list.qte_active && !list.qte_in_cutscene && list.qte_is_dual_chord &&
      list.qte_chord_button_enabled && list.qte_bridge_nr > 0.0f) {
    const float min_dim = std::min(list.width, list.height);
    const ImVec2 p0(list.qte_p0_nx * list.width, list.qte_p0_ny * list.height);
    const ImVec2 p1(list.qte_p1_nx * list.width, list.qte_p1_ny * list.height);
    const ImVec2 bc(list.qte_bridge_nx * list.width, list.qte_bridge_ny * list.height);
    const float br = list.qte_bridge_nr * min_dim;
    dl.AddLine(p0, p1, WithAlpha(warm_gold, 0.55f + 0.30f * qte_pulse), 7.5f);
    dl.AddCircleFilled(bc, br * 0.78f, IM_COL32(20, 14, 18, 225), 28);
    dl.AddCircle(bc, br * (0.82f + 0.05f * qte_pulse), warm_gold, 28, 2.8f);
    MenuText(dl, ImVec2(bc.x, bc.y - MenuLineHeight(min_dim * 0.020f) * 0.5f), "BOTH",
             std::max(11.0f, min_dim * 0.020f), IM_COL32(255, 246, 210, 255),
             wos::ui::TextAlign::kCenter);
  }
  // Temporary Right Stick QTE Halo (ST[0/1/2/4/7], independent of drag-anywhere camera!).
  if (have_wos && list.rs_halo_active) {
    const float min_dim = std::min(list.width, list.height);
    const ImVec2 rc(list.rs_halo_nx * list.width, list.rs_halo_ny * list.height);
    const float rr = list.rs_halo_nr * min_dim;
    BlitDualSuitIcon(dl, wos_atlas_, "stick_base", list.use_symbiote_icons, list.rs_pressed, rc, rr,
                     0.92f, WithAlpha(white, 0.92f));
    DrawQteRotateArcHint(dl, rc, rr * 1.12f, list.rs_qte_anim, 1.0f,
                         static_cast<float>(ControlState::NowMs()) * 0.001f);
    const ImVec2 rk(rc.x + list.rs_knob_dx * 0.72f, rc.y + list.rs_knob_dy * 0.72f);
    BlitDualSuitIcon(dl, wos_atlas_, "stick_thumb", list.use_symbiote_icons, list.rs_pressed, rk,
                     rr * 0.42f, 0.95f, WithAlpha(white, 0.95f));
  }
  // Temporary 4-way D-Pad QTE mini-pad (btn_id == 8 / 11).
  if (have_wos && list.dpad_qte_active) {
    const float min_dim = std::min(list.width, list.height);
    const ImVec2 dc(list.dpad_qte_nx * list.width, list.dpad_qte_ny * list.height);
    const float dr = 0.095f * min_dim;
    dl.AddCircleFilled(dc, dr * 1.05f, IM_COL32(18, 14, 20, 195), 32);
    dl.AddCircle(dc, dr * 1.05f, WithAlpha(warm_gold, 0.85f), 32, 2.4f);
    const ImVec2 dirs[4] = {ImVec2(0, -dr * 0.56f), ImVec2(0, dr * 0.56f),
                            ImVec2(-dr * 0.56f, 0), ImVec2(dr * 0.56f, 0)};
    const int32_t anims[4] = {3, 4, 1, 2};
    const char* labels[4] = {"U", "D", "L", "R"};
    for (int i = 0; i < 4; ++i) {
      const bool hi = (list.dpad_qte_anim == anims[i]);
      const ImVec2 p(dc.x + dirs[i].x, dc.y + dirs[i].y);
      dl.AddCircleFilled(p, dr * 0.30f, hi ? WithAlpha(warm_gold, 0.85f) : IM_COL32(42, 46, 56, 200),
                         20);
      MenuText(dl, ImVec2(p.x, p.y - MenuLineHeight(min_dim * 0.020f) * 0.5f), labels[i],
               std::max(11.0f, min_dim * 0.020f), hi ? IM_COL32(20, 16, 12, 255) : white,
               wos::ui::TextAlign::kCenter);
    }
  }
  if (have_wos && list.special_open) {
    DrawSpecialWheel(dl, list, base_alpha);
  }
  if (have_wos && list.allies_open) {
    DrawAlliesDrawer(dl, list, base_alpha);
  }
  if (have_wos && list.qte_active && list.qte_in_cutscene) {
    DrawQtePrompt(dl, list, std::clamp(list.opacity, 0.25f, 1.0f));
  }
  if (have_wos && list.story_choice_active) {
    DrawStoryChoice(dl, list, std::clamp(list.opacity, 0.25f, 1.0f));
  }
}

void TouchOverlay::DrawContextUi(ImGuiIO& io, const DrawList& list) {
  (void)io;
  ImDrawList& dl = *ImGui::GetForegroundDrawList();
  const float w = list.width;
  const float h = list.height;
  const float font_size = ImGui::GetFontSize() * 0.95f;
  const bool sprites_ok = atlas_.Ensure();

  float hud_alpha = std::clamp(list.opacity, 0.35f, 0.95f);
  if (list.ui_mode == wos::hooks::GameUiMode::kCutscene) {
    if (!list.cutscene_hud_visible) {
      return;
    }
    hud_alpha *= list.cutscene_hud_alpha;
  }

  ImFont* font = ImGui::GetFont();

  for (const UiPill& pill : list.ui_pills) {
    const float cx = pill.nx * w;
    const float cy = pill.ny * h;
    const float flash = pill.pressed ? 1.0f : std::clamp(pill.press_flash, 0.0f, 1.0f);

    if (pill.is_dpad) {
      const float dpad_h = std::max(40.0f, pill.nh * h) * (1.0f + 0.12f * flash);
      if (const sprites::Sprite* arrow = sprites_ok ? atlas_.Find(pill.icon) : nullptr) {
        const ImU32 arrow_col =
            flash > 0.01f ? IM_COL32(255, 255, 255, 255)
                          : WithAlpha(kControlColor, std::min(1.0f, hud_alpha + 0.25f));
        DrawSprite(dl, atlas_, *arrow, cx, cy, dpad_h, arrow_col);
        if (flash > 0.01f) {
          if (const sprites::Sprite* glow = atlas_.Find(sprites::HighlightFor(arrow->name))) {
            DrawSprite(dl, atlas_, *glow, cx, cy, dpad_h, Rgb(0xFFFFFF, flash));
          }
        }
      }
      continue;
    }

    const float pw = std::max(96.0f, pill.nw * w) + 6.0f * flash;
    const float ph = std::max(40.0f, pill.nh * h) + 4.0f * flash;
    const float rounding = 3.0f;
    const ImVec2 p0(cx - pw * 0.5f, cy - ph * 0.5f);
    const ImVec2 p1(cx + pw * 0.5f, cy + ph * 0.5f);

    const float base_fill_a = 0.78f * hud_alpha;
    const float active_fill_a = std::max(base_fill_a, 0.96f * flash);
    const int fill_r = static_cast<int>(12.0f + (220.0f - 12.0f) * flash);
    const int fill_g = static_cast<int>(15.0f + (228.0f - 15.0f) * flash);
    const int fill_b = static_cast<int>(22.0f + (238.0f - 22.0f) * flash);
    dl.AddRectFilled(p0, p1, IM_COL32(fill_r, fill_g, fill_b, static_cast<int>(active_fill_a * 255.0f)),
                     rounding);
    const ImU32 border_col = flash > 0.01f
                                 ? IM_COL32(225, 45, 57, 255)
                                 : IM_COL32(190, 206, 228, static_cast<int>(hud_alpha * 195.0f));
    dl.AddRect(p0, p1, border_col, rounding, 0, 1.5f + 0.8f * flash);

    const float icon_size = ph * 0.56f;
    const sprites::Sprite* icon = sprites_ok ? atlas_.Find(pill.icon) : nullptr;
    const ImVec2 text_size = font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, pill.label.c_str());
    const float gap = icon && !pill.label.empty() ? icon_size * 0.34f : 0.0f;
    const float total_w = (icon ? icon_size : 0.0f) + gap + text_size.x;
    const float start_x = cx - total_w * 0.5f;
    if (icon) {
      uint32_t rgb = 0xFFFFFF;
      if (pill.icon == "icon_button_a") {
        rgb = 0x6CCB5F;
      } else if (pill.icon == "icon_button_b") {
        rgb = 0xEB5345;
      } else if (pill.icon == "icon_button_y") {
        rgb = 0xF2C33C;
      }
      DrawSprite(dl, atlas_, *icon, start_x + icon_size * 0.5f, cy, icon_size,
                 Rgb(rgb, std::min(1.0f, hud_alpha + 0.20f)));
    }
    if (!pill.label.empty()) {
      const ImVec2 text_pos(start_x + (icon ? icon_size + gap : 0.0f), cy - text_size.y * 0.5f);
      dl.AddText(
          font, font_size, text_pos,
          IM_COL32(255, 255, 255, static_cast<int>(std::min(1.0f, hud_alpha + 0.20f) * 255.0f)),
          pill.label.c_str());
    }
  }
}

namespace {

bool DrawNativeSection(const char* title) {
  ImGui::Dummy(ImVec2(0.0f, 5.0f));
  const ImVec2 p0 = ImGui::GetCursorScreenPos();
  const float avail = ImGui::GetContentRegionAvail().x;
  const float size = MenuBase() * 0.72f;
  const float line = MenuLineHeight(size);
  const float row_h = std::max(22.0f, line + 8.0f);
  ImDrawList& dl = *ImGui::GetWindowDrawList();
  // The red tab and hairline the game puts over its list headers (ui_shell_red / divider).
  const float bar_x = p0.x + 3.0f;
  dl.AddRectFilled(ImVec2(bar_x, p0.y + MenuPx(1.5f)),
                   ImVec2(bar_x + MenuPx(3.5f), p0.y + row_h - MenuPx(5.0f)), kMenuRed);
  dl.AddLine(ImVec2(p0.x, p0.y + row_h - MenuPx(1.0f)),
             ImVec2(p0.x + avail, p0.y + row_h - MenuPx(1.0f)), kMenuHairline, MenuPx(1.0f));
  MenuText(dl, ImVec2(p0.x + 12.0f, p0.y + (row_h - line) * 0.5f), title, size,
           IM_COL32(170, 180, 194, 235));
  ImGui::Dummy(ImVec2(avail, row_h));
  return true;
}

// Set for one frame when the pad moved the selection, so the row pane follows the cursor without
// hijacking the player's own mouse-wheel scrolling on the other frames.
bool g_pending_row_scroll = false;
// Set when a row was clicked, so the pane takes the focus off the section list on a touch tap.
bool g_row_clicked = false;
// Description of the focused row, shown in the bottom strip of the right pane.
std::string g_row_description;
// Screen-space row viewport for the current frame, for scroll-aware focus and descriptions.
float g_rows_view_top = 0.0f;
float g_rows_view_bottom = 0.0f;
bool g_selected_row_visible = false;
int g_visible_row_min = 0x7fffffff;
int g_visible_row_max = -1;

constexpr float kRowPadX = 12.0f;

float OptionLabelSize() { return MenuBase() * 0.94f; }
float OptionValueSize() { return MenuBase() * 0.86f; }
float OptionRowHeight() { return std::max(38.0f, MenuLineHeight(OptionLabelSize()) + 16.0f); }
/** One uniform right-hand control column width shared by every row widget. */
float OptionControlWidth() {
  const float avail = ImGui::GetContentRegionAvail().x;
  return std::clamp(avail * 0.50f, 196.0f, 336.0f);
}
float OptionControlHeight(float row_h) { return std::min(row_h - 10.0f, 26.0f); }

void DrawChevron(ImDrawList& dl, ImVec2 center, float h, bool left, ImU32 color,
                 float thickness) {
  const float w = h * 0.55f;
  const float dir = left ? -1.0f : 1.0f;
  dl.AddLine(ImVec2(center.x - dir * w * 0.5f, center.y - h * 0.5f),
             ImVec2(center.x + dir * w * 0.5f, center.y), color, thickness);
  dl.AddLine(ImVec2(center.x + dir * w * 0.5f, center.y),
             ImVec2(center.x - dir * w * 0.5f, center.y + h * 0.5f), color, thickness);
}

void AddArcPoly(ImDrawList& dl, ImVec2 center, float radius, float a0, float a1, ImU32 color,
                float thickness, int segments = 14) {
  ImVec2 points[24];
  const int count = std::clamp(segments, 2, 23);
  for (int i = 0; i <= count; ++i) {
    const float t = static_cast<float>(i) / static_cast<float>(count);
    const float a = a0 + (a1 - a0) * t;
    points[i] = ImVec2(center.x + std::cos(a) * radius, center.y + std::sin(a) * radius);
  }
  dl.AddPolyline(points, count + 1, color, 0, thickness);
}

// Crisp vector category icons, drawn natively with ImDrawList at a consistent stroke weight and
// optical size so all nine tabs are instantly distinguishable at any panel DPI.
void DrawCategoryIcon(ImDrawList& dl, int section, ImVec2 c, float s, ImU32 color) {
  const float ratio = std::max(1.0f, MenuPixelRatio());
  c.x = std::round(c.x * ratio) / ratio;
  c.y = std::round(c.y * ratio) / ratio;
  s = std::round(s * ratio) / ratio;
  const float th = std::max(1.25f, std::round(s * 0.095f * ratio) / ratio);
  auto P = [&](float x, float y) { return ImVec2(c.x + x * s, c.y + y * s); };
  switch (section) {
    case 0: {  // GAME: crisp five-point star emblem
      ImVec2 pts[10];
      for (int i = 0; i < 10; ++i) {
        const float a = -1.5707963f + static_cast<float>(i) * 3.1415926f / 5.0f;
        const float r = (i % 2 == 0) ? 0.46f : 0.19f;
        pts[i] = P(std::cos(a) * r, std::sin(a) * r + 0.02f);
      }
      const ImVec2 hub = P(0.0f, 0.02f);
      for (int i = 0; i < 10; ++i) {
        dl.AddTriangleFilled(hub, pts[i], pts[(i + 1) % 10], color);
      }
      break;
    }
    case 1:  // SAVES: floppy disk with shutter, label and ruled lines
      dl.AddRect(P(-0.38f, -0.38f), P(0.38f, 0.38f), color, s * 0.07f, 0, th);
      dl.AddRect(P(-0.20f, -0.38f), P(0.10f, -0.13f), color, 0.0f, 0, th);
      dl.AddLine(P(0.20f, -0.31f), P(0.20f, -0.20f), color, th);
      dl.AddRect(P(-0.23f, 0.06f), P(0.23f, 0.38f), color, 0.0f, 0, th);
      dl.AddLine(P(-0.14f, 0.17f), P(0.14f, 0.17f), color, th);
      dl.AddLine(P(-0.14f, 0.27f), P(0.14f, 0.27f), color, th);
      break;
    case 2:  // DISPLAY: widescreen monitor with centered stand
      dl.AddRect(P(-0.44f, -0.35f), P(0.44f, 0.17f), color, s * 0.06f, 0, th);
      dl.AddLine(P(0.0f, 0.17f), P(0.0f, 0.32f), color, th);
      dl.AddLine(P(-0.22f, 0.33f), P(0.22f, 0.33f), color, th);
      dl.AddLine(P(-0.30f, -0.22f), P(0.08f, -0.22f), color, th);
      break;
    case 3: {  // GRAPHICS: GPU chip with pins and a fan core
      dl.AddRect(P(-0.27f, -0.27f), P(0.27f, 0.27f), color, s * 0.08f, 0, th);
      const float ys[3] = {-0.15f, 0.0f, 0.15f};
      for (int i = 0; i < 3; ++i) {
        dl.AddLine(P(-0.42f, ys[i]), P(-0.27f, ys[i]), color, th);
        dl.AddLine(P(0.27f, ys[i]), P(0.42f, ys[i]), color, th);
      }
      dl.AddCircle(P(0.0f, 0.0f), s * 0.125f, color, 14, th);
      dl.AddCircleFilled(P(0.0f, 0.0f), s * 0.045f, color);
      break;
    }
    case 4: {  // AUDIO: speaker cone plus two separated sound waves
      const ImVec2 horn[] = {P(-0.44f, -0.12f), P(-0.28f, -0.12f), P(-0.08f, -0.34f),
                             P(-0.08f, 0.34f),  P(-0.28f, 0.12f),  P(-0.44f, 0.12f)};
      dl.AddPolyline(horn, 6, color, ImDrawFlags_Closed, th);
      AddArcPoly(dl, P(-0.02f, 0.0f), s * 0.17f, -0.72f, 0.72f, color, th, 8);
      AddArcPoly(dl, P(-0.02f, 0.0f), s * 0.33f, -0.68f, 0.68f, color, th, 10);
      break;
    }
    case 5:  // CONTROLS: controller body with D-pad and face buttons
      dl.AddRect(P(-0.46f, -0.23f), P(0.46f, 0.23f), color, s * 0.22f, 0, th);
      dl.AddLine(P(-0.31f, 0.0f), P(-0.13f, 0.0f), color, th);
      dl.AddLine(P(-0.22f, -0.09f), P(-0.22f, 0.09f), color, th);
      dl.AddCircleFilled(P(0.17f, -0.06f), s * 0.055f, color);
      dl.AddCircleFilled(P(0.29f, 0.07f), s * 0.055f, color);
      dl.AddCircleFilled(P(0.15f, 0.09f), s * 0.045f, color);
      break;
    case 6: {  // TWEAKS: gear with eight teeth and hub
      dl.AddCircle(P(0.0f, 0.0f), s * 0.21f, color, 16, th);
      for (int i = 0; i < 8; ++i) {
        const float a = static_cast<float>(i) * 3.1415926f / 4.0f;
        const float ca = std::cos(a);
        const float sa = std::sin(a);
        dl.AddLine(P(ca * 0.23f, sa * 0.23f), P(ca * 0.39f, sa * 0.39f), color, th);
      }
      dl.AddCircleFilled(P(0.0f, 0.0f), s * 0.07f, color);
      break;
    }
    case 7: {  // MODS: stacked cube / package
      const ImVec2 top[] = {P(0.0f, -0.42f), P(0.38f, -0.21f), P(0.0f, 0.0f),
                            P(-0.38f, -0.21f)};
      dl.AddPolyline(top, 4, color, ImDrawFlags_Closed, th);
      const ImVec2 left[] = {P(-0.38f, -0.21f), P(-0.38f, 0.19f), P(0.0f, 0.42f),
                             P(0.0f, 0.0f)};
      dl.AddPolyline(left, 4, color, 0, th);
      const ImVec2 right[] = {P(0.38f, -0.21f), P(0.38f, 0.19f), P(0.0f, 0.42f)};
      dl.AddPolyline(right, 3, color, 0, th);
      break;
    }
    case 8:  // EXIT: power symbol with open top arc
      AddArcPoly(dl, P(0.0f, 0.04f), s * 0.31f, -1.02f, 4.16f, color, th, 18);
      dl.AddLine(P(0.0f, -0.12f), P(0.0f, -0.44f), color, th * 1.15f);
      break;
    default:
      break;
  }
}

const char* SectionDescription(int section) {
  switch (section) {
    case 0:
      return "Resume gameplay, adjust gameplay, and configure assist options.";
    case 1:
      return "Save files written and validated by the game.";
    case 2:
      return "Screen, aspect ratio, and display options.";
    case 3:
      return "GPU driver, renderer, anti-aliasing, and frame pacing.";
    case 4:
      return "Audio output and surround mix options.";
    case 5:
      return "Touch controls and controller options.";
    case 6:
      return "Timing and diagnostic options.";
    case 7:
      return "Installed mods found in the mods folder.";
    case 8:
      return "Session and application controls.";
    default:
      return "";
  }
}

float ButtonGlyphWidth(const ui::Skin& skin, std::string_view sheet, ImVec2 uv0, ImVec2 uv1,
                       float h) {
  const ui::SkinTexture& tex = skin.Texture(sheet);
  if (tex.valid()) {
    const float uw = (uv1.x - uv0.x) * static_cast<float>(tex.width);
    const float uh = (uv1.y - uv0.y) * static_cast<float>(tex.height);
    if (uh > 0.5f) {
      return h * uw / uh;
    }
  }
  return h * 1.35f;
}

/** Draws the shipped Xbox 360 button glyph, or a clean vector pill before the skin loads. */
void DrawButtonGlyph(ImDrawList& dl, const ui::Skin& skin, std::string_view sheet, ImVec2 uv0,
                     ImVec2 uv1, const char* fallback, ImVec2 pos, float h,
                     ImU32 tint = IM_COL32(255, 255, 255, 235)) {
  const float w = ButtonGlyphWidth(skin, sheet, uv0, uv1, h);
  const ui::SkinTexture& tex = skin.Texture(sheet);
  if (tex.valid()) {
    skin.ImageUv(dl, sheet, ImVec2(pos.x, pos.y), ImVec2(pos.x + w, pos.y + h), uv0, uv1, tint);
    return;
  }
  const float rounding = h * 0.24f;
  dl.AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), IM_COL32(46, 52, 62, 245), rounding);
  dl.AddRect(pos, ImVec2(pos.x + w, pos.y + h), IM_COL32(196, 206, 220, 160), rounding, 0,
             MenuPx(1.0f));
  const float size = std::min(h * 0.60f, MenuBase() * 0.76f);
  const float line = MenuLineHeight(size);
  MenuText(dl, ImVec2(pos.x + w * 0.5f, pos.y + (h - line) * 0.5f), fallback, size,
           IM_COL32(244, 247, 252, 245), ui::TextAlign::kCenter);
}

// Crisp, high-contrast shoulder-bumper cue (vector geometry, independent of the skin atlas).
float BumperCueWidth(float h) { return h * 1.48f; }

void DrawBumperCue(ImDrawList& dl, const char* label, ImVec2 pos, float h) {
  const float w = BumperCueWidth(h);
  const ImVec2 p0 = pos;
  const ImVec2 p1(pos.x + w, pos.y + h);
  const float rounding = std::max(2.5f, h * 0.30f);
  dl.AddRectFilled(p0, p1, IM_COL32(22, 26, 34, 250), rounding);
  // Bright outer rim + red bottom lip give the cue the same tactical hardware look as the pads.
  dl.AddRect(p0, p1, IM_COL32(226, 232, 242, 235), rounding, 0, MenuPx(1.25f));
  dl.AddRectFilled(ImVec2(p0.x + 2.0f, p1.y - MenuPx(2.5f)),
                   ImVec2(p1.x - 2.0f, p1.y - MenuPx(0.5f)), IM_COL32(198, 48, 36, 225),
                   MenuPx(0.75f));
  const float size = std::min(h * 0.62f, MenuBase() * 0.74f);
  const float line = MenuLineHeight(size);
  MenuText(dl, ImVec2((p0.x + p1.x) * 0.5f, p0.y + (h - line) * 0.5f - MenuPx(0.5f)), label,
           size, IM_COL32(248, 250, 253, 255), ui::TextAlign::kCenter);
}

// Sleek toggle switch: right-aligned capsule track with sliding circular thumb and ON/OFF label.
void DrawToggleWidget(ImDrawList& dl, ImVec2 c0, ImVec2 c1, bool value, bool selected,
                      bool hovered, float text_size) {
  const float zone_h = c1.y - c0.y;
  const float sw_h = std::min(zone_h, 22.0f);
  const float sw_w = sw_h * 2.10f;
  // Track corners: ImDrawList expects min (top-left) then max (bottom-right). Keeping the
  // vertical order right is essential; an inverted rect produces a clipped/rotated capsule.
  const ImVec2 s0(c1.x - 2.0f - sw_w, c0.y + (zone_h - sw_h) * 0.5f);
  const ImVec2 s1(s0.x + sw_w, s0.y + sw_h);
  const float rounding = sw_h * 0.5f;

  const char* state = value ? "ON" : "OFF";
  const float label_x = s0.x - 10.0f;
  const float line = MenuLineHeight(text_size);
  MenuText(dl, ImVec2(label_x, c0.y + (zone_h - line) * 0.5f), state, text_size,
           value ? IM_COL32(255, 236, 230, 250) : IM_COL32(156, 166, 182, 230),
           ui::TextAlign::kRight);

  dl.AddRectFilled(s0, s1, value ? IM_COL32(158, 34, 24, 255) : IM_COL32(42, 48, 60, 250),
                   rounding);
  dl.AddRect(s0, s1,
             selected ? IM_COL32(232, 74, 56, 235)
                      : (hovered ? IM_COL32(200, 210, 224, 195)
                                 : IM_COL32(116, 126, 142, 165)),
             rounding, 0, MenuPx(1.25f));

  const float cy = (s0.y + s1.y) * 0.5f;
  const float tr = rounding - 2.6f;
  const float tcx = value ? (s1.x - rounding) : (s0.x + rounding);
  dl.AddCircleFilled(ImVec2(tcx, cy + MenuPx(0.6f)), tr + MenuPx(1.0f), IM_COL32(0, 0, 0, 110));
  dl.AddCircleFilled(ImVec2(tcx, cy), tr, IM_COL32(250, 251, 253, 255));
}

void DrawArrowButton(ImDrawList& dl, ImVec2 b0, ImVec2 b1, bool left, bool hot, bool selected,
                     float chevron_h) {
  const float rounding = 2.5f;
  dl.AddRectFilled(b0, b1, hot ? IM_COL32(68, 76, 90, 245) : IM_COL32(22, 25, 32, 235),
                   rounding);
  dl.AddRect(b0, b1,
             hot || selected ? IM_COL32(206, 64, 50, 190) : IM_COL32(138, 146, 158, 165),
             rounding, 0, MenuPx(1.5f));
  DrawChevron(dl, ImVec2((b0.x + b1.x) * 0.5f, (b0.y + b1.y) * 0.5f), chevron_h, left,
              hot ? IM_COL32(255, 255, 255, 255) : IM_COL32(214, 222, 232, 235),
              std::max(1.15f, chevron_h * 0.13f));
}

void DrawChoiceWidget(ImDrawList& dl, ImVec2 c0, ImVec2 c1, const char* value, bool selected,
                      bool hover_left, bool hover_right, float value_size) {
  const float h = c1.y - c0.y;
  const float rounding = 3.0f;
  const float arrow_w = std::min(h, 24.0f);
  const ImVec2 lc1(c0.x + arrow_w, c1.y);
  const ImVec2 rc0(c1.x - arrow_w, c0.y);
  dl.AddRectFilled(c0, c1, IM_COL32(16, 19, 25, 235), rounding);
  dl.AddRectFilled(c0, lc1,
                   hover_left ? IM_COL32(68, 76, 90, 245) : IM_COL32(25, 28, 35, 210), rounding);
  dl.AddRectFilled(rc0, c1,
                   hover_right ? IM_COL32(68, 76, 90, 245) : IM_COL32(25, 28, 35, 210), rounding);
  dl.AddRect(c0, c1,
             selected ? IM_COL32(206, 64, 50, 190) : IM_COL32(138, 146, 158, 165), rounding, 0,
             MenuPx(1.5f));
  dl.AddLine(ImVec2(lc1.x, c0.y), ImVec2(lc1.x, c1.y), IM_COL32(150, 158, 170, 75),
             MenuPx(1.0f));
  dl.AddLine(ImVec2(rc0.x, c0.y), ImVec2(rc0.x, c1.y), IM_COL32(150, 158, 170, 75),
             MenuPx(1.0f));
  const float chev_h = h * 0.32f;
  DrawChevron(dl, ImVec2((c0.x + lc1.x) * 0.5f, c0.y + h * 0.5f), chev_h, true,
              hover_left ? IM_COL32(255, 255, 255, 255) : IM_COL32(206, 214, 226, 230),
              std::max(1.1f, chev_h * 0.13f));
  DrawChevron(dl, ImVec2((rc0.x + c1.x) * 0.5f, c0.y + h * 0.5f), chev_h, false,
              hover_right ? IM_COL32(255, 255, 255, 255) : IM_COL32(206, 214, 226, 230),
              std::max(1.1f, chev_h * 0.13f));
  const float tx0 = lc1.x + 6.0f;
  const float tx1 = rc0.x - 6.0f;
  if (tx1 > tx0 && value != nullptr) {
    const float fit_size = FitTextSize(value, value_size, tx1 - tx0);
    const float line = MenuLineHeight(fit_size);
    dl.PushClipRect(ImVec2(tx0, c0.y), ImVec2(tx1, c1.y), true);
    MenuText(dl, ImVec2((tx0 + tx1) * 0.5f, c0.y + (h - line) * 0.5f), value, fit_size,
             IM_COL32(246, 248, 252, 255), ui::TextAlign::kCenter);
    dl.PopClipRect();
  }
}

void DrawValueWidget(ImDrawList& dl, ImVec2 c0, ImVec2 c1, const char* text, bool selected,
                     bool hot, float text_size) {
  const float h = c1.y - c0.y;
  const float rounding = 3.0f;
  dl.AddRectFilled(c0, c1, hot ? IM_COL32(62, 70, 84, 245) : IM_COL32(17, 20, 26, 235),
                   rounding);
  dl.AddRect(c0, c1,
             selected || hot ? IM_COL32(206, 64, 50, 190) : IM_COL32(142, 150, 162, 165),
             rounding, 0, MenuPx(1.5f));
  const float fit_size = FitTextSize(text, text_size, (c1.x - c0.x) - 12.0f);
  const float line = MenuLineHeight(fit_size);
  dl.PushClipRect(ImVec2(c0.x + 6.0f, c0.y), ImVec2(c1.x - 6.0f, c1.y), true);
  MenuText(dl, ImVec2((c0.x + c1.x) * 0.5f, c0.y + (h - line) * 0.5f), text, fit_size,
           IM_COL32(246, 248, 252, 255), ui::TextAlign::kCenter);
  dl.PopClipRect();
}

// Natural finger-drag + inertia scrolling helpers (state globals live near top of file).

void BeginChildSwipe(SwipeScrollState& state, const ImGuiIO& io, int64_t now_ms,
                     float scrollbar_margin) {
  state.just_released_drag = false;
  state.released_h = false;
  g_active_swipe = &state;
  g_active_horiz_steps = 0;

  constexpr float kTouchSlop = 12.0f;     // ~14 dp at 3.25x Android logical scale
  constexpr float kHorizStepPx = 22.0f;   // logical px per horizontal scrub step

  const ImVec2 win_pos = ImGui::GetWindowPos();
  const ImVec2 win_size = ImGui::GetWindowSize();
  const float hit_w = std::max(0.0f, win_size.x - scrollbar_margin);
  const bool in_pane = io.MousePos.x >= win_pos.x && io.MousePos.x < win_pos.x + hit_w &&
                       io.MousePos.y >= win_pos.y && io.MousePos.y < win_pos.y + win_size.y;

  if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && in_pane) {
    state.active = true;
    state.dragging_v = false;
    state.dragging_h = false;
    state.start_x = io.MousePos.x;
    state.start_y = io.MousePos.y;
    state.last_x = io.MousePos.x;
    state.last_y = io.MousePos.y;
    state.horiz_accum = 0.0f;
    state.velocity_y = 0.0f;
    state.last_ms = now_ms;
  }

  if (state.active) {
    if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
      const float dx_total = io.MousePos.x - state.start_x;
      const float dy_total = io.MousePos.y - state.start_y;
      if (!state.dragging_v && !state.dragging_h) {
        const float abs_x = std::fabs(dx_total);
        const float abs_y = std::fabs(dy_total);
        if (abs_y > kTouchSlop && abs_y >= abs_x * 1.15f) {
          state.dragging_v = true;
          state.last_y = io.MousePos.y;
          state.last_ms = now_ms;
        } else if (abs_x > kTouchSlop && abs_x > abs_y * 1.15f) {
          state.dragging_h = true;
          state.last_x = io.MousePos.x;
          state.horiz_accum = 0.0f;
        }
      }
      if (state.dragging_v) {
        const float dy = io.MousePos.y - state.last_y;
        const float max_scroll = ImGui::GetScrollMaxY();
        if (max_scroll > 0.0f) {
          ImGui::SetScrollY(std::clamp(ImGui::GetScrollY() - dy, 0.0f, max_scroll));
        }
        const float dt_ms = static_cast<float>(std::clamp<int64_t>(now_ms - state.last_ms, 4, 80));
        const float inst_v = (-dy * 1000.0f) / dt_ms;
        state.velocity_y = state.velocity_y * 0.4f + inst_v * 0.6f;
        state.last_y = io.MousePos.y;
        state.last_ms = now_ms;
      } else if (state.dragging_h) {
        state.horiz_accum += io.MousePos.x - state.last_x;
        state.last_x = io.MousePos.x;
        while (state.horiz_accum >= kHorizStepPx) {
          ++g_active_horiz_steps;
          state.horiz_accum -= kHorizStepPx;
        }
        while (state.horiz_accum <= -kHorizStepPx) {
          --g_active_horiz_steps;
          state.horiz_accum += kHorizStepPx;
        }
      }
    } else {
      state.just_released_drag = state.dragging_v || state.dragging_h;
      state.released_h = state.dragging_h;
      if (!state.dragging_v || std::fabs(state.velocity_y) < 40.0f) {
        state.velocity_y = 0.0f;
      }
      state.active = false;
      state.dragging_v = false;
      state.dragging_h = false;
      state.horiz_accum = 0.0f;
    }
  }
}

void EndChildSwipe(SwipeScrollState& state, const ImGuiIO& io) {
  if (!state.active && std::fabs(state.velocity_y) > 12.0f) {
    const float max_scroll = ImGui::GetScrollMaxY();
    if (max_scroll > 0.0f) {
      const float dt = std::clamp(io.DeltaTime, 0.001f, 0.05f);
      const float cur = ImGui::GetScrollY();
      const float next = std::clamp(cur + state.velocity_y * dt, 0.0f, max_scroll);
      ImGui::SetScrollY(next);
      if (next <= 0.0f || next >= max_scroll) {
        state.velocity_y = 0.0f;
      } else {
        state.velocity_y *= std::exp(-7.5f * dt);
      }
    } else {
      state.velocity_y = 0.0f;
    }
  }
  g_active_swipe = nullptr;
  g_active_horiz_steps = 0;
}

struct OptionRowFrame {
  int idx = 0;
  float row_h = 0.0f;
  float label_size = 0.0f;
  float value_size = 0.0f;
  float line = 0.0f;
  ImVec2 p0{};
  ImVec2 p1{};
  ImVec2 mouse{};
  bool selected = false;
  bool hovered = false;
  bool clicked = false;
  bool active = false;
  bool focused = false;
  bool horiz_dragging = false;
  int horiz_steps = 0;
  int nav_delta_x = 0;
  bool nav_confirm = false;
};

OptionRowFrame BeginOptionRow(const char* id, const char* label, float control_w,
                              int& row_cursor, int& selected_row, int nav_delta_x,
                              bool nav_confirm, bool is_focused, const char* description) {
  OptionRowFrame f;
  f.idx = row_cursor++;
  f.label_size = OptionLabelSize();
  f.value_size = OptionValueSize();
  f.line = MenuLineHeight(f.label_size);
  f.row_h = OptionRowHeight();
  const float avail_w = ImGui::GetContentRegionAvail().x;
  f.p0 = ImGui::GetCursorScreenPos();
  f.p1 = ImVec2(f.p0.x + avail_w, f.p0.y + f.row_h);
  f.focused = is_focused;
  f.nav_delta_x = nav_delta_x;
  f.nav_confirm = nav_confirm;
  f.mouse = ImGui::GetIO().MousePos;

  const bool swipe_blocking =
      g_active_swipe != nullptr &&
      (g_active_swipe->dragging_v || g_active_swipe->dragging_h ||
       g_active_swipe->just_released_drag);
  const bool raw_clicked = ImGui::InvisibleButton(id, ImVec2(avail_w, f.row_h));
  const bool activated = ImGui::IsItemActivated();
  f.clicked = raw_clicked && !swipe_blocking;
  f.hovered = ImGui::IsItemHovered() && !swipe_blocking;
  f.active = ImGui::IsItemActive();
  if ((activated && !swipe_blocking) || f.clicked) {
    selected_row = f.idx;
    g_row_clicked = true;
  }

  const bool swipe_horiz =
      g_active_swipe != nullptr && (g_active_swipe->dragging_h || g_active_swipe->released_h) &&
      g_active_swipe->start_y >= f.p0.y && g_active_swipe->start_y < f.p1.y;
  f.horiz_dragging = swipe_horiz;
  if (swipe_horiz) {
    selected_row = f.idx;
    g_row_clicked = true;
    f.horiz_steps = g_active_horiz_steps;
    g_active_horiz_steps = 0;
  }

  f.selected = is_focused && selected_row == f.idx;
  const float row_mid_y = f.p0.y + f.row_h * 0.5f;
  const bool row_visible = row_mid_y >= g_rows_view_top && row_mid_y <= g_rows_view_bottom;
  if (row_visible) {
    g_visible_row_min = std::min(g_visible_row_min, f.idx);
    g_visible_row_max = std::max(g_visible_row_max, f.idx);
  }
  if (f.selected && g_pending_row_scroll) {
    ImGui::SetScrollHereY(0.5f);
  }
  if (f.selected && row_visible) {
    g_selected_row_visible = true;
    if (description != nullptr && *description != '\0') {
      g_row_description = description;
    }
  }

  ImDrawList& dl = *ImGui::GetWindowDrawList();
  if (f.selected) {
    // Dark crimson wash, red border and left accent rule - the native selected-row state.
    dl.AddRectFilled(f.p0, f.p1, IM_COL32(44, 12, 10, 215));
    dl.AddRectFilledMultiColor(f.p0, f.p1, IM_COL32(122, 25, 18, 215),
                               IM_COL32(70, 16, 13, 175), IM_COL32(28, 10, 10, 125),
                               IM_COL32(44, 14, 12, 175));
    dl.AddRect(f.p0, f.p1, IM_COL32(203, 52, 38, 215), 0.0f, 0, MenuPx(1.5f));
    dl.AddRectFilled(f.p0, ImVec2(f.p0.x + MenuPx(3.5f), f.p1.y), kMenuRed);
  } else {
    if (f.hovered) {
      dl.AddRectFilled(f.p0, f.p1, IM_COL32(255, 255, 255, 12));
    }
    dl.AddLine(ImVec2(f.p0.x, f.p1.y - MenuPx(1.0f)), ImVec2(f.p1.x, f.p1.y - MenuPx(1.0f)),
               kMenuHairline, MenuPx(1.0f));
  }

  const float label_x0 = f.p0.x + kRowPadX;
  const float ctrl_left = f.p1.x - kRowPadX - control_w;
  const float label_x1 = std::max(label_x0 + 24.0f, ctrl_left - 10.0f);
  if (label != nullptr && *label != '\0') {
    const ImU32 label_col = f.selected ? IM_COL32(255, 255, 255, 255) : kMenuText;
    const float fit_size = FitTextSize(label, f.label_size, label_x1 - label_x0);
    const float fit_line = MenuLineHeight(fit_size);
    dl.PushClipRect(ImVec2(label_x0, f.p0.y), ImVec2(label_x1, f.p1.y), true);
    MenuText(dl, ImVec2(label_x0, f.p0.y + (f.row_h - fit_line) * 0.5f), label, fit_size,
             label_col);
    dl.PopClipRect();
  }
  return f;
}

bool DrawActionRow(const char* id, const char* label, const char* button_text, int& row_cursor,
                   int& selected_row, int nav_delta_x, bool nav_confirm, bool is_focused,
                   const char* description) {
  const float control_w = OptionControlWidth();
  OptionRowFrame f = BeginOptionRow(id, label, control_w, row_cursor, selected_row, nav_delta_x,
                                    nav_confirm, is_focused, description);
  const float btn_h = OptionControlHeight(f.row_h);
  const ImVec2 c0(f.p1.x - kRowPadX - control_w, f.p0.y + (f.row_h - btn_h) * 0.5f);
  const ImVec2 c1(c0.x + control_w, c0.y + btn_h);
  const bool in_ctrl = f.mouse.x >= c0.x && f.mouse.x <= c1.x && f.mouse.y >= c0.y &&
                       f.mouse.y <= c1.y;
  bool activated = f.clicked;
  // Action buttons (SAVE, RESTART, QUIT, CLOSE, CUSTOMIZE LAYOUT) only activate on explicit
  // confirm (A/Enter) or click/tap — never from horizontal stick/D-pad adjustment.
  if (f.selected && nav_confirm) {
    activated = true;
  }
  ImDrawList& dl = *ImGui::GetWindowDrawList();
  DrawValueWidget(dl, c0, c1, button_text, f.selected, in_ctrl && (f.hovered || f.active),
                  f.value_size);
  return activated;
}

void DrawInfoRow(const char* id, const char* label, const char* value_text, int& row_cursor,
                 int& selected_row, bool is_focused, const char* description,
                 float max_frac = 0.52f) {
  (void)max_frac;
  const float control_w = OptionControlWidth();
  OptionRowFrame f = BeginOptionRow(id, label, control_w, row_cursor, selected_row, 0, false,
                                    is_focused, description);
  const float btn_h = OptionControlHeight(f.row_h);
  const ImVec2 c0(f.p1.x - kRowPadX - control_w, f.p0.y + (f.row_h - btn_h) * 0.5f);
  const ImVec2 c1(c0.x + control_w, c0.y + btn_h);
  ImDrawList& dl = *ImGui::GetWindowDrawList();
  DrawValueWidget(dl, c0, c1, value_text, f.selected, false, f.value_size);
}

bool DrawToggleRow(const char* id, const char* label, bool value, int& row_cursor,
                   int& selected_row, int nav_delta_x, bool nav_confirm, bool is_focused,
                   const char* description) {
  const float control_w = OptionControlWidth();
  OptionRowFrame f = BeginOptionRow(id, label, control_w, row_cursor, selected_row, nav_delta_x,
                                    nav_confirm, is_focused, description);
  const float btn_h = OptionControlHeight(f.row_h);
  const ImVec2 c0(f.p1.x - kRowPadX - control_w, f.p0.y + (f.row_h - btn_h) * 0.5f);
  const ImVec2 c1(c0.x + control_w, c0.y + btn_h);
  const bool in_ctrl = f.mouse.x >= c0.x && f.mouse.x <= c1.x && f.mouse.y >= c0.y &&
                       f.mouse.y <= c1.y;
  bool change = false;
  bool next = value;
  if (f.clicked) {
    next = !value;
    change = true;
  }
  if (f.horiz_dragging && f.horiz_steps != 0) {
    next = !value;
    change = true;
  }
  if (f.selected && (f.nav_confirm || f.nav_delta_x != 0)) {
    next = !value;
    change = true;
  }
  if (change) {
    g_setting_changed_this_frame = true;
  }
  ImDrawList& dl = *ImGui::GetWindowDrawList();
  DrawToggleWidget(dl, c0, c1, change ? next : value, f.selected, in_ctrl && f.hovered,
                   f.value_size);
  return change;
}

int DrawChoiceRow(const char* id, const char* label, const char* value_text, int& row_cursor,
                  int& selected_row, int nav_delta_x, bool nav_confirm, bool is_focused,
                  const char* description) {
  const float value_size = OptionValueSize();
  const float control_w = OptionControlWidth();
  OptionRowFrame f = BeginOptionRow(id, label, control_w, row_cursor, selected_row, nav_delta_x,
                                    nav_confirm, is_focused, description);
  const float ctrl_h = OptionControlHeight(f.row_h);
  const ImVec2 c0(f.p1.x - kRowPadX - control_w, f.p0.y + (f.row_h - ctrl_h) * 0.5f);
  const ImVec2 c1(c0.x + control_w, c0.y + ctrl_h);
  const float arrow = std::min(ctrl_h, 24.0f);
  const bool in_ctrl = f.mouse.x >= c0.x && f.mouse.x <= c1.x && f.mouse.y >= c0.y &&
                       f.mouse.y <= c1.y;
  const bool over_left = in_ctrl && f.mouse.x <= c0.x + arrow;
  const bool over_right = in_ctrl && f.mouse.x >= c1.x - arrow;
  int delta = 0;
  if (f.clicked) {
    if (!in_ctrl) {
      delta = 1;
    } else {
      delta = over_left ? -1 : 1;
    }
  }
  if (f.horiz_dragging && f.horiz_steps != 0) {
    delta = f.horiz_steps;
  }
  if (f.selected) {
    if (f.nav_delta_x != 0) {
      delta = f.nav_delta_x;
    } else if (f.nav_confirm) {
      delta = 1;
    }
  }
  if (delta != 0) {
    g_setting_changed_this_frame = true;
  }
  ImDrawList& dl = *ImGui::GetWindowDrawList();
  DrawChoiceWidget(dl, c0, c1, value_text, f.selected, over_left && f.hovered,
                   over_right && f.hovered, f.value_size);
  return delta;
}

bool DrawSliderRow(const char* id, const char* label, double value, double lo, double hi,
                   double step, const char* format, double display_scale, int& row_cursor,
                   int& selected_row, int nav_delta_x, bool nav_confirm, bool is_focused,
                   const char* description, double* out_value) {
  value = std::clamp(value, lo, hi);
  const float value_size = OptionValueSize();
  const float control_w = OptionControlWidth();
  char buf[64];
  std::snprintf(buf, sizeof(buf), format, value * display_scale);
  OptionRowFrame f = BeginOptionRow(id, label, control_w, row_cursor, selected_row, nav_delta_x,
                                    nav_confirm, is_focused, description);
  const float btn_h = OptionControlHeight(f.row_h);
  const float btn_w = btn_h * 0.88f;
  const float gap = 5.0f;
  const float ctrl_right = f.p1.x - kRowPadX;
  const float ctrl_left = ctrl_right - control_w;
  const float readout_w = std::max(46.0f, MenuTextWidth("-000.00X", value_size) + 2.0f);
  const float track_x0 = ctrl_left + btn_w + gap;
  const float track_x1 = std::max(track_x0 + 24.0f, ctrl_right - readout_w - gap - btn_w - gap);
  const float cy = f.p0.y + f.row_h * 0.5f;
  const ImVec2 l0(ctrl_left, cy - btn_h * 0.5f);
  const ImVec2 l1(ctrl_left + btn_w, cy + btn_h * 0.5f);
  const ImVec2 r0(track_x1 + gap, cy - btn_h * 0.5f);
  const ImVec2 r1(r0.x + btn_w, cy + btn_h * 0.5f);
  const bool in_ctrl = f.mouse.x >= ctrl_left && f.mouse.x <= ctrl_right &&
                       f.mouse.y >= f.p0.y && f.mouse.y <= f.p1.y;
  const bool over_left = in_ctrl && f.mouse.x >= l0.x && f.mouse.x <= l1.x;
  const bool over_right = in_ctrl && f.mouse.x >= r0.x && f.mouse.x <= r1.x;

  const float track_h = 4.0f;
  const float thumb_r = std::clamp(btn_h * 0.29f, 5.5f, 7.0f);
  const float thumb_x0 = track_x0 + thumb_r;
  const float thumb_x1 = std::max(thumb_x0, track_x1 - thumb_r);

  auto from_x = [&](float mx) {
    const float t0 = thumb_x0;
    const float t1 = std::max(thumb_x0 + 1.0f, thumb_x1);
    const double frac = std::clamp((mx - t0) / (t1 - t0), 0.0f, 1.0f);
    double raw = lo + frac * (hi - lo);
    if (step > 0.0) {
      // Snap to the step grid from zero, not from `lo`: a range like 24..240 in tens still lands
      // on 60, 90, 120..., and the 0.05..0.40 deadzone keeps its 0.18 default on the grid.
      raw = std::round(raw / step) * step;
    }
    return std::clamp(raw, lo, hi);
  };
  bool changed = false;
  double next = value;
  auto apply = [&](double candidate) {
    candidate = std::clamp(candidate, lo, hi);
    if (std::fabs(candidate - value) > step * 0.25) {
      next = candidate;
      changed = true;
    }
  };
  if (f.clicked) {
    if (over_left) {
      apply(value - step);
    } else if (over_right) {
      apply(value + step);
    } else if (in_ctrl && f.mouse.x >= track_x0 - 5.0f && f.mouse.x <= track_x1 + 5.0f) {
      apply(from_x(std::clamp(f.mouse.x, thumb_x0, thumb_x1)));
    }
  }
  if (f.horiz_dragging) {
    const float mx = ImGui::GetIO().MousePos.x;
    apply(from_x(std::clamp(mx, thumb_x0, thumb_x1)));
  }
  if (f.selected) {
    if (f.nav_delta_x != 0) {
      apply(value + static_cast<double>(f.nav_delta_x) * step);
    } else if (f.nav_confirm) {
      apply(value + step);
    }
  }
  if (changed) {
    value = next;
    if (out_value != nullptr) {
      *out_value = next;
    }
    g_setting_changed_this_frame = true;
    std::snprintf(buf, sizeof(buf), format, value * display_scale);
  }

  ImDrawList& dl = *ImGui::GetWindowDrawList();
  DrawArrowButton(dl, l0, l1, true, over_left && (f.hovered || f.active), f.selected,
                  btn_h * 0.36f);
  DrawArrowButton(dl, r0, r1, false, over_right && (f.hovered || f.active), f.selected,
                  btn_h * 0.36f);
  const float frac = (hi > lo) ? static_cast<float>((value - lo) / (hi - lo)) : 0.0f;
  const float thumb_x = thumb_x0 + std::clamp(frac, 0.0f, 1.0f) * (thumb_x1 - thumb_x0);
  // Rounded track, crimson active fill, compact centered circular thumb contained by the ends.
  dl.AddRectFilled(ImVec2(track_x0, cy - track_h * 0.5f), ImVec2(track_x1, cy + track_h * 0.5f),
                   IM_COL32(46, 52, 64, 255), track_h * 0.5f);
  dl.AddRect(ImVec2(track_x0, cy - track_h * 0.5f), ImVec2(track_x1, cy + track_h * 0.5f),
             IM_COL32(120, 130, 146, 110), track_h * 0.5f, 0, MenuPx(1.0f));
  if (thumb_x > track_x0) {
    dl.AddRectFilled(ImVec2(track_x0, cy - track_h * 0.5f), ImVec2(thumb_x, cy + track_h * 0.5f),
                     IM_COL32(214, 48, 34, 255), track_h * 0.5f);
  }
  dl.AddCircleFilled(ImVec2(thumb_x, cy + MenuPx(0.5f)), thumb_r + MenuPx(1.0f),
                     IM_COL32(0, 0, 0, 115));
  dl.AddCircleFilled(ImVec2(thumb_x, cy), thumb_r,
                     f.selected ? IM_COL32(255, 255, 255, 255) : IM_COL32(238, 242, 248, 255));
  dl.AddCircle(ImVec2(thumb_x, cy), thumb_r, IM_COL32(198, 48, 36, 230), 16, MenuPx(1.0f));
  const float fit_size = FitTextSize(buf, value_size, readout_w);
  const float line = MenuLineHeight(fit_size);
  dl.PushClipRect(ImVec2(ctrl_right - readout_w, f.p0.y), ImVec2(ctrl_right, f.p1.y), true);
  MenuText(dl, ImVec2(ctrl_right, f.p0.y + (f.row_h - line) * 0.5f), buf, fit_size,
           IM_COL32(246, 248, 252, 255), ui::TextAlign::kRight);
  dl.PopClipRect();
  return changed;
}

int WrapIndex(int idx, int step, int count) {
  if (count <= 0) {
    return 0;
  }
  int next = (idx + step) % count;
  if (next < 0) {
    next += count;
  }
  return next;
}

}  // namespace

TouchOverlay::NavInput TouchOverlay::PollOptionsNav(const ImGuiIO& io) {
  (void)io;
  NavInput nav;
  const auto lg = wos::hid_bridge::LooseGamepad().Read();
  const PadState tp = controls_.ReadUiNavPad();

  const uint16_t btns = static_cast<uint16_t>(lg.buttons | tp.buttons);
  const uint8_t lt = std::max(lg.left_trigger, tp.left_trigger);
  const uint8_t rt = std::max(lg.right_trigger, tp.right_trigger);

  uint16_t mask = 0;
  if ((btns & kDPadUp) != 0 || lg.thumb_ly > 14000 || ImGui::IsKeyDown(ImGuiKey_UpArrow) ||
      ImGui::IsKeyDown(ImGuiKey_GamepadDpadUp) || ImGui::IsKeyDown(ImGuiKey_GamepadLStickUp)) {
    mask |= 1u << 0;
  }
  if ((btns & kDPadDown) != 0 || lg.thumb_ly < -14000 || ImGui::IsKeyDown(ImGuiKey_DownArrow) ||
      ImGui::IsKeyDown(ImGuiKey_GamepadDpadDown) || ImGui::IsKeyDown(ImGuiKey_GamepadLStickDown)) {
    mask |= 1u << 1;
  }
  if ((btns & kDPadLeft) != 0 || lg.thumb_lx < -14000 || ImGui::IsKeyDown(ImGuiKey_LeftArrow) ||
      ImGui::IsKeyDown(ImGuiKey_GamepadDpadLeft) || ImGui::IsKeyDown(ImGuiKey_GamepadLStickLeft)) {
    mask |= 1u << 2;
  }
  if ((btns & kDPadRight) != 0 || lg.thumb_lx > 14000 || ImGui::IsKeyDown(ImGuiKey_RightArrow) ||
      ImGui::IsKeyDown(ImGuiKey_GamepadDpadRight) || ImGui::IsKeyDown(ImGuiKey_GamepadLStickRight)) {
    mask |= 1u << 3;
  }
  if ((btns & kA) != 0 || ImGui::IsKeyDown(ImGuiKey_Enter) ||
      ImGui::IsKeyDown(ImGuiKey_GamepadFaceDown)) {
    mask |= 1u << 4;
  }
  if ((btns & kB) != 0 || ImGui::IsKeyDown(ImGuiKey_Escape) ||
      ImGui::IsKeyDown(ImGuiKey_GamepadFaceRight)) {
    mask |= 1u << 5;
  }
  if (lt > 128 || (btns & kLeftShoulder) != 0 || ImGui::IsKeyDown(ImGuiKey_GamepadL1) ||
      ImGui::IsKeyDown(ImGuiKey_GamepadL2)) {
    mask |= 1u << 6;
  }
  if (rt > 128 || (btns & kRightShoulder) != 0 || ImGui::IsKeyDown(ImGuiKey_GamepadR1) ||
      ImGui::IsKeyDown(ImGuiKey_GamepadR2)) {
    mask |= 1u << 7;
  }

  const int64_t now_ms = ControlState::NowMs();
  const uint16_t rising = static_cast<uint16_t>(mask & ~prev_nav_mask_);
  uint16_t fire = rising;

  const uint16_t dir_mask = static_cast<uint16_t>(mask & 0x0Fu);
  if (dir_mask != 0) {
    if ((rising & 0x0Fu) != 0 || dir_mask != held_nav_mask_) {
      held_nav_mask_ = dir_mask;
      next_nav_repeat_ms_ = now_ms + 340;
    } else if (now_ms >= next_nav_repeat_ms_) {
      fire |= dir_mask;
      next_nav_repeat_ms_ = now_ms + 115;
    }
  } else {
    held_nav_mask_ = 0;
  }
  prev_nav_mask_ = mask;

  if ((fire & (1u << 0)) != 0) {
    nav.delta_y -= 1;
  }
  if ((fire & (1u << 1)) != 0) {
    nav.delta_y += 1;
  }
  if ((fire & (1u << 2)) != 0) {
    nav.delta_x -= 1;
  }
  if ((fire & (1u << 3)) != 0) {
    nav.delta_x += 1;
  }
  if ((fire & (1u << 4)) != 0) {
    nav.confirm = true;
  }
  if ((fire & (1u << 5)) != 0) {
    nav.back = true;
  }
  if ((fire & (1u << 6)) != 0) {
    nav.tab_delta -= 1;
  }
  if ((fire & (1u << 7)) != 0) {
    nav.tab_delta += 1;
  }
  return nav;
}

namespace {

constexpr const char* kMenuSectionNames[] = {
    "GAME",     "SAVES", "DISPLAY", "GRAPHICS", "AUDIO",
    "CONTROLS", "TWEAKS", "MODS",   "EXIT",
};

constexpr const char* kMenuSectionIds[] = {
    "##sec_game", "##sec_saves", "##sec_display", "##sec_graphics", "##sec_audio",
    "##sec_controls", "##sec_tweaks", "##sec_mods", "##sec_exit",
};

bool ReadSettingBool(const char* name, bool fallback) {
  const std::string text = ReadSettingText(name, fallback ? "true" : "false");
  return text == "true" || text == "1";
}

double ReadSettingDouble(const char* name, double fallback) {
  const std::string text = ReadSettingText(name);
  if (text.empty()) {
    return fallback;
  }
  return std::strtod(text.c_str(), nullptr);
}

/** A toggle row backed by a settings-registry key. */
int DrawToggleSettingRow(const char* id, const char* label, const char* setting, bool fallback,
                         int& row_cursor, int& selected_row, int nav_delta_x, bool nav_confirm,
                         bool is_focused, const char* description = nullptr) {
  const bool value = ReadSettingBool(setting, fallback);
  const bool changed = DrawToggleRow(id, label, value, row_cursor, selected_row, nav_delta_x,
                                     nav_confirm, is_focused, description);
  if (changed) {
    (void)WriteSettingText(setting, value ? "false" : "true");
    g_setting_changed_this_frame = true;
  }
  return changed ? 1 : 0;
}

/** A slider row backed by a settings-registry key, clamped to [lo, hi] and stepped by `step`. */
int DrawNumericSettingRow(const char* id, const char* label, const char* setting,
                          const char* format, double step, double lo, double hi, int& row_cursor,
                          int& selected_row, int nav_delta_x, bool nav_confirm, bool is_focused,
                          const char* description = nullptr) {
  const double value = std::clamp(ReadSettingDouble(setting, lo), lo, hi);
  double next = value;
  const bool changed = DrawSliderRow(id, label, value, lo, hi, step, format, 1.0, row_cursor,
                                     selected_row, nav_delta_x, nav_confirm, is_focused,
                                     description, &next);
  if (changed) {
    char out[32];
    std::snprintf(out, sizeof(out), "%.4f", next);
    (void)WriteSettingText(setting, out);
    g_setting_changed_this_frame = true;
  }
  return changed ? 1 : 0;
}

/** A choice row backed by a settings-registry key over `values`. */
int DrawChoiceSettingRow(const char* id, const char* label, const char* setting,
                         const char* const* values, const char* const* labels, int count,
                         int& row_cursor, int& selected_row, int nav_delta_x, bool nav_confirm,
                         bool is_focused, const char* description = nullptr,
                         int* out_index = nullptr) {
  const std::string current = ReadSettingText(setting, values[0]);
  int index = 0;
  for (int i = 0; i < count; ++i) {
    if (current == values[i]) {
      index = i;
      break;
    }
  }
  if (out_index != nullptr) {
    *out_index = index;
  }
  const int delta = DrawChoiceRow(id, label, labels[index], row_cursor, selected_row,
                                  nav_delta_x, nav_confirm, is_focused, description);
  if (delta != 0) {
    index = WrapIndex(index, delta, count);
    (void)WriteSettingText(setting, values[index]);
    g_setting_changed_this_frame = true;
    if (out_index != nullptr) {
      *out_index = index;
    }
  }
  return delta;
}

std::string FormatBytes(std::uintmax_t bytes) {
  char buf[32];
  if (bytes >= 1024ull * 1024ull) {
    std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / 1048576.0);
  } else if (bytes >= 1024ull) {
    std::snprintf(buf, sizeof(buf), "%.0f KB", static_cast<double>(bytes) / 1024.0);
  } else {
    std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
  }
  return buf;
}

struct SaveEntry {
  std::string name;
  std::string detail;
};

std::string FormatTimestamp(std::filesystem::file_time_type written) {
  // The file clock's epoch is implementation-defined: go through the standard conversion instead of
  // guessing an offset, which is how the list used to print a date six years off the one the game
  // shows for the same save.
  std::chrono::system_clock::time_point sys;
#if defined(__cpp_lib_chrono) && __cpp_lib_chrono >= 201907L
  sys = std::chrono::clock_cast<std::chrono::system_clock>(written);
#else
  const auto delta = std::chrono::duration_cast<std::chrono::system_clock::duration>(
      written - std::filesystem::file_time_type::clock::now());
  sys = std::chrono::system_clock::now() + delta;
#endif
  const std::time_t tt = std::chrono::system_clock::to_time_t(sys);
  std::tm tm_buf{};
#if defined(_WIN32)
  if (const std::tm* local = std::localtime(&tt)) {
    tm_buf = *local;
  }
#else
  localtime_r(&tt, &tm_buf);
#endif
  if (tm_buf.tm_year <= 0) {
    return {};
  }
  // The title writes its dates the US way (12/7/2026); match it so the two lists read the same.
  char buf[40];
  std::snprintf(buf, sizeof(buf), "%d/%d/%d   %02d:%02d", tm_buf.tm_mon + 1, tm_buf.tm_mday,
                tm_buf.tm_year + 1900, tm_buf.tm_hour, tm_buf.tm_min);
  return buf;
}

/** Lists the title's own save files under the user root. Real files only, never synthesized. */
const std::vector<SaveEntry>& CachedSaveFiles(bool refresh) {
  static std::vector<SaveEntry> entries;
  static int64_t scanned_ms = 0;
  const int64_t now = ControlState::NowMs();
  if (!refresh && scanned_ms != 0 && now - scanned_ms < 5000) {
    return entries;
  }
  scanned_ms = now;
  entries.clear();
  const std::filesystem::path root = REX_PATHS().user_root.Get();
  std::error_code ec;
  if (root.empty() || !std::filesystem::exists(root, ec)) {
    return entries;
  }
  for (std::filesystem::recursive_directory_iterator it(root, ec), end;
       !ec && it != end; it.increment(ec)) {
    if (!it->is_regular_file(ec)) {
      continue;
    }
    const std::string name = it->path().filename().string();
    if (name.rfind("save", 0) != 0) {
      continue;
    }
    SaveEntry entry;
    entry.name = name;
    const std::uintmax_t size = it->file_size(ec);
    std::string when;
    ec.clear();
    const auto written = std::filesystem::last_write_time(it->path(), ec);
    if (!ec) {
      when = FormatTimestamp(written);
    }
    entry.detail = FormatBytes(size);
    if (!when.empty()) {
      entry.detail += "   " + when;
    }
    entries.push_back(std::move(entry));
  }
  std::sort(entries.begin(), entries.end(),
            [](const SaveEntry& a, const SaveEntry& b) { return a.name < b.name; });
  return entries;
}

}  // namespace

void TouchOverlay::CloseOptionsMenu() {
  SaveAllSettingsToConfig();
  if (wos::hooks::IsMainMenuOptionsOpen()) {
    wos::hooks::CloseMainMenuOptions();
  }
  wos::hooks::ClosePauseOptions();
  // No Back pulse: the game's pause menu was never left, so closing our menu simply hands the
  // screen back to it, on the same tab the player opened us from.
  options_open_ = false;
  swallow_until_release_ = true;
  focus_ = MenuFocus::kPane;
  selected_row_ = 0;
}

bool TouchOverlay::BackHeld() const {
  const auto lg = wos::hid_bridge::LooseGamepad().Read();
  const PadState tp = controls_.ReadUiNavPad();
  const uint16_t btns = static_cast<uint16_t>(lg.buttons | tp.buttons);
  return (btns & kB) != 0 || ImGui::IsKeyDown(ImGuiKey_Escape) ||
         ImGui::IsKeyDown(ImGuiKey_GamepadFaceRight);
}

bool TouchOverlay::PadOptionsEntryPressed() {
  const auto lg = wos::hid_bridge::LooseGamepad().Read();
  const PadState tp = controls_.ReadUiNavPad();
  const uint16_t btns = static_cast<uint16_t>(lg.buttons | tp.buttons);
  const bool down = (btns & kY) != 0 || ImGui::IsKeyDown(ImGuiKey_Y) ||
                    ImGui::IsKeyDown(ImGuiKey_GamepadFaceUp);
  const bool edge = down && !prev_entry_down_;
  prev_entry_down_ = down;
  return edge;
}

void TouchOverlay::ReleaseGuestNav() {
  controls_.SetOptionsNavActive(false, false);
  if (swallow_until_release_ && BackHeld()) {
    // The press that closed our menu is still down; the guest must not act on it.
    controls_.SetOptionsNavActive(true, true);
  } else {
    swallow_until_release_ = false;
  }
}

void TouchOverlay::DrawSectionBody(MenuSection section, int& row_cursor, int nav_delta_x,
                                   bool nav_confirm, bool is_focused) {
  switch (section) {
    case MenuSection::kGame:
      DrawGameSection(row_cursor, nav_delta_x, nav_confirm, is_focused);
      break;
    case MenuSection::kSaves:
      DrawSavesSection(row_cursor, nav_delta_x, nav_confirm, is_focused);
      break;
    case MenuSection::kDisplay:
      DrawDisplaySection(row_cursor, nav_delta_x, nav_confirm, is_focused);
      break;
    case MenuSection::kGraphics:
      DrawGraphicsSection(row_cursor, nav_delta_x, nav_confirm, is_focused);
      break;
    case MenuSection::kAudio:
      DrawAudioSection(row_cursor, nav_delta_x, nav_confirm, is_focused);
      break;
    case MenuSection::kControls:
      DrawControlsSection(row_cursor, nav_delta_x, nav_confirm, is_focused);
      break;
    case MenuSection::kTweaks:
      DrawTweaksSection(row_cursor, nav_delta_x, nav_confirm, is_focused);
      break;
    case MenuSection::kMods:
      DrawModsSection(row_cursor, nav_delta_x, nav_confirm, is_focused);
      break;
    case MenuSection::kExit:
      DrawExitSection(row_cursor, nav_delta_x, nav_confirm, is_focused);
      break;
    case MenuSection::kCount:
      break;
  }

  switch (section) {
    case MenuSection::kGame:
    case MenuSection::kDisplay:
    case MenuSection::kGraphics:
    case MenuSection::kAudio:
    case MenuSection::kControls:
    case MenuSection::kTweaks:
      DrawNativeSection("CONFIG");
      if (DrawActionRow("##wos_save_config", "SAVE SETTINGS TO CONFIG", "SAVE", row_cursor,
                        selected_row_, nav_delta_x, nav_confirm, is_focused,
                        "Write all current options to the configuration file.")) {
        SaveAllSettingsToConfig();
      }
      break;
    default:
      break;
  }
}

void TouchOverlay::DrawGameSection(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                   bool is_focused) {
  DrawNativeSection("GAMEPLAY");
  if (const auto vibration = wos::hooks::ReadGuestVibration()) {
    if (DrawToggleRow("##g_vib", "CONTROLLER VIBRATION", *vibration, row_cursor, selected_row_,
                      nav_delta_x, nav_confirm, is_focused,
                      "Enable or disable controller rumble feedback.")) {
      (void)wos::hooks::WriteGuestVibration(!*vibration);
      g_setting_changed_this_frame = true;
    }
  } else {
    MenuNoteF("CONTROLLER VIBRATION: WAITING FOR THE INPUT MANAGER");
  }

  if (const auto gamma = wos::hooks::ReadGuestGamma()) {
    double next = *gamma;
    if (DrawSliderRow("##g_gamma", "IN-GAME BRIGHTNESS", *gamma, 0.0, 1.0, 0.05, "%.2f", 1.0,
                      row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                      "Adjust overall screen brightness inside the game.", &next)) {
      (void)wos::hooks::WriteGuestGamma(static_cast<float>(next));
      g_setting_changed_this_frame = true;
    }
  } else {
    MenuNoteF("IN-GAME BRIGHTNESS: WAITING FOR PROFILE DATA");
  }

  DrawNativeSection("ASSISTS");
  if (const auto easy = wos::hooks::ReadGuestEasySwinging()) {
    if (DrawToggleRow("##g_swing", "EASY WEB SWINGING", *easy, row_cursor, selected_row_,
                      nav_delta_x, nav_confirm, is_focused,
                      "Simpler web-swinging controls for new players.")) {
      (void)wos::hooks::WriteGuestEasySwinging(!*easy);
      g_setting_changed_this_frame = true;
    }
  } else {
    MenuNoteF("EASY WEB SWINGING: AVAILABLE ONCE PROFILE DATA LOADS.");
  }
  const bool auto_sprint = Settings().auto_sprint.Get();
  if (DrawToggleRow("##g_sprint", "AUTO-SPRINT ON STICK RIM", auto_sprint, row_cursor,
                    selected_row_, nav_delta_x, nav_confirm, is_focused,
                    "Automatically sprint when the stick is held at its edge.")) {
    (void)Settings().auto_sprint.Set(!auto_sprint);
    g_setting_changed_this_frame = true;
  }
}

void TouchOverlay::DrawSavesSection(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                    bool is_focused) {
  const std::vector<SaveEntry>& saves = CachedSaveFiles(false);
  DrawNativeSection("AUTOSAVE DATA");
  if (saves.empty()) {
    MenuNoteF("NO SAVE FILES FOUND YET. THE GAME WRITES ONE WHEN IT AUTOSAVES.");
  } else {
    DrawInfoRow("##s_auto", "AUTOSAVE DATA", saves.front().detail.c_str(), row_cursor,
                selected_row_, is_focused, "Most recent save written by the game.");
  }

  if (saves.size() > 1) {
    DrawNativeSection("SAVE FILES");
    int shown = 0;
    for (size_t i = 1; i < saves.size() && shown < 12; ++i, ++shown) {
      const std::string id = "##s_file" + std::to_string(i);
      DrawInfoRow(id.c_str(), saves[i].name.c_str(), saves[i].detail.c_str(), row_cursor,
                  selected_row_, is_focused, "Save file stored on this device.");
    }
  }

  DrawNativeSection("STORAGE");
  // The save list is re-read every time this tab opens (CachedSaveFiles(false) refreshes on open),
  // so the old explicit RESCAN button is gone: it asked the player to do work the tab already did.
  MenuNoteF("Save files are written and validated by the game itself.");
}

void TouchOverlay::DrawDisplaySection(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                      bool is_focused) {
  DrawNativeSection("SCREEN");
  static constexpr const char* kAspectValues[] = {"ultrawide", "16:9", "stretch"};
  static constexpr const char* kAspectLabels[] = {"ULTRAWIDE HOR+", "16:9 CLASSIC", "STRETCH FILL"};
  if (DrawChoiceSettingRow("##d_aspect", "ASPECT RATIO MODE", "wos.aspect_mode", kAspectValues,
                           kAspectLabels, 3, row_cursor, selected_row_, nav_delta_x, nav_confirm,
                           is_focused, "Choose how the 3D image fills the screen.") != 0) {
    SyncAspectSettings(wos::hooks::IsMoviePlaying(wos::hooks::CurrentGuestSnapshot()));
    SaveAllSettingsToConfig();
  }

  const bool fmv_fill = Video().fmv_fill.Get();
  if (DrawToggleRow("##d_fmv", "EXPAND 16:9 CUTSCENES", fmv_fill, row_cursor, selected_row_,
                    nav_delta_x, nav_confirm, is_focused,
                    "Crop-fill cutscenes instead of adding side bars.")) {
    (void)Video().fmv_fill.Set(!fmv_fill);
    SyncAspectSettings(wos::hooks::IsMoviePlaying(wos::hooks::CurrentGuestSnapshot()));
    SaveAllSettingsToConfig();
  }

  {
    static constexpr const char* kFpsStyleValues[] = {"off", "fps", "fps_ms"};
    static constexpr const char* kFpsStyleLabels[] = {"OFF", "FPS ONLY", "FPS + MS"};
    const std::string cur = Video().fps_overlay.Get() ? Video().fps_style.Get() : "off";
    int idx = (cur == "off") ? 0 : (cur == "fps" ? 1 : 2);
    if (const int step = DrawChoiceRow("##d_fps", "FPS COUNTER STYLE", kFpsStyleLabels[idx],
                                       row_cursor, selected_row_, nav_delta_x, nav_confirm,
                                       is_focused,
                                       "Select whether to display frames per second and frame time.");
        step != 0) {
      idx = WrapIndex(idx, step, 3);
      (void)Video().fps_style.Set(std::string(kFpsStyleValues[idx]));
      (void)Video().fps_overlay.Set(idx != 0);
      g_setting_changed_this_frame = true;
      SaveAllSettingsToConfig();
    }
  }

  DrawNativeSection("RENDERING");
#if defined(WOS_ENABLE_NATIVE_RENDERER)
  const bool native_active = native_renderer::Enabled();
#else
  const bool native_active = false;
#endif
  if (native_active) {
    static constexpr double kNativeScaleValues[] = {0.5, 0.6, 0.7, 0.8, 0.9,
                                                    1.0, 1.25, 1.5, 0.0, 2.0};
    static constexpr const char* kNativeScaleLabels[] = {
        "50% (360P)",   "60% (432P)",  "70% (504P)",  "80% (576P)",
        "90% (648P)",   "100% (720P)", "125% (900P)", "150% (1080P)",
        "NATIVE (PANEL)", "200% (1440P)"};
    static constexpr int kNativeScaleCount = 10;
    const double current_scale = Video().render_scale.Get();
    int idx = 5;
    double best_diff = 1e9;
    for (int i = 0; i < kNativeScaleCount; ++i) {
      const double d = std::abs(current_scale - kNativeScaleValues[i]);
      if (d < best_diff) {
        best_diff = d;
        idx = i;
      }
    }
    const int step = DrawChoiceRow("##d_res", "RESOLUTION SCALE", kNativeScaleLabels[idx],
                                   row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                                   "Internal 3D rendering resolution.");
    if (step != 0) {
      idx = WrapIndex(idx, step, kNativeScaleCount);
      (void)Video().render_scale.Set(kNativeScaleValues[idx]);
#if defined(WOS_ENABLE_NATIVE_RENDERER)
      native_renderer::SyncSettings();
#endif
      g_setting_changed_this_frame = true;
      SaveAllSettingsToConfig();
    }
  } else {
    static constexpr const char* kScaleValues[] = {"1", "2", "3"};
    static constexpr const char* kScaleLabels[] = {"1X (720P)", "2X (1440P)", "3X (2160P)"};
    const std::string current = ReadSettingText("gpu.resolution_scale_x", "1");
    int idx = 0;
    for (int i = 0; i < 3; ++i) {
      if (current == kScaleValues[i]) {
        idx = i;
        break;
      }
    }
    const int step = DrawChoiceRow("##d_res", "INTERNAL RESOLUTION *", kScaleLabels[idx],
                                   row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                                   "Internal 3D rendering resolution; applies after relaunch.");
    if (step != 0) {
      idx = WrapIndex(idx, step, 3);
      (void)WriteSettingText("gpu.resolution_scale_x", kScaleValues[idx]);
      (void)WriteSettingText("gpu.resolution_scale_y", kScaleValues[idx]);
      g_setting_changed_this_frame = true;
      SaveAllSettingsToConfig();
      restart_needed_ = true;
    }
  }

  if (DrawNumericSettingRow("##d_refresh", "TITLE REFRESH RATE", "ui.video_mode_refresh_rate",
                            "%.0f HZ", 10.0, 24.0, 240.0, row_cursor, selected_row_, nav_delta_x,
                            nav_confirm, is_focused, "Target display refresh rate in hertz.") !=
      0) {
    SaveAllSettingsToConfig();
  }

  if (native_active) {
    MenuNoteF("RESOLUTION, ASPECT RATIO, FPS COUNTER & REFRESH RATE APPLY IMMEDIATELY.");
  } else {
    MenuNoteF("ASPECT RATIO, FPS COUNTER & REFRESH RATE APPLY IMMEDIATELY.");
    if (restart_needed_) {
      MenuWarn("* INTERNAL RESOLUTION CHANGES APPLY AFTER RELAUNCH (1X CLAMPED ON NON-SPARSE GPUS).");
    }
  }
}

void TouchOverlay::DrawGraphicsSection(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                       bool is_focused) {
#if defined(WOS_ENABLE_NATIVE_RENDERER)
  const bool native_active = native_renderer::Enabled();
#else
  const bool native_active = false;
#endif

  // --- Graphics presets: FAST / CONSOLE / HIGH (+ derived CUSTOM) ----------------------
  DrawNativeSection("PRESET");
  static constexpr const char* kPresetValues[] = {"fast", "console", "high"};
  static constexpr const char* kPresetLabels[] = {"FAST", "CONSOLE", "HIGH"};
  {
    const std::string stored_raw = ReadSettingText("wos.perf_preset", kPresetValues[0]);
    const std::string stored_norm(wos::NormalizePerfPreset(stored_raw));
    const bool legacy_name =
        stored_raw == "performance" || stored_raw == "balanced" || stored_raw == "quality";
    if (stored_norm != stored_raw) {
      (void)WriteSettingText("wos.perf_preset", stored_norm);
    }

    const std::string x_res_x = ReadSettingText("gpu.resolution_scale_x", "1");
    const std::string x_res_y = ReadSettingText("gpu.resolution_scale_y", "1");
    const std::string x_msaa2 = ReadSettingText("gpu.xenos.native_2x_msaa", "false");
    const std::string x_gamma = ReadSettingText("gpu.xenos.gamma_render_target_as_unorm16", "false");
    const std::string x_post = ReadSettingText("gpu.xenos.swap_post_effect", "none");
    const std::string x_aniso = ReadSettingText("gpu.anisotropic_override", "-1");
    const double n_scale = Video().render_scale.Get();
    const int n_msaa = Video().msaa.Get();
    const int n_aniso = std::clamp(Video().anisotropy.Get(), 0, 16);
    const std::string n_post = Video().host_aa.Get();

    auto live_matches = [&](int idx) {
      // Presets never modify resolution; match only quality/filtering/AA knobs.
      if (native_active) {
        if (idx == 0) {  // FAST
          return n_msaa == 0 && n_post == "off" && n_aniso == 1;
        }
        if (idx == 1) {  // CONSOLE
          return n_msaa == 0 && n_post == "off" && n_aniso == 4;
        }
        return n_msaa == 2 && n_post == "off" && n_aniso == 16;  // HIGH
      }
      if (idx == 0) {
        return x_msaa2 == "false" && x_gamma == "false" && x_post == "none" && x_aniso == "0";
      }
      if (idx == 1) {
        return x_msaa2 == "true" && x_gamma == "false" && x_post == "none" && x_aniso == "2";
      }
      return x_msaa2 == "true" && x_gamma == "true" && x_post == "fxaa" && x_aniso == "5";
    };

    auto apply_preset = [&](int idx, bool save_now) {
      (void)WriteSettingText("wos.perf_preset", kPresetValues[idx]);
      // Presets intentionally preserve the player's chosen internal resolution.
      if (native_active) {
        if (idx == 0) {  // FAST
          (void)Video().msaa.Set(0);
          (void)Video().host_aa.Set("off");
          (void)Video().anisotropy.Set(1);
#if defined(__ANDROID__)
          const int32_t prev_shadow = ReadStagedInt(Video().shadow_map_size);
          const bool prev_d32 = ReadStagedBool(Video().shadow_d32);
          const bool prev_r11 = ReadStagedBool(Video().hdr_r11g11b10);
          (void)Video().vrs_mode.Set(0);
          (void)Video().shadow_map_size.Set(1024);
          (void)Video().shadow_d32.Set(false);
          (void)Video().hdr_r11g11b10.Set(true);
          if (prev_shadow != 1024 || prev_d32 || !prev_r11)
            restart_needed_ = true;
#endif
        } else if (idx == 1) {  // CONSOLE (Xbox 360 baseline, mobile-friendly TBDR)
          (void)Video().msaa.Set(0);
          (void)Video().host_aa.Set("off");
          (void)Video().anisotropy.Set(4);
#if defined(__ANDROID__)
          const int32_t prev_shadow = ReadStagedInt(Video().shadow_map_size);
          const bool prev_d32 = ReadStagedBool(Video().shadow_d32);
          const bool prev_r11 = ReadStagedBool(Video().hdr_r11g11b10);
          (void)Video().vrs_mode.Set(0);
          (void)Video().shadow_map_size.Set(1024);
          (void)Video().shadow_d32.Set(false);
          (void)Video().hdr_r11g11b10.Set(true);
          if (prev_shadow != 1024 || prev_d32 || !prev_r11)
            restart_needed_ = true;
#endif
        } else {  // HIGH (opt-in MSAA / FXAA remain available in individual rows)
#if defined(__ANDROID__)
          (void)Video().msaa.Set(0);
#else
          (void)Video().msaa.Set(2);
#endif
          (void)Video().host_aa.Set("off");
          (void)Video().anisotropy.Set(16);
#if defined(__ANDROID__)
          const int32_t prev_shadow = ReadStagedInt(Video().shadow_map_size);
          const bool prev_d32 = ReadStagedBool(Video().shadow_d32);
          const bool prev_r11 = ReadStagedBool(Video().hdr_r11g11b10);
          (void)Video().vrs_mode.Set(0);
          (void)Video().shadow_map_size.Set(2048);
          (void)Video().shadow_d32.Set(false);
          (void)Video().hdr_r11g11b10.Set(true);
          if (prev_shadow != 2048 || prev_d32 || !prev_r11)
            restart_needed_ = true;
#endif
        }
#if defined(WOS_ENABLE_NATIVE_RENDERER)
        native_renderer::SyncSettings();
#endif
      } else {
        const std::string prev_msaa = ReadSettingText("gpu.xenos.native_2x_msaa", "false");
        const char* msaa = idx == 0 ? "false" : "true";
        const char* gamma = idx == 2 ? "true" : "false";
        const char* post = idx == 2 ? "fxaa" : "none";
        const char* aniso = idx == 0 ? "0" : (idx == 1 ? "2" : "5");
        (void)WriteSettingText("gpu.xenos.native_2x_msaa", msaa);
        (void)WriteSettingText("gpu.xenos.gamma_render_target_as_unorm16", gamma);
        (void)WriteSettingText("gpu.xenos.swap_post_effect", post);
        (void)WriteSettingText("gpu.anisotropic_override", aniso);
        if (ReadSettingText("gpu.xenos.native_2x_msaa", "false") != prev_msaa) {
          restart_needed_ = true;
        }
      }
      g_setting_changed_this_frame = true;
      if (save_now) {
        SaveAllSettingsToConfig();
      }
    };

    // Legacy configs (performance / balanced / quality): map the saved name to the new preset.
    // If the live values still equal the old preset definition, apply the mapped new preset once;
    // customised values are left untouched so the row honestly reports CUSTOM.
    if (legacy_name && !live_matches(0) && !live_matches(1) && !live_matches(2)) {
      int old_match = -1;
      if (stored_raw == "performance") {
        old_match = native_active
                        ? (std::abs(n_scale - 1.0) < 0.005 && n_msaa == 0 && n_post == "off" &&
                           n_aniso == 2)
                        : (x_res_x == "1" && x_res_y == "1" && x_msaa2 == "false" &&
                           x_gamma == "false" && x_aniso == "0");
      } else if (stored_raw == "balanced") {
        old_match = native_active ? (n_msaa == 0 && n_post == "fxaa" && n_aniso == 4)
                                  : (x_res_x == "1" && x_res_y == "1" && x_msaa2 == "false" &&
                                     x_gamma == "false" && x_aniso == "2");
      } else {
        old_match = native_active ? (n_msaa == 0 && n_post == "fxaa" && n_aniso == 8)
                                  : (x_res_x == "2" && x_res_y == "2" && x_msaa2 == "true" &&
                                     x_gamma == "true" && x_aniso == "3");
      }
      if (old_match) {
        const int mapped =
            stored_raw == "performance" ? 0 : (stored_raw == "balanced" ? 1 : 2);
        apply_preset(mapped, true);
      }
    }

    int matched = -1;
    for (int i = 0; i < 3; ++i) {
      if (live_matches(i)) {
        matched = i;
        break;
      }
    }
    const char* preset_label = matched >= 0 ? kPresetLabels[matched] : "CUSTOM";
    const int step = DrawChoiceRow(
        "##v_preset", "GRAPHICS PRESET", preset_label, row_cursor, selected_row_, nav_delta_x,
        nav_confirm, is_focused,
        "FAST: best FPS (no edge smoothing, low texture detail). CONSOLE: balanced FPS (no edge "
        "smoothing, medium texture clarity). HIGH: sharper look (2X smoothing, best texture "
        "clarity). Keeps your chosen resolution, FPS limit and driver.");
    if (step != 0) {
      const int next_idx = matched >= 0 ? WrapIndex(matched, step, 3) : (step > 0 ? 0 : 2);
      apply_preset(next_idx, true);
    }
  }

  DrawNativeSection("GPU DRIVER *");
  {
    const auto& cfg = wos::GpuDriverUi();
    const std::string active_label =
        cfg.current_id.empty()
            ? std::string("SYSTEM DEFAULT")
            : (cfg.current_label.empty() ? cfg.current_id : cfg.current_label);
    const std::vector<wos::GpuDriverInboxEntry> inbox = wos::ScanGpuDriverInbox();
    struct Choice {
      std::string token;
      std::string label;
    };
    std::vector<Choice> choices;
    choices.push_back({"system", "SYSTEM DEFAULT"});
    for (const auto& entry : inbox) {
      choices.push_back({entry.token, entry.label});
    }
    const std::string pending_token = wos::ReadGpuDriverRequest();
    const bool has_pending = !pending_token.empty();
    const std::string pending_label =
        has_pending ? wos::GpuDriverRequestLabel(pending_token) : active_label;
    const bool pending_matches_active =
        !has_pending || (pending_token == "system" && cfg.current_id.empty());

    // Verbose driver package instructions live in the bottom description strip instead of
    // pushing controls off-screen; only the restart warning stays inline when pending.
    std::string inbox_note;
    if (inbox.empty()) {
      inbox_note = "Drop a custom GPU driver .zip or folder into GPU Drivers/ beside game/.";
    } else {
      inbox_note = std::to_string(inbox.size()) + " selectable driver package" +
                   (inbox.size() == 1 ? "" : "s") + " found in GPU Drivers/.";
    }
    std::string active_desc = "GPU driver currently loaded by Vulkan. " + inbox_note;
    if (!cfg.current_id.empty()) {
      active_desc += " Custom driver active. System Default restores stock Vulkan on restart.";
    } else {
      active_desc += " System Default works on stock Vulkan (Adreno/Mali); custom drivers are optional.";
    }
    const std::string select_desc =
        "Choose a custom Vulkan driver package; applies on restart. " + inbox_note +
        " System Default works on stock Vulkan; custom drivers are optional.";

    DrawInfoRow("##gpu_active", "ACTIVE GPU DRIVER", active_label.c_str(), row_cursor,
                selected_row_, is_focused, active_desc.c_str());

    int current_idx = 0;
    if (has_pending) {
      for (size_t i = 0; i < choices.size(); ++i) {
        if (choices[i].token == pending_token) {
          current_idx = static_cast<int>(i);
          break;
        }
      }
    }
    std::string selection_label = pending_label;
    if (has_pending && !pending_matches_active) {
      selection_label += " (RESTART REQUIRED)";
    }
    const int step = DrawChoiceRow("##gpu_select", "DRIVER SELECTION *",
                                   selection_label.c_str(), row_cursor, selected_row_,
                                   nav_delta_x, nav_confirm, is_focused, select_desc.c_str());
    if (step != 0) {
      int next_idx = current_idx;
      if (!has_pending && !cfg.current_id.empty()) {
        next_idx = 0;  // active custom driver is not in the selectable list; start at System Default
      }
      next_idx = WrapIndex(next_idx, step, static_cast<int>(choices.size()));
      if (wos::WriteGpuDriverRequest(choices[next_idx].token)) {
        restart_needed_ = true;
      }
    }
    if (has_pending && !pending_matches_active) {
      MenuWarn("Restart required: close the game and press Play to apply the selected driver.");
    }
  }

  DrawNativeSection("RENDERER");
#if defined(WOS_ENABLE_NATIVE_RENDERER)
  {
    // WoS port: the renderer setting is restart-scoped, so Set() stages it and leaves the
    // active value until relaunch. Get() returns the active layer, which made the row snap
    // back to the old backend after a tap; GetText() renders the staged value.
    const std::string cur_renderer = Video().renderer.GetText();
    int r_idx = cur_renderer == "xenos_fallback" ? 1 : 0;
    const bool pending_restart = (r_idx == 0) != native_active;
    const char* r_label = (r_idx == 0)
                              ? (pending_restart ? "NATIVE VULKAN (APPLIES ON RESTART)"
                                                 : "NATIVE VULKAN (FAST)")
                              : (pending_restart ? "XENOS (APPLIES ON RESTART)" : "XENOS (COMPAT)");
    if (const int step = DrawChoiceRow("##v_renderer", "RENDERER *", r_label, row_cursor,
                                       selected_row_, nav_delta_x, nav_confirm, is_focused,
                                       "Graphics backend used for rendering; applies on restart.");
        step != 0) {
      r_idx = WrapIndex(r_idx, step, 2);
      const char* next_val = r_idx == 0 ? "native_vulkan" : "xenos_fallback";
      (void)Video().renderer.Set(next_val);
      SaveAllSettingsToConfig();
      restart_needed_ = true;
    }
  }
#endif

  DrawNativeSection("ANTI-ALIASING & FILTERING");
  if (native_active) {
    static constexpr int32_t kMsaaValues[] = {0, 2, 4};
    static constexpr const char* kMsaaLabels[] = {"OFF", "2X", "4X"};
    const int32_t cur_msaa = Video().msaa.Get();
    int msaa_idx = cur_msaa == 4 ? 2 : (cur_msaa == 2 ? 1 : 0);
    if (const int step = DrawChoiceRow("##v_native_msaa", "EDGE SMOOTHING (MSAA)",
                                       kMsaaLabels[msaa_idx], row_cursor, selected_row_,
                                       nav_delta_x, nav_confirm, is_focused,
                                       "Smooths jagged edges on buildings and suits. OFF gives "
                                       "the biggest FPS boost on phones.");
        step != 0) {
      msaa_idx = WrapIndex(msaa_idx, step, 3);
      (void)Video().msaa.Set(kMsaaValues[msaa_idx]);
#if defined(WOS_ENABLE_NATIVE_RENDERER)
      native_renderer::SyncSettings();
#endif
      SaveAllSettingsToConfig();
    }

    if (Video().host_aa.Get() == "taa") {
      (void)Video().host_aa.Set("fxaa");
    }
    static constexpr const char* kFxaaNativeValues[] = {"off", "fxaa"};
    static constexpr const char* kFxaaNativeLabels[] = {"OFF", "FXAA"};
    if (DrawChoiceSettingRow("##v_native_taa", "SOFT EDGE FILTER (FXAA)", "wos.host_aa",
                             kFxaaNativeValues, kFxaaNativeLabels, 2, row_cursor, selected_row_,
                             nav_delta_x, nav_confirm, is_focused,
                             "Light blur filter to hide jagged lines. Turn OFF for higher FPS "
                             "and a crisper image.") != 0) {
#if defined(WOS_ENABLE_NATIVE_RENDERER)
      native_renderer::SyncSettings();
#endif
      SaveAllSettingsToConfig();
    }

    static constexpr int32_t kNativeAnisoValues[] = {0, 1, 2, 4, 8, 16};
    static constexpr const char* kNativeAnisoLabels[] = {"AUTO", "OFF", "2X", "4X", "8X", "16X"};
    const int32_t cur_aniso = Video().anisotropy.Get();
    int aniso_idx = 0;
    for (int i = 0; i < 6; ++i) {
      if (kNativeAnisoValues[i] == cur_aniso) {
        aniso_idx = i;
        break;
      }
    }
    if (const int step = DrawChoiceRow("##v_native_aniso", "TEXTURE CLARITY",
                                       kNativeAnisoLabels[aniso_idx], row_cursor, selected_row_,
                                       nav_delta_x, nav_confirm, is_focused,
                                       "Keeps roads and walls sharp when viewed from a distance. "
                                       "Higher values look cleaner with very small FPS cost.");
        step != 0) {
      aniso_idx = WrapIndex(aniso_idx, step, 6);
      (void)Video().anisotropy.Set(kNativeAnisoValues[aniso_idx]);
#if defined(WOS_ENABLE_NATIVE_RENDERER)
      native_renderer::SyncSettings();
#endif
      SaveAllSettingsToConfig();
    }
  } else {
    if (DrawToggleSettingRow("##v_msaa", "NATIVE 2X MSAA *", "gpu.xenos.native_2x_msaa", true,
                             row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                             "Enable 2x multisampling in the emulated GPU; applies on restart.") != 0) {
      restart_needed_ = true;
    }

    static constexpr const char* kFxaaValues[] = {"none", "fxaa", "fxaa_extreme"};
    static constexpr const char* kFxaaLabels[] = {"OFF", "FXAA", "FXAA+"};
    (void)DrawChoiceSettingRow("##v_fxaa", "POST-PROCESS AA", "gpu.xenos.swap_post_effect",
                               kFxaaValues, kFxaaLabels, 3, row_cursor, selected_row_, nav_delta_x,
                               nav_confirm, is_focused,
                               "Screen-space anti-aliasing filter.");

    static constexpr const char* kAnisoValues[] = {"-1", "0", "2", "3", "4", "5"};
    static constexpr const char* kAnisoLabels[] = {"AUTO", "OFF", "2X", "4X", "8X", "16X"};
    (void)DrawChoiceSettingRow("##v_aniso", "ANISOTROPIC FILTERING", "gpu.anisotropic_override",
                               kAnisoValues, kAnisoLabels, 6, row_cursor, selected_row_,
                               nav_delta_x, nav_confirm, is_focused,
                               "Texture filtering quality for angled surfaces.");

    if (DrawToggleSettingRow("##v_unorm16", "16-BIT GAMMA TARGET *",
                             "gpu.xenos.gamma_render_target_as_unorm16", true, row_cursor,
                             selected_row_, nav_delta_x, nav_confirm, is_focused,
                             "Use a 16-bit render target format; applies on restart.") != 0) {
      restart_needed_ = true;
    }
  }

  if (native_active) {
    DrawNativeSection("ADVANCED");
    static constexpr int32_t kShadowResValues[] = {0, 1024, 2048, 4096};
    static constexpr const char* kShadowResLabels[] = {"AUTO", "LOW (1024)", "MED (2048)",
                                                       "HIGH (4096)"};
    // All three settings below are kRequiresRestart: read GetText() (staged value), not Get()
    // (boot-time active value), otherwise tapping them snaps the UI right back to the old value.
    const int32_t cur_shadow = ReadStagedInt(Video().shadow_map_size);
    const bool cur_shadow_d32 = ReadStagedBool(Video().shadow_d32);
    const bool cur_hdr_r11 = ReadStagedBool(Video().hdr_r11g11b10);
    int sh_idx = 0;
    for (int i = 0; i < 4; ++i) {
      if (kShadowResValues[i] == cur_shadow) {
        sh_idx = i;
        break;
      }
    }
    if (const int step = DrawChoiceRow("##v_shadow_res", "SHADOW QUALITY *",
                                       kShadowResLabels[sh_idx], row_cursor, selected_row_,
                                       nav_delta_x, nav_confirm, is_focused,
                                       "How sharp shadows look. Lower = higher FPS, Higher = "
                                       "cleaner shadows. Applies after restart.");
        step != 0) {
      sh_idx = WrapIndex(sh_idx, step, 4);
      (void)Video().shadow_map_size.Set(kShadowResValues[sh_idx]);
      restart_needed_ = true;
      SaveAllSettingsToConfig();
    }

    if (DrawToggleRow("##v_shadow_d32", "SMOOTHER SHADOWS *", cur_shadow_d32,
                      row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                      "Reduces jagged or flickering shadow lines on buildings. Slightly slower "
                      "on older phones. Applies after restart.")) {
      (void)Video().shadow_d32.Set(!cur_shadow_d32);
      restart_needed_ = true;
      SaveAllSettingsToConfig();
    }

    if (DrawToggleRow("##v_hdr_r11g11b10", "FAST HDR LIGHTING *",
                      cur_hdr_r11, row_cursor, selected_row_, nav_delta_x,
                      nav_confirm, is_focused,
                      "Uses half the memory for lighting to boost FPS with nearly the same look. "
                      "Turn OFF if colors look weird. Applies after restart.")) {
      (void)Video().hdr_r11g11b10.Set(!cur_hdr_r11);
      restart_needed_ = true;
      SaveAllSettingsToConfig();
    }

    if (cur_shadow != Video().shadow_map_size.Get() ||
        cur_shadow_d32 != Video().shadow_d32.Get() ||
        cur_hdr_r11 != Video().hdr_r11g11b10.Get()) {
      MenuWarn("Restart required to apply changes marked *.");
    }

    static constexpr int32_t kVrsValues[] = {0, 1, 2, 3};
    static constexpr const char* kVrsLabels[] = {"OFF", "EFFECTS", "BALANCED", "FAST"};
    const int32_t cur_vrs = std::clamp(Video().vrs_mode.Get(), 0, 3);
    if (const int step = DrawChoiceRow("##v_vrs", "DYNAMIC SHADING (VRS)", kVrsLabels[cur_vrs],
                                       row_cursor, selected_row_, nav_delta_x, nav_confirm,
                                       is_focused,
                                       "Lowers detail in fast/glowing areas for extra FPS. Turn "
                                       "OFF if glowing lights or icons look blocky.");
        step != 0) {
      const int next_vrs = WrapIndex(cur_vrs, step, 4);
      (void)Video().vrs_mode.Set(kVrsValues[next_vrs]);
#if defined(WOS_ENABLE_NATIVE_RENDERER)
      native_renderer::SyncSettings();
#endif
      SaveAllSettingsToConfig();
    }

    static constexpr int32_t kPipValues[] = {25, 50, 75, 100};
    static constexpr const char* kPipLabels[] = {"25%", "50%", "75%", "100%"};
    const int32_t cur_pip = Video().pip_scale.Get();
    int pip_idx = 1;
    for (int i = 0; i < 4; ++i) {
      if (kPipValues[i] == cur_pip) {
        pip_idx = i;
        break;
      }
    }
    if (const int step = DrawChoiceRow("##v_pip_scale", "SECONDARY VIEW QUALITY",
                                       kPipLabels[pip_idx], row_cursor, selected_row_,
                                       nav_delta_x, nav_confirm, is_focused,
                                       "Sharpness of extra views like mirrors or mini-screens. "
                                       "Lower gives higher FPS.");
        step != 0) {
      pip_idx = WrapIndex(pip_idx, step, 4);
      (void)Video().pip_scale.Set(kPipValues[pip_idx]);
#if defined(WOS_ENABLE_NATIVE_RENDERER)
      native_renderer::SyncSettings();
#endif
      SaveAllSettingsToConfig();
    }

    if (DrawToggleRow("##v_mblur", "MOTION BLUR", Video().motion_blur.Get(), row_cursor,
                      selected_row_, nav_delta_x, nav_confirm, is_focused,
                      "Soft blur while swinging or turning fast. Turn OFF for a sharper image.")) {
      (void)Video().motion_blur.Set(!Video().motion_blur.Get());
#if defined(WOS_ENABLE_NATIVE_RENDERER)
      native_renderer::SyncSettings();
#endif
      SaveAllSettingsToConfig();
    }

#if defined(WOS_ENABLE_NATIVE_RENDERER)
    const bool fg_available = native_renderer::FrameGenAvailable();
#else
    const bool fg_available = false;
#endif
    static constexpr const char* kFgValues[] = {"off", "2x"};
    static constexpr const char* kFgLabels[] = {"OFF", "2X"};
    const std::string cur_fg = Video().frame_gen.Get();
    int fg_idx = (cur_fg == "2x") ? 1 : 0;
    if (!fg_available) {
      ImGui::BeginDisabled(true);
      (void)DrawChoiceRow("##v_frame_gen", "FRAME GEN", "UNSUPPORTED", row_cursor, selected_row_,
                          0, false, false,
                          "2X Frame Generation could not initialize on this GPU driver.");
      ImGui::EndDisabled();
    } else if (const int step = DrawChoiceRow(
                   "##v_frame_gen", "FRAME GEN", kFgLabels[fg_idx], row_cursor, selected_row_,
                   nav_delta_x, nav_confirm, is_focused,
                   "Generates an intermediate frame for smoother 2X motion using ZeroFG (Vulkan "
                   "1.3) or Win-FG (Vulkan 1.1/1.2). Forces FIFO pacing and adds ~1 frame of "
                   "latency. Auto-bypasses in menus, loading, and below 22 FPS.");
               step != 0) {
      fg_idx = WrapIndex(fg_idx, step, 2);
      (void)Video().frame_gen.Set(kFgValues[fg_idx]);
#if defined(WOS_ENABLE_NATIVE_RENDERER)
      native_renderer::SyncSettings();
#endif
      SaveAllSettingsToConfig();
    }
    if (fg_available && cur_fg == "2x") {
      static constexpr const char* kFgQualValues[] = {"fast", "balanced", "quality"};
      static constexpr const char* kFgQualLabels[] = {"FAST", "BALANCED", "QUALITY"};
      const std::string cur_q = Video().fg_quality.Get();
      int q_idx = (cur_q == "fast") ? 0 : (cur_q == "quality" ? 2 : 1);
      if (const int step = DrawChoiceRow(
              "##v_fg_quality", "FG QUALITY", kFgQualLabels[q_idx], row_cursor, selected_row_,
              nav_delta_x, nav_confirm, is_focused,
              "ZeroFG interpolation engine: BALANCED (Zero Light layered, stops swinging ghosting), "
              "QUALITY (full Zero layered, heavier GPU cost), or FAST (ReallyZero dense flow).");
          step != 0) {
        q_idx = WrapIndex(q_idx, step, 3);
        (void)Video().fg_quality.Set(kFgQualValues[q_idx]);
#if defined(WOS_ENABLE_NATIVE_RENDERER)
        native_renderer::SyncSettings();
#endif
        SaveAllSettingsToConfig();
      }
    }
  }

  DrawNativeSection("FRAME PACING");
  if (DrawToggleSettingRow("##v_vsync", "VSYNC", "gpu.vsync", false, row_cursor, selected_row_,
                           nav_delta_x, nav_confirm, is_focused,
                           "Synchronize presentation with display refresh.") != 0) {
#if defined(WOS_ENABLE_NATIVE_RENDERER)
    native_renderer::SyncSettings();
#endif
    SaveAllSettingsToConfig();
  }
  if (!native_active) {
    DrawToggleSettingRow("##v_mailbox", "MAILBOX PRESENT", "gpu.vulkan.allow_present_mode_mailbox",
                         false, row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                         "Use low-latency mailbox presentation when available.");
  }
  static constexpr const char* kFpsLimitValues[] = {"0", "30", "45", "60", "90", "120"};
  static constexpr const char* kFpsLimitLabels[] = {"MAX", "30 FPS", "45 FPS",
                                                    "60 FPS", "90 FPS", "120 FPS"};
  if (DrawChoiceSettingRow("##v_limit", "FPS LIMIT", "gpu.frame_limit", kFpsLimitValues,
                           kFpsLimitLabels, 6, row_cursor, selected_row_, nav_delta_x,
                           nav_confirm, is_focused, "Maximum frame rate target.") != 0) {
#if defined(WOS_ENABLE_NATIVE_RENDERER)
    native_renderer::SyncSettings();
#endif
    SaveAllSettingsToConfig();
  }

  if (!native_active) {
    DrawNativeSection("XENOS PIPELINE");
    DrawToggleSettingRow("##v_async", "ASYNC SHADER COMPILE",
                         "gpu.xenos.async_shader_compilation", true, row_cursor, selected_row_,
                         nav_delta_x, nav_confirm, is_focused,
                         "Compile shaders on background threads.");
    DrawToggleSettingRow("##v_occl", "OCCLUSION QUERIES", "gpu.xenos.occlusion_query_enable", true,
                         row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                         "Allow GPU occlusion tests.");
    DrawToggleSettingRow("##v_page", "REFRESH GPU PAGES", "gpu.xenos.clear_memory_page_state", true,
                         row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                         "Clear page state each frame for accuracy.");
    DrawToggleSettingRow("##v_dither", "SWAPCHAIN DITHERING", "gpu.xenos.present_dither", false,
                         row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                         "Dither the final image to reduce banding.");
    MenuNoteF("POST-AA, ANISO, VSYNC, MAILBOX, FPS LIMIT & PIPELINE FLAGS APPLY LIVE.");
  } else {
    MenuNoteF("PRESET, MSAA, POST-AA, ANISO, VSYNC & FPS LIMIT APPLY LIVE.");
  }
  if (restart_needed_) {
    MenuWarn("* RENDERER CHANGES APPLY ON NEXT LAUNCH.");
  }
}

void TouchOverlay::DrawAudioSection(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                    bool is_focused) {
  DrawNativeSection("OUTPUT");
  if (DrawToggleSettingRow("##au_mute", "MUTE ALL AUDIO", "apu.mute", false, row_cursor,
                           selected_row_, nav_delta_x, nav_confirm, is_focused,
                           "Mute all game audio output.") != 0) {
    SaveAllSettingsToConfig();
  }
  (void)DrawNumericSettingRow("##au_gain", "MASTER GAIN", "apu.gain", "%.2fX", 0.05, 0.0, 4.0,
                              row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                              "Overall output volume multiplier.");
  DrawToggleSettingRow("##au_unfocused", "MUTE WHEN UNFOCUSED", "apu.mute_unfocused", false,
                       row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                       "Mute audio while the app is in the background.");
  (void)DrawNumericSettingRow("##au_peak", "PEAK SILENCE THRESHOLD", "apu.peak_limit", "%.2f", 0.25,
                              0.0, 8.0, row_cursor, selected_row_, nav_delta_x, nav_confirm,
                              is_focused, "Peak level below which audio is considered silent.");

  DrawNativeSection("SURROUND MIX");
  (void)DrawNumericSettingRow("##au_center", "CENTER CHANNEL", "apu.center", "%.2f", 0.05, 0.0, 2.0,
                              row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                              "Center channel output level.");
  (void)DrawNumericSettingRow("##au_surround", "SURROUND CHANNELS", "apu.surround", "%.2f", 0.05,
                              0.0, 2.0, row_cursor, selected_row_, nav_delta_x, nav_confirm,
                              is_focused, "Surround channel output level.");
  (void)DrawNumericSettingRow("##au_lfe", "LFE CHANNEL", "apu.lfe", "%.2f", 0.05, 0.0, 2.0,
                              row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                              "Low-frequency effects channel output level.");
  if (DrawToggleSettingRow("##au_stereo", "FORCE STEREO OUTPUT *",
                           "apu.force_stereo", false, row_cursor, selected_row_, nav_delta_x,
                           nav_confirm, is_focused,
                           "Mix all channels down to stereo; applies on restart.") != 0) {
    SaveAllSettingsToConfig();
    restart_needed_ = true;
  }
}

void TouchOverlay::DrawControlsSection(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                       bool is_focused) {
  TouchSettings& settings = Settings();
  DrawNativeSection("TOUCH CONTROLS");
  const bool enabled = settings.enabled.Get();
  if (DrawToggleRow("##t_en", "ON-SCREEN TOUCH CONTROLS", enabled, row_cursor, selected_row_,
                    nav_delta_x, nav_confirm, is_focused,
                    "Show the on-screen touch controller during gameplay.")) {
    (void)settings.enabled.Set(!enabled);
    g_setting_changed_this_frame = true;
  }
  if (DrawActionRow("##t_edit", "CUSTOMIZE LAYOUT", "OPEN", row_cursor, selected_row_, nav_delta_x,
                    nav_confirm, is_focused,
                    "Open the layout editor to move and resize touch controls.")) {
    (void)settings.enabled.Set(true);
    (void)settings.edit_mode.Set(true);
  }
  {
    const StickMode cur_mode = ParseStickMode(settings.stick_mode.Get());
    static const char* kModeLabels[3] = {"AUTO (ON TOUCH)", "ALWAYS FAINT", "FIXED"};
    static const char* kModeValues[3] = {"auto", "faint", "fixed"};
    int idx = static_cast<int>(cur_mode);
    if (const int step = DrawChoiceRow("##t_stickmode", "LEFT STICK VISIBILITY", kModeLabels[idx],
                                       row_cursor, selected_row_, nav_delta_x, nav_confirm,
                                       is_focused, "When the on-screen left stick is shown.");
        step != 0) {
      idx = WrapIndex(idx, step, 3);
      (void)settings.stick_mode.Set(std::string(kModeValues[idx]));
      g_setting_changed_this_frame = true;
    }
  }
  {
    const double sens = settings.camera_sensitivity.Get();
    double next = sens;
    if (DrawSliderRow("##t_cam", "CAMERA SWIPE SENSITIVITY", sens, 0.50, 4.00, 0.25, "%.2fX", 1.0,
                      row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                      "Camera turn speed when swiping on touch.", &next)) {
      (void)settings.camera_sensitivity.Set(static_cast<float>(next));
      g_setting_changed_this_frame = true;
    }
  }
  const bool inv_y = settings.invert_camera_y.Get();
  if (DrawToggleRow("##t_invy", "INVERT CAMERA Y", inv_y, row_cursor, selected_row_, nav_delta_x,
                    nav_confirm, is_focused, "Reverse vertical camera movement.")) {
    (void)settings.invert_camera_y.Set(!inv_y);
    g_setting_changed_this_frame = true;
  }
  const bool idle_dim = settings.idle_dimming.Get();
  if (DrawToggleRow("##t_idledim", "SMART IDLE DIMMING", idle_dim, row_cursor, selected_row_,
                    nav_delta_x, nav_confirm, is_focused,
                    "Dim touch controls automatically when idle.")) {
    (void)settings.idle_dimming.Set(!idle_dim);
    g_setting_changed_this_frame = true;
  }
  {
    static constexpr int32_t kAutoHideValues[] = {0, 3, 5, 7, 10, 15};
    static constexpr const char* kAutoHideLabels[] = {"OFF", "3S", "5S", "7S", "10S", "15S"};
    const int32_t cur_sec = settings.auto_hide_seconds.Get();
    int idx = 3;  // Default 7s
    int best_diff = 999;
    for (int i = 0; i < 6; ++i) {
      const int d = std::abs(cur_sec - kAutoHideValues[i]);
      if (d < best_diff) {
        best_diff = d;
        idx = i;
      }
    }
    if (const int step = DrawChoiceRow("##t_autohide", "AUTO-HIDE IDLE CONTROLS",
                                       kAutoHideLabels[idx], row_cursor, selected_row_,
                                       nav_delta_x, nav_confirm, is_focused,
                                       "Time before touch controls fade while idle.");
        step != 0) {
      idx = WrapIndex(idx, step, 6);
      (void)settings.auto_hide_seconds.Set(kAutoHideValues[idx]);
      controls_.SetAutoHideSeconds(kAutoHideValues[idx]);
      g_setting_changed_this_frame = true;
    }
  }
  const bool swing_assist = settings.swing_boost_assist.Get();
  if (DrawToggleRow("##t_swingassist", "SWING BOOST ASSIST", swing_assist, row_cursor,
                    selected_row_, nav_delta_x, nav_confirm, is_focused,
                    "Assistive boost while web-swinging.")) {
    (void)settings.swing_boost_assist.Set(!swing_assist);
    controls_.SetSwingBoostAssist(!swing_assist);
    g_setting_changed_this_frame = true;
  }
  const bool haptics = settings.haptics.Get();
  if (DrawToggleRow("##t_hapt", "HAPTICS", haptics, row_cursor, selected_row_, nav_delta_x,
                    nav_confirm, is_focused, "Vibrate the device on touch control input.")) {
    (void)settings.haptics.Set(!haptics);
    g_setting_changed_this_frame = true;
  }
  {
    const double opacity = settings.opacity.Get();
    double next = opacity;
    if (DrawSliderRow("##t_op", "GLOBAL OPACITY", opacity, 0.15, 1.0, 0.05, "%.0f%%", 100.0,
                      row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                      "Opacity of all touch controls.", &next)) {
      (void)settings.opacity.Set(static_cast<float>(next));
      g_setting_changed_this_frame = true;
    }
  }
  {
    const double scale = settings.scale.Get();
    double next = scale;
    if (DrawSliderRow("##t_sc", "GLOBAL CONTROL SIZE", scale, 0.55, 2.0, 0.05, "%.2fX", 1.0,
                      row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                      "Scale of all touch controls.", &next)) {
      (void)settings.scale.Set(static_cast<float>(next));
      g_setting_changed_this_frame = true;
    }
  }
  {
    const double dz = settings.deadzone.Get();
    double next = dz;
    if (DrawSliderRow("##t_dz", "LEFT STICK DEADZONE", dz, 0.02, 0.40, 0.02, "%.2f", 1.0,
                      row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                      "Ignore small movements near stick center.", &next)) {
      (void)settings.deadzone.Set(static_cast<float>(next));
      g_setting_changed_this_frame = true;
    }
  }
  {
    const bool smart = settings.smart_morph.Get();
    if (DrawToggleRow("##t_smart", "SMART CONTEXT ICONS", smart, row_cursor, selected_row_,
                      nav_delta_x, nav_confirm, is_focused,
                      "Morph icons, hold rings, and cues from unlocked upgrades.")) {
      (void)settings.smart_morph.Set(!smart);
      g_setting_changed_this_frame = true;
    }
    const bool dz_comp = settings.deadzone_compensate.Get();
    if (DrawToggleRow("##t_dzcomp", "STICK DEADZONE PRE-COMP", dz_comp, row_cursor, selected_row_,
                      nav_delta_x, nav_confirm, is_focused,
                      "Remove the game's hidden 21% Xbox 360 stick deadzone for touch.")) {
      (void)settings.deadzone_compensate.Set(!dz_comp);
      g_setting_changed_this_frame = true;
    }
    const StickCurve curve = ParseStickCurve(settings.stick_curve.Get());
    static const char* kCurveLabels[3] = {"LINEAR", "BALANCED", "PRECISE"};
    static const char* kCurveValues[3] = {"linear", "balanced", "precise"};
    int cidx = static_cast<int>(curve);
    if (const int step = DrawChoiceRow("##t_curve", "LEFT STICK CURVE", kCurveLabels[cidx],
                                       row_cursor, selected_row_, nav_delta_x, nav_confirm,
                                       is_focused, "Response curve for touch movement.");
        step != 0) {
      cidx = WrapIndex(cidx, step, 3);
      (void)settings.stick_curve.Set(std::string(kCurveValues[cidx]));
      g_setting_changed_this_frame = true;
    }
    const double sw_sens = settings.swing_camera_sensitivity.Get();
    double sw_next = sw_sens;
    if (DrawSliderRow("##t_swcam", "SWING CAMERA SENSITIVITY", sw_sens, 0.50, 2.00, 0.10, "%.2fX",
                      1.0, row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                      "Camera speed while web-swinging.", &sw_next)) {
      (void)settings.swing_camera_sensitivity.Set(static_cast<float>(sw_next));
      g_setting_changed_this_frame = true;
    }
    const bool dt_rec = settings.double_tap_recenter.Get();
    if (DrawToggleRow("##t_dtrec", "DOUBLE-TAP RECENTER CAM", dt_rec, row_cursor, selected_row_,
                      nav_delta_x, nav_confirm, is_focused,
                      "Double-tap open camera area to center the camera (R3).")) {
      (void)settings.double_tap_recenter.Set(!dt_rec);
      g_setting_changed_this_frame = true;
    }
    const bool qte_hi = settings.qte_assist_highlight.Get();
    if (DrawToggleRow("##t_qtehi", "QTE HIGHLIGHT PULSE", qte_hi, row_cursor, selected_row_,
                      nav_delta_x, nav_confirm, is_focused,
                      "Enlarge and pulse active QTE prompts.")) {
      (void)settings.qte_assist_highlight.Set(!qte_hi);
      g_setting_changed_this_frame = true;
    }
    const bool qte_ch = settings.qte_chord_button.Get();
    if (DrawToggleRow("##t_qtech", "QTE CHORD BRIDGE", qte_ch, row_cursor, selected_row_,
                      nav_delta_x, nav_confirm, is_focused,
                      "Show one-thumb bridge for simultaneous 2-button QTEs.")) {
      (void)settings.qte_chord_button.Set(!qte_ch);
      g_setting_changed_this_frame = true;
    }
    const bool qte_st = settings.qte_stick_assist.Get();
    if (DrawToggleRow("##t_qtest", "QTE STICK ROTATE ASSIST", qte_st, row_cursor, selected_row_,
                      nav_delta_x, nav_confirm, is_focused,
                      "Forgiving circular drag for CW/CCW stick-rotate QTEs.")) {
      (void)settings.qte_stick_assist.Set(!qte_st);
      g_setting_changed_this_frame = true;
    }
    const bool sp_wh = settings.special_wheel.Get();
    if (DrawToggleRow("##t_spwh", "SPECIAL ATTACK WHEEL", sp_wh, row_cursor, selected_row_,
                      nav_delta_x, nav_confirm, is_focused,
                      "One-thumb radial wheel for unlocked Special Attacks.")) {
      (void)settings.special_wheel.Set(!sp_wh);
      g_setting_changed_this_frame = true;
    }
    const IconTheme theme = ParseIconTheme(settings.icon_theme.Get());
    static const char* kThemeLabels[3] = {"AUTO (SUIT)", "CLASSIC (BLUE)", "SYMBIOTE (RED)"};
    static const char* kThemeValues[3] = {"auto_suit", "classic", "symbiote"};
    int tidx = static_cast<int>(theme);
    if (const int step = DrawChoiceRow("##t_theme", "ICON PACK THEME", kThemeLabels[tidx],
                                       row_cursor, selected_row_, nav_delta_x, nav_confirm,
                                       is_focused, "Match icons to active suit or lock one style.");
        step != 0) {
      tidx = WrapIndex(tidx, step, 3);
      (void)settings.icon_theme.Set(std::string(kThemeValues[tidx]));
      g_setting_changed_this_frame = true;
    }
  }

  DrawNativeSection("CONTROLLER");
  (void)DrawNumericSettingRow("##t_hid_l", "GUEST LEFT STICK DEADZONE",
                              "hid.left_stick_deadzone", "%.2f", 0.02, 0.0, 0.99, row_cursor,
                              selected_row_, nav_delta_x, nav_confirm, is_focused,
                              "Deadzone used by the game's controller input.");
  (void)DrawNumericSettingRow("##t_hid_r", "GUEST RIGHT STICK DEADZONE",
                              "hid.right_stick_deadzone", "%.2f", 0.02, 0.0, 0.99, row_cursor,
                              selected_row_, nav_delta_x, nav_confirm, is_focused,
                              "Deadzone used by the game's camera input.");
}

void TouchOverlay::DrawTweaksSection(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                     bool is_focused) {
  DrawNativeSection("TIMING");
  (void)DrawNumericSettingRow("##tw_vblank", "XENOS VBLANK RATE", "gpu.vblank_rate",
                              "%.0f HZ", 30.0, 0.0, 240.0, row_cursor, selected_row_, nav_delta_x,
                              nav_confirm, is_focused, "Emulated vertical blank rate in hertz.");

  bool diagnostics = Video().developer_diagnostics.Get();
  if (DrawToggleRow("##tw_diag", "DEVELOPER DIAGNOSTICS", diagnostics, row_cursor, selected_row_,
                    nav_delta_x, nav_confirm, is_focused,
                    "Show internal game state and cache diagnostics.")) {
    diagnostics = !diagnostics;
    (void)Video().developer_diagnostics.Set(diagnostics);
    g_setting_changed_this_frame = true;
  }

  // Everything below is engineering state: it is meaningless to a player, so it only exists while
  // the switch above is on.
  if (!diagnostics) {
    return;
  }

  const wos::hooks::GuestSnapshot snap = wos::hooks::CurrentGuestSnapshot();
  DrawNativeSection("GUEST STATE");
  if (snap.memory_ready) {
    MenuNoteF("MODE %s   FRONT END %u   ACTIVE %s   DIALOG %s",
              wos::hooks::GameUiModeName(wos::hooks::CurrentGameUiMode()), snap.frontend_state,
              snap.frontend_active != 0 ? "YES" : "NO", snap.dialog_visible ? "YES" : "NO");
    MenuNoteF("GAME LOAD %u   MISSION %u   SUB %u   WORLD READY %s", snap.game_load_state,
              snap.game_mission_state, snap.game_sub_state,
              snap.world_ready_byte != 0 ? "YES" : "NO");
    MenuNoteF("CURTAIN FLAG A %u   FLAG B %u   LOAD MASK 0x%X",
              static_cast<unsigned>(snap.fe_load_flag_a),
              static_cast<unsigned>(snap.fe_load_flag_b), snap.fe_load_mask);
    MenuNoteF("BUSY WORLD NODES %u   MOVIE %s", snap.world_busy_nodes,
              wos::hooks::IsMoviePlaying(snap) ? "PLAYING" : "IDLE");
  } else {
    MenuNoteF("GUEST MEMORY: NOT MAPPED YET");
  }

  DrawNativeSection("CACHE");
  const std::filesystem::path cache = REX_PATHS().cache_root.Get();
  MenuNoteF("SHADER CACHE ROOT:");
  MenuParagraphF("%s", cache.empty() ? "(disabled: pipelines recompile every launch)"
                                     : cache.string().c_str());
}

void TouchOverlay::DrawModsSection(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                   bool is_focused) {
  DrawNativeSection("MODS");
  const std::filesystem::path app_root = REX_PATHS().config_file.Get().parent_path();
  const std::filesystem::path mods_root = app_root / "mods";
  std::error_code ec;
  std::vector<std::string> found;
  if (std::filesystem::is_directory(mods_root, ec)) {
    for (const auto& entry : std::filesystem::directory_iterator(mods_root, ec)) {
      if (entry.is_directory(ec) || entry.is_regular_file(ec)) {
        found.push_back(entry.path().filename().string());
      }
    }
  }
  std::sort(found.begin(), found.end());
  if (found.empty()) {
    MenuNoteF("NO MODS FOUND.");
    MenuParagraphF(
        "Drop mod folders into the mods directory next to the configuration file; they are listed "
        "here after a rescan.");
  } else {
    for (size_t i = 0; i < found.size() && i < 16; ++i) {
      const std::string id = "##m_row" + std::to_string(i);
      DrawInfoRow(id.c_str(), found[i].c_str(), "PRESENT", row_cursor, selected_row_, is_focused,
                  "Installed mod file or folder.");
    }
  }
  MenuNoteF("Mods live in the mods folder next to the configuration file.");
}

void TouchOverlay::DrawExitSection(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                   bool is_focused) {
  const int64_t now = ControlState::NowMs();
  const bool restart_armed = exit_confirm_ == 1 && now < exit_confirm_deadline_ms_;
  const bool quit_armed = exit_confirm_ == 2 && now < exit_confirm_deadline_ms_;

  DrawNativeSection("SESSION");
  if (DrawActionRow("##x_resume", "CLOSE OPTIONS MENU", "CLOSE", row_cursor, selected_row_,
                    nav_delta_x, nav_confirm, is_focused,
                    "Close this menu and return to the game.")) {
    close_requested_ = true;
  }

  DrawNativeSection("APPLICATION");
  if (DrawActionRow("##x_restart", "RESTART APPLICATION",
                    restart_armed ? "PRESS AGAIN" : "RESTART", row_cursor, selected_row_,
                    nav_delta_x, nav_confirm, is_focused,
                    "Restart the application after a second press within four seconds.")) {
    if (restart_armed) {
      SaveAllSettingsToConfig();
      rex::app::RequestRestart();
    } else {
      exit_confirm_ = 1;
      exit_confirm_deadline_ms_ = now + 4000;
    }
  }
  if (DrawActionRow("##x_quit", "QUIT TO ANDROID", quit_armed ? "PRESS AGAIN" : "QUIT",
                    row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                    "Quit to Android after a second press within four seconds.")) {
    if (quit_armed) {
      SaveAllSettingsToConfig();
      rex::app::RequestShutdown(0);
    } else {
      exit_confirm_ = 2;
      exit_confirm_deadline_ms_ = now + 4000;
    }
  }
  MenuNoteF("Restart and quit ask for a second press within four seconds.");
}

void DrawDescriptionText(ImDrawList& dl, const std::string& text, ImVec2 d0, ImVec2 d1) {
  if (text.empty()) {
    return;
  }
  const float avail_w = std::max(40.0f, (d1.x - d0.x) - 24.0f);
  const float base_size = MenuBase() * 0.72f;
  float size = base_size;
  std::vector<std::string> lines;
  auto wrap = [&](float sz, std::vector<std::string>& out) {
    out.clear();
    std::string line;
    size_t i = 0;
    while (i < text.size() && out.size() <= 2) {
      while (i < text.size() && text[i] == ' ') ++i;
      if (i >= text.size()) break;
      const size_t j = text.find(' ', i);
      const std::string word = text.substr(i, j == std::string::npos ? std::string::npos : j - i);
      i = (j == std::string::npos) ? text.size() : j + 1;
      std::string candidate = line.empty() ? word : (line + " " + word);
      if (MenuTextWidth(candidate.c_str(), sz) <= avail_w) {
        line = std::move(candidate);
      } else {
        if (!line.empty()) {
          out.push_back(line);
          line.clear();
        }
        if (out.size() > 2) break;
        line = word;
      }
    }
    if (!line.empty() && out.size() <= 2) {
      out.push_back(line);
    }
  };
  for (int attempt = 0; attempt < 6; ++attempt) {
    wrap(size, lines);
    bool fits = !lines.empty() && lines.size() <= 2;
    for (const auto& line : lines) {
      if (MenuTextWidth(line.c_str(), size) > avail_w) {
        fits = false;
        break;
      }
    }
    if (fits || size <= base_size * 0.62f) {
      break;
    }
    size *= 0.88f;
  }
  if (lines.size() > 2) {
    lines.resize(2);
  }
  const float line_h = MenuLineHeight(size);
  const float total_h = static_cast<float>(lines.size()) * line_h;
  float y = d0.y + std::max(1.0f, ((d1.y - d0.y) - total_h) * 0.5f);
  dl.PushClipRect(ImVec2(d0.x + 12.0f, d0.y), ImVec2(d1.x - 10.0f, d1.y), true);
  for (const auto& line : lines) {
    MenuText(dl, ImVec2(d0.x + 12.0f, y), line.c_str(), size, IM_COL32(214, 221, 232, 245));
    y += line_h;
  }
  dl.PopClipRect();
}

void TouchOverlay::DrawOptionsHub(ImGuiIO& io, bool in_options_menu) {
  if (!in_options_menu) {
    controls_.SetUiBlockerRect(0.0f, 0.0f, 0.0f, 0.0f);
    return;
  }

  // The shipped textures and bitmap font are decoded once, on the first frame the menu is up: one
  // 35 MB decompression behind the loading screen, then a cached ~3 MB atlas on later launches.
  // `title.game_root` is the folder the player picked (the host sets it on Android); the config
  // folder is only a desktop fallback, and the skin refuses a folder without the pack.
  if (!ui::Global().ready()) {
    const std::filesystem::path app_root = REX_PATHS().config_file.Get().parent_path();
    std::string cache_dir;
    const std::filesystem::path cache = REX_PATHS().cache_root.Get();
    if (!cache.empty()) {
      cache_dir = cache.string();
    } else if (!app_root.empty()) {
      cache_dir = (app_root / "cache").string();
    }
    const std::string configured = ReadSettingText("title.game_root");
    if (configured.empty() || !ui::Global().Ensure(configured, cache_dir)) {
      if (!app_root.empty()) {
        (void)ui::Global().Ensure(app_root.string(), cache_dir);
      }
    }
  }
  const ui::Skin& skin = MenuSkin();

  // The host projects ImGui's logical space onto the panel: measure that ratio once per frame so
  // glyphs land on whole device pixels and the type scale stays inside the atlas.
  {
    const rex::ui::WindowSize win = ui_->GetWindowSize();
    if (win.width_px > 0 && io.DisplaySize.x > 1.0f) {
      g_menu_pixel_ratio =
          std::clamp(static_cast<float>(win.width_px) / io.DisplaySize.x, 1.0f, 8.0f);
      ui::Global().SetPixelRatio(g_menu_pixel_ratio);
      static bool s_logged_ui_scale = false;
      if (!s_logged_ui_scale && g_menu_pixel_ratio > 1.05f) {
        s_logged_ui_scale = true;
        REXLOG_INFO(
            "wos: options UI physical={}x{} logical={}x{} fb_scale=({:.2f},{:.2f}) font_px={:.1f}",
            win.width_px, win.height_px, static_cast<int>(io.DisplaySize.x),
            static_cast<int>(io.DisplaySize.y), io.DisplayFramebufferScale.x,
            io.DisplayFramebufferScale.y, MenuBase() * g_menu_pixel_ratio);
      }
    }
  }
  const float accent_w = MenuPx(4.0f);

  const float w = io.DisplaySize.x;
  const float h = io.DisplaySize.y;
  const int section_count = static_cast<int>(MenuSection::kCount);
  const int64_t now_ms = ControlState::NowMs();

  // Whichever device the player touched last decides whether the legend shows pad glyphs or words.
  const NavInput nav = PollOptionsNav(io);
  const bool controller_activity =
      nav.delta_y != 0 || nav.delta_x != 0 || nav.confirm || nav.back || nav.tab_delta != 0;
  if (io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f || io.MouseDown[0]) {
    last_pointer_ms_ = now_ms;
  } else if (controller_activity) {
    last_pointer_ms_ = now_ms - 100000;
  }
  const int prev_row = selected_row_;
  const MenuSection prev_section = active_section_;

  if (nav.tab_delta != 0) {
    active_section_ = static_cast<MenuSection>(
        WrapIndex(static_cast<int>(active_section_), nav.tab_delta, section_count));
    selected_row_ = 0;
    section_changed_ = true;
    focus_ = MenuFocus::kPane;
  }
  if (nav.back) {
    CloseOptionsMenu();
    return;
  }
  if (nav.delta_y != 0 && row_count_ > 0) {
    selected_row_ = WrapIndex(selected_row_, nav.delta_y, row_count_);
  }
  const bool follow_selection = selected_row_ != prev_row || active_section_ != prev_section;
  if (follow_selection) {
    g_pending_row_scroll = true;
  }

  const float margin = std::clamp(w * 0.018f, 10.0f, 26.0f);
  const float header_h = std::clamp(h * 0.132f, 54.0f, 112.0f);
  const float side_w = std::clamp(w * 0.205f, 156.0f, 268.0f);
  const float hint_h = std::clamp(h * 0.058f, 26.0f, 42.0f);
  const float body_top = header_h + margin * 0.50f;
  const float body_bottom = h - hint_h - margin * 0.45f;
  const float content_x = margin + side_w + margin * 1.20f;
  const float content_w = std::max(200.0f, w - content_x - margin);

  // The screen behind the menu: near black, with the title's web art bled in from the right.
  ImDrawList& backdrop = *ImGui::GetBackgroundDrawList();
  backdrop.AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(w, h), IM_COL32(3, 4, 6, 252));
  if (skin.ready()) {
    // The backdrop and the hive pattern are a wash, not content: drawn soft and large on purpose,
    // which is also how the shipped pages use them.
    skin.Image(backdrop, ui::kWebBackdrop, ImVec2(w * 0.40f, 0.0f), ImVec2(w, h * 0.92f),
               IM_COL32(255, 255, 255, 52));
    skin.ImageTiled(backdrop, ui::kHivePattern, ImVec2(0.0f, 0.0f), ImVec2(w, h),
                    std::max(30.0f, h * 0.09f), IM_COL32(255, 255, 255, 14));
  }

  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
  if (ImGui::Begin("##wos-options-hub", nullptr,
                   kPanelWindow | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar |
                       ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNav)) {
    ImDrawList& dl = *ImGui::GetWindowDrawList();

    // --- Header: the shipped banner, wordmark and mural -------------------------------
    dl.AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(w, header_h), IM_COL32(8, 10, 14, 255));
    if (skin.ready()) {
      skin.Image(dl, ui::kWebBackdrop, ImVec2(w * 0.34f, 0.0f), ImVec2(w * 0.82f, header_h),
                 IM_COL32(255, 255, 255, 120));
      skin.ImageTiled(dl, ui::kHivePattern, ImVec2(0.0f, 0.0f), ImVec2(w, header_h),
                      std::max(30.0f, header_h * 0.56f), IM_COL32(255, 255, 255, 54));
    }
    // Darken the band towards its edges so the wordmark and the art read against the pattern.
    dl.AddRectFilledMultiColor(ImVec2(0.0f, 0.0f), ImVec2(w, header_h), IM_COL32(2, 3, 5, 150),
                               IM_COL32(2, 3, 5, 150), IM_COL32(2, 3, 5, 40),
                               IM_COL32(2, 3, 5, 40));

    const float logo_h = std::min({header_h * 0.66f, w * 0.10f});
    const ui::SkinTexture& wordmark = skin.Texture(ui::kTitleWordmark);
    if (wordmark.valid()) {
      const float logo_w = logo_h * static_cast<float>(wordmark.width) /
                           static_cast<float>(wordmark.height);
      skin.Image(dl, ui::kTitleWordmark, ImVec2(margin + 4.0f, (header_h - logo_h) * 0.5f),
                 ImVec2(margin + 4.0f + logo_w, (header_h + logo_h) * 0.5f),
                 IM_COL32(255, 255, 255, 255));
    } else {
      MenuText(dl, ImVec2(margin + 6.0f, (header_h - MenuLineHeight(header_h * 0.34f)) * 0.5f),
               "SPIDER-MAN: WEB OF SHADOWS", header_h * 0.34f, kMenuText);
    }

    const ui::SkinTexture& art = skin.Texture(ui::kTitleArt);
    float art_left = w - margin;
    if (art.valid()) {
      const float art_h = std::max(24.0f, header_h - 8.0f);
      const float art_w = art_h * static_cast<float>(art.width) / static_cast<float>(art.height);
      art_left = w - margin - art_w;
      const float art_bottom = header_h - 4.0f;
      skin.Image(dl, ui::kTitleArt, ImVec2(art_left, art_bottom - art_h),
                 ImVec2(w - margin, art_bottom), IM_COL32(255, 255, 255, 240));
    }
    {
      const float opt_size = MenuBase();
      const float opt_line = MenuLineHeight(opt_size);
      const float opt_right = art_left - 18.0f;
      const float mid_y = header_h * 0.5f;
      if (opt_right > margin + MenuTextWidth("OPTIONS", opt_size) + 24.0f) {
        MenuText(dl, ImVec2(opt_right, mid_y - opt_line - 1.0f), "OPTIONS", opt_size, kMenuText,
                 ui::TextAlign::kRight);
        const float sub_size = MenuBase() * 0.68f;
        MenuText(dl, ImVec2(opt_right, mid_y + 1.0f), "PORT SETTINGS", sub_size, kMenuTextDim,
                 ui::TextAlign::kRight);
      }
    }

    // The red rule the game closes its banners with.
    dl.AddRectFilled(ImVec2(0.0f, header_h - MenuPx(3.0f)), ImVec2(w, header_h), kMenuRed);
    dl.AddRectFilled(ImVec2(0.0f, header_h), ImVec2(w, header_h + MenuPx(1.0f)),
                     IM_COL32(255, 255, 255, 40));

    // --- Sidebar ----------------------------------------------------------------------
    const ImVec2 s0(margin, body_top);
    const ImVec2 s1(margin + side_w, body_bottom);
    skin.Image(dl, ui::kPanelBlack, s0, s1, IM_COL32(255, 255, 255, 255));
    dl.AddRectFilledMultiColor(s0, s1, IM_COL32(22, 25, 30, 140), IM_COL32(22, 25, 30, 140),
                               IM_COL32(3, 4, 6, 225), IM_COL32(3, 4, 6, 225));
    dl.AddRect(s0, s1, IM_COL32(255, 255, 255, 24), 0.0f, 0, MenuPx(1.0f));

    const float item_h = std::clamp(h * 0.050f, 24.0f, 32.0f);
    const float item_size = std::clamp(item_h * 0.44f, MenuBase() * 0.68f, MenuBase() * 0.94f);
    const float side_header_h = std::max(18.0f, item_h - 4.0f);
    {
      const float hy = body_top + 4.0f;
      const float cy = hy + side_header_h * 0.5f;
      const float hsize = MenuBase() * 0.64f;
      MenuText(dl, ImVec2(margin + 13.0f, cy - MenuLineHeight(hsize) * 0.5f), "CATEGORIES",
               hsize, IM_COL32(140, 150, 164, 230));
      dl.AddLine(ImVec2(margin + 8.0f, hy + side_header_h - 1.0f),
                 ImVec2(margin + side_w - 8.0f, hy + side_header_h - 1.0f), kMenuHairline,
                 MenuPx(1.0f));
    }
    ImGui::SetCursorScreenPos(ImVec2(margin + 8.0f, body_top + 4.0f + side_header_h));
    PushMenuScrollbarStyle();
    ImGui::BeginChild("##wos-menu-sections",
                      ImVec2(side_w - 16.0f, body_bottom - body_top - 10.0f - side_header_h), false,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoNav);
    {
      BeginChildSwipe(g_sidebar_swipe, io, now_ms, 0.0f);
      const bool sidebar_swipe_blocking =
          g_sidebar_swipe.dragging_v || g_sidebar_swipe.dragging_h ||
          g_sidebar_swipe.just_released_drag;
      ImDrawList& sdl = *ImGui::GetWindowDrawList();
      for (int i = 0; i < section_count; ++i) {
        const bool active = static_cast<int>(active_section_) == i;
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        const float row_w = ImGui::GetContentRegionAvail().x;
        if (ImGui::InvisibleButton(kMenuSectionIds[i], ImVec2(std::max(40.0f, row_w), item_h)) &&
            !sidebar_swipe_blocking) {
          active_section_ = static_cast<MenuSection>(i);
          selected_row_ = 0;
          section_changed_ = true;
          focus_ = MenuFocus::kPane;
        }
        const bool hovered = ImGui::IsItemHovered() && !sidebar_swipe_blocking;
        if (active && g_pending_row_scroll) {
          ImGui::SetScrollHereY(0.5f);
        }
        const ImVec2 p1(p0.x + row_w, p0.y + item_h - 2.0f);
        if (active) {
          // The shipped pages pick a sidebar entry with the red edge rule over the smoked panel, not
          // with a white block: a wash that falls off to the right keeps the label legible.
          sdl.AddRectFilledMultiColor(p0, p1, IM_COL32(74, 19, 13, 238), IM_COL32(42, 14, 12, 210),
                                      IM_COL32(11, 10, 13, 168), IM_COL32(11, 10, 13, 168));
          sdl.AddRectFilled(p0, ImVec2(p0.x + accent_w, p1.y), kMenuRed);
        } else if (hovered) {
          sdl.AddRectFilled(p0, p1, IM_COL32(255, 255, 255, 12));
        }
        if (active && focus_ == MenuFocus::kSidebar) {
          sdl.AddRect(p0, p1, IM_COL32(214, 222, 232, 120), 0.0f, 0, MenuPx(1.0f));
        }
        const ImU32 label_col = active ? kMenuText : IM_COL32(178, 188, 202, 240);
        const ImU32 icon_col =
            active ? IM_COL32(255, 236, 232, 255) : IM_COL32(150, 162, 178, 235);
        DrawCategoryIcon(sdl, i, ImVec2(p0.x + 16.0f, p0.y + (item_h - 2.0f) * 0.5f),
                         std::min(14.0f, item_h * 0.58f), icon_col);
        const float fit_item = FitTextSize(kMenuSectionNames[i], item_size, p1.x - p0.x - 38.0f);
        const float fit_item_line = MenuLineHeight(fit_item);
        sdl.PushClipRect(ImVec2(p0.x + 32.0f, p0.y), ImVec2(p1.x - 4.0f, p1.y), true);
        MenuText(sdl, ImVec2(p0.x + 34.0f, p0.y + (item_h - 2.0f - fit_item_line) * 0.5f),
                 kMenuSectionNames[i], fit_item, label_col);
        sdl.PopClipRect();
      }
      EndChildSwipe(g_sidebar_swipe, io);
    }
    ImGui::EndChild();
    PopMenuScrollbarStyle();

    // --- Section title and the row pane ------------------------------------------------
    const char* title = kMenuSectionNames[static_cast<int>(active_section_)];
    const float title_size = MenuBase();
    const float title_line = MenuLineHeight(title_size);
    MenuText(dl, ImVec2(content_x, body_top), title, title_size, kMenuText);
    {
      char counter[32];
      std::snprintf(counter, sizeof(counter), "%d/%d", static_cast<int>(active_section_) + 1,
                    section_count);
      const float cue_size = MenuBase() * 0.68f;
      const float cue_line = MenuLineHeight(cue_size);
      const float cue_cy = body_top + title_line * 0.5f;
      const float right = content_x + content_w;
      float rx = right;

      // Single category counter (right edge).
      const float counter_w = MenuTextWidth(counter, cue_size);
      MenuText(dl, ImVec2(rx, cue_cy - cue_line * 0.5f), counter, cue_size,
               IM_COL32(142, 154, 170, 235), ui::TextAlign::kRight);
      rx -= counter_w + 14.0f;

      // Single LB/RB shoulder cue pair (crisp vector bumper badges).
      const float gh = std::min(17.0f, title_line * 0.86f);
      const float gw = BumperCueWidth(gh);
      // "CATEGORY" sits between the bumper cues and 1/9.
      const char* cat = "CATEGORY";
      const float cat_w = MenuTextWidth(cat, cue_size);
      MenuText(dl, ImVec2(rx, cue_cy - cue_line * 0.5f), cat, cue_size,
               IM_COL32(170, 180, 194, 235), ui::TextAlign::kRight);
      rx -= cat_w + 12.0f;
      DrawBumperCue(dl, "RB", ImVec2(rx - gw, cue_cy - gh * 0.5f), gh);
      rx -= gw + 4.0f;
      DrawBumperCue(dl, "LB", ImVec2(rx - gw, cue_cy - gh * 0.5f), gh);
      rx -= gw + 16.0f;

      // GRAPHICS: live frame-rate readout as a right-aligned header pill, not loose text.
      if (active_section_ == MenuSection::kGraphics) {
        const rex::gpu::FrameStats stats = QueryActiveFrameStats();
        const double fps = stats.fps > 0.1 ? stats.fps : static_cast<double>(ImGui::GetIO().Framerate);
        const double ft_ms = stats.frame_time_ms > 0.0
                                 ? stats.frame_time_ms
                                 : (fps > 0.1 ? 1000.0 / fps : 0.0);
        char fb[64];
        std::snprintf(fb, sizeof(fb), "%.1f FPS   %.1f MS", fps, ft_ms);
        const float fs = cue_size * 0.94f;
        const float pill_w_full = MenuTextWidth(fb, fs) + 26.0f;
        const float pill_h = std::max(gh + 6.0f, 20.0f);
        const float title_end = content_x + MenuTextWidth(title, title_size) + 16.0f;
        const float pill_left = std::max(title_end, rx - pill_w_full);
        const float pill_right = rx;
        if (pill_right - pill_left > 44.0f) {
          const ImVec2 b0(pill_left, cue_cy - pill_h * 0.5f);
          const ImVec2 b1(pill_right, cue_cy + pill_h * 0.5f);
          dl.AddRectFilled(b0, b1, IM_COL32(14, 17, 23, 240), pill_h * 0.5f);
          dl.AddRect(b0, b1, IM_COL32(204, 60, 46, 195), pill_h * 0.5f, 0, MenuPx(1.0f));
          dl.AddCircleFilled(ImVec2(b0.x + 9.0f, cue_cy), MenuPx(2.2f),
                             IM_COL32(226, 64, 48, 245));
          const float fit_fs = FitTextSize(fb, fs, (b1.x - b0.x) - 22.0f);
          const float fl = MenuLineHeight(fit_fs);
          MenuText(dl, ImVec2((b0.x + 15.0f + b1.x) * 0.5f, cue_cy - fl * 0.5f), fb, fit_fs,
                   IM_COL32(232, 238, 248, 250), ui::TextAlign::kCenter);
        }
      }
    }
    const float rule_y = body_top + title_line + 6.0f;
    const float rule_w = std::min(content_w, MenuTextWidth(title, title_size) * 1.08f + 34.0f);
    dl.AddRectFilled(ImVec2(content_x, rule_y), ImVec2(content_x + rule_w, rule_y + 3.0f),
                     kMenuRed);
    dl.AddRectFilled(ImVec2(content_x + rule_w, rule_y + 1.0f),
                     ImVec2(content_x + content_w, rule_y + 2.0f), IM_COL32(255, 255, 255, 36));

    const float desc_h = std::clamp(h * 0.078f, 30.0f, 52.0f);
    const float desc_y = body_bottom - desc_h;
    const float rows_bottom = desc_y - 6.0f;
    const float rows_top = rule_y + 10.0f;
    const float rows_h = std::max(40.0f, rows_bottom - rows_top);
    g_row_description = SectionDescription(static_cast<int>(active_section_));
    g_rows_view_top = rows_top;
    g_rows_view_bottom = rows_bottom;
    g_selected_row_visible = false;
    g_visible_row_min = 0x7fffffff;
    g_visible_row_max = -1;
    ImGui::SetCursorScreenPos(ImVec2(content_x, rows_top));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
    PushMenuScrollbarStyle();
    ImGui::BeginChild("##wos-menu-rows", ImVec2(content_w, rows_h), false,
                      ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollbar);
    if (section_changed_) {
      ImGui::SetScrollY(0.0f);
      g_rows_swipe = {};
      section_changed_ = false;
    }
    g_setting_changed_this_frame = false;
    BeginChildSwipe(g_rows_swipe, io, now_ms, 14.0f);
    int row_cursor = 0;
    const bool pane_focused = focus_ == MenuFocus::kPane;
    // Padding keeps the first/last row clear of the clipped edges and the description strip.
    ImGui::Dummy(ImVec2(0.0f, 4.0f));
    DrawSectionBody(active_section_, row_cursor, pane_focused ? nav.delta_x : 0,
                    pane_focused && nav.confirm, pane_focused);
    ImGui::Dummy(ImVec2(0.0f, 12.0f));
    row_count_ = std::max(1, row_cursor);
    selected_row_ = std::clamp(selected_row_, 0, row_count_ - 1);
    if (g_row_clicked) {
      g_row_clicked = false;
      focus_ = MenuFocus::kPane;
    }
    g_pending_row_scroll = false;
    // Touch scrolling can push the previously focused row off-screen: re-anchor focus to the
    // nearest visible row so the description strip never shows stale off-screen text.
    if (!g_selected_row_visible && g_visible_row_max >= 0 && g_rows_swipe.active) {
      selected_row_ = std::clamp(selected_row_, g_visible_row_min, g_visible_row_max);
      selected_row_ = std::clamp(selected_row_, 0, row_count_ - 1);
    }
    // Right Stick Y independently scrolls long option panes without moving selection.
    const auto lg_scroll = wos::hid_bridge::LooseGamepad().Read();
    float rstick_y = 0.0f;
    if (std::abs(lg_scroll.thumb_ry) > 10000) {
      rstick_y = -static_cast<float>(lg_scroll.thumb_ry) / 32767.0f;
    } else if (ImGui::IsKeyDown(ImGuiKey_GamepadRStickDown)) {
      rstick_y = 1.0f;
    } else if (ImGui::IsKeyDown(ImGuiKey_GamepadRStickUp)) {
      rstick_y = -1.0f;
    }
    if (rstick_y != 0.0f && ImGui::GetScrollMaxY() > 1.0f) {
      const float dt = std::clamp(io.DeltaTime, 0.001f, 0.1f);
      const float next_y =
          std::clamp(ImGui::GetScrollY() + rstick_y * 420.0f * dt, 0.0f, ImGui::GetScrollMaxY());
      ImGui::SetScrollY(next_y);
      last_pointer_ms_ = now_ms - 100000;
    }
    const float rows_scroll_y = ImGui::GetScrollY();
    const float rows_max_scroll = ImGui::GetScrollMaxY();
    EndChildSwipe(g_rows_swipe, io);
    if (g_setting_changed_this_frame) {
      g_pending_save_deadline_ms = now_ms + 350;
    } else if (g_pending_save_deadline_ms != 0 && now_ms >= g_pending_save_deadline_ms) {
      g_pending_save_deadline_ms = 0;
      SaveAllSettingsToConfig();
    }
    ImGui::EndChild();
    PopMenuScrollbarStyle();
    ImGui::PopStyleVar();

    // Subtle custom scroll indicator along the right edge of the row pane.
    if (rows_max_scroll > 1.0f) {
      const float track_x = content_x + content_w + 4.0f;
      const float track_w = 3.0f;
      const float track_top = rows_top + 2.0f;
      const float track_bottom = rows_bottom - 2.0f;
      const float track_span = std::max(8.0f, track_bottom - track_top);
      const float content_h = rows_h + rows_max_scroll;
      const float thumb_h =
          std::clamp(track_span * rows_h / std::max(1.0f, content_h), 18.0f, track_span);
      const float t = std::clamp(rows_scroll_y / rows_max_scroll, 0.0f, 1.0f);
      const float thumb_y = track_top + (track_span - thumb_h) * t;
      dl.AddRectFilled(ImVec2(track_x, track_top), ImVec2(track_x + track_w, track_bottom),
                       IM_COL32(255, 255, 255, 26), track_w * 0.5f);
      const ImU32 thumb_col =
          g_rows_swipe.active ? IM_COL32(224, 64, 48, 235) : IM_COL32(198, 208, 222, 185);
      dl.AddRectFilled(ImVec2(track_x, thumb_y), ImVec2(track_x + track_w, thumb_y + thumb_h),
                       thumb_col, track_w * 0.5f);
    }

    // --- Focused row description strip ------------------------------------------------
    {
      const ImVec2 d0(content_x, desc_y);
      const ImVec2 d1(content_x + content_w, body_bottom);
      dl.AddRectFilled(d0, d1, IM_COL32(8, 10, 14, 230));
      if (skin.ready()) {
        skin.Image(dl, ui::kPanelBlack, d0, d1, IM_COL32(255, 255, 255, 255));
        dl.AddRectFilled(d0, d1, IM_COL32(5, 7, 10, 175));
      }
      dl.AddRectFilled(d0, ImVec2(d0.x + MenuPx(3.0f), d1.y), kMenuRed);
      dl.AddRect(d0, d1, IM_COL32(255, 255, 255, 24), 0.0f, 0, MenuPx(1.0f));
      const std::string desc_str =
          g_row_description.empty() ? std::string(SectionDescription(static_cast<int>(active_section_)))
                                    : g_row_description;
      DrawDescriptionText(dl, desc_str, d0, d1);
    }

    // --- Legend bar -------------------------------------------------------------------
    const float hint_y = h - hint_h;
    dl.AddRectFilled(ImVec2(0.0f, hint_y), ImVec2(w, h), IM_COL32(6, 7, 10, 250));
    if (skin.ready()) {
      skin.ImageTiled(dl, ui::kHivePattern, ImVec2(0.0f, hint_y), ImVec2(w, h),
                      std::max(18.0f, hint_h * 0.62f), IM_COL32(255, 255, 255, 16));
    }
    dl.AddRectFilled(ImVec2(0.0f, hint_y), ImVec2(w, hint_y + 2.0f), kMenuRed);

    float bx = margin + 2.0f;
    const float label_size = hint_h * 0.36f;
    const float label_line = MenuLineHeight(label_size);
    const ImU32 legend_text_col = IM_COL32(216, 222, 232, 238);
    auto legend_glyph = [&](std::string_view sheet, ImVec2 uv0, ImVec2 uv1, const char* fallback,
                            float gap_after) {
      const float bh = hint_h * 0.56f;
      const float by = hint_y + (hint_h - bh) * 0.5f;
      const float bw = ButtonGlyphWidth(skin, sheet, uv0, uv1, bh);
      DrawButtonGlyph(dl, skin, sheet, uv0, uv1, fallback, ImVec2(bx, by), bh,
                      IM_COL32(255, 255, 255, 232));
      bx += bw + gap_after;
    };
    auto legend_label = [&](const char* label) {
      MenuText(dl, ImVec2(bx, hint_y + (hint_h - label_line) * 0.5f), label, label_size,
               legend_text_col);
      bx += MenuTextWidth(label, label_size) + 18.0f;
    };
    auto legend_badge = [&](std::string_view sheet, ImVec2 uv0, ImVec2 uv1, const char* fallback,
                            const char* label) {
      legend_glyph(sheet, uv0, uv1, fallback, 7.0f);
      legend_label(label);
    };

    const bool pointer_legend = now_ms - last_pointer_ms_ < 2500;
    if (pointer_legend) {
      const char* tips = "TAP TABS OR TOGGLE     DRAG TO ADJUST     SWIPE TO SCROLL";
      MenuText(dl, ImVec2(bx, hint_y + (hint_h - label_line) * 0.5f), tips, label_size,
               legend_text_col);
    } else {
      legend_badge(ui::kButtonStick, ImVec2(0.0f, 0.5f), ImVec2(0.5f, 1.0f), "D-PAD",
                   "NAVIGATE / ADJUST");
      legend_badge(ui::kButtonFace, ImVec2(0.0f, 0.5f), ImVec2(0.5f, 1.0f), "A", "SELECT");
      legend_badge(ui::kButtonFace, ImVec2(0.5f, 0.5f), ImVec2(1.0f, 1.0f), "B", "BACK");
    }

    const float scope_right = w - margin - 2.0f;

    // The player has no B button on a phone: the legend's BACK is a real hit target, one finger wide
    // enough to hit, pinned to the right of the bar where the eye already looks for it.
    {
      const float chip_h = std::max(24.0f, hint_h * 0.74f);
      const float chip_w = std::max(chip_h * 3.2f,
                                    MenuTextWidth("BACK", label_size) + chip_h * 1.35f);
      const float chip_right = scope_right;
      const ImVec2 b0(chip_right - chip_w, hint_y + (hint_h - chip_h) * 0.5f);
      const ImVec2 b1(chip_right, b0.y + chip_h);
      ImGui::SetCursorScreenPos(b0);
      const bool pressed = ImGui::InvisibleButton("##wos-menu-back", ImVec2(chip_w, chip_h));
      const bool hot = ImGui::IsItemHovered() || ImGui::IsItemActive();
      dl.AddRectFilled(b0, b1, hot ? IM_COL32(72, 18, 12, 240) : IM_COL32(20, 23, 29, 235));
      dl.AddRect(b0, b1, hot ? kMenuRed : IM_COL32(198, 208, 222, 110), 0.0f, 0, MenuPx(1.0f));
      MenuText(dl, ImVec2((b0.x + b1.x) * 0.5f, b0.y + (chip_h - MenuLineHeight(label_size)) * 0.5f),
               "BACK", label_size, kMenuText, ui::TextAlign::kCenter);
      if (pressed) {
        close_requested_ = true;
      }
    }

    if (close_requested_) {
      close_requested_ = false;
      CloseOptionsMenu();
      ImGui::PopStyleVar(4);
      ImGui::End();
      return;
    }

    controls_.SetUiBlockerRect(0.0f, 0.0f, 1.0f, 1.0f);
  }
  ImGui::End();
  ImGui::PopStyleVar(4);
}

namespace {

constexpr const char* kPauseTabNames[] = {"Map", "Skills", "Allies", "Status", "Settings", "Game"};
constexpr const char* kPauseSkillCatNames[] = {
    "Ground attack", "Air attack", "Wall attack", "Web-Strike",
    "Special attack", "Web-Shot", "Tendril attack",
};

ImU32 LerpColor(ImU32 a, ImU32 b, float t) {
  t = std::clamp(t, 0.0f, 1.0f);
  const auto ch = [t](int shift, ImU32 x, ImU32 y) -> ImU32 {
    const float fx = static_cast<float>((x >> shift) & 0xFFu);
    const float fy = static_cast<float>((y >> shift) & 0xFFu);
    return static_cast<ImU32>(std::clamp(fx + (fy - fx) * t + 0.5f, 0.0f, 255.0f)) << shift;
  };
  return ch(0, a, b) | ch(8, a, b) | ch(16, a, b) | ch(24, a, b);
}

void DrawPauseTabIcon(ImDrawList& dl, int idx, ImVec2 c, float s, ImU32 col) {
  const float r = s * 0.42f;
  const float t = std::max(1.4f, s * 0.075f);
  switch (idx) {
    case 0: {  // Folded map
      const ImVec2 p[4] = {ImVec2(c.x - r, c.y - r * 0.55f), ImVec2(c.x - r * 0.34f, c.y - r * 0.85f),
                           ImVec2(c.x + r * 0.34f, c.y - r * 0.55f), ImVec2(c.x + r, c.y - r * 0.85f)};
      const ImVec2 q[4] = {ImVec2(c.x - r, c.y + r * 0.85f), ImVec2(c.x - r * 0.34f, c.y + r * 0.55f),
                           ImVec2(c.x + r * 0.34f, c.y + r * 0.85f), ImVec2(c.x + r, c.y + r * 0.55f)};
      for (int i = 0; i < 3; ++i) {
        dl.AddLine(p[i], p[i + 1], col, t);
        dl.AddLine(q[i], q[i + 1], col, t);
      }
      for (int i = 0; i < 4; ++i) {
        dl.AddLine(p[i], q[i], col, t);
      }
      break;
    }
    case 1: {  // Skills starburst
      dl.AddCircle(c, r * 0.30f, col, 16, t);
      for (int i = 0; i < 8; ++i) {
        const float ang = static_cast<float>(i) * 0.78539816f;
        dl.AddLine(ImVec2(c.x + std::cos(ang) * r * 0.46f, c.y + std::sin(ang) * r * 0.46f),
                   ImVec2(c.x + std::cos(ang) * r * 0.96f, c.y + std::sin(ang) * r * 0.96f), col, t);
      }
      break;
    }
    case 2: {  // Allies silhouettes
      dl.AddCircle(ImVec2(c.x - r * 0.24f, c.y - r * 0.36f), r * 0.32f, col, 16, t);
      dl.AddBezierQuadratic(ImVec2(c.x - r * 0.86f, c.y + r * 0.80f),
                            ImVec2(c.x - r * 0.24f, c.y - r * 0.05f),
                            ImVec2(c.x + r * 0.38f, c.y + r * 0.80f), col, t);
      dl.AddBezierQuadratic(ImVec2(c.x + r * 0.26f, c.y - r * 0.62f),
                            ImVec2(c.x + r * 0.72f, c.y - r * 0.36f),
                            ImVec2(c.x + r * 0.26f, c.y - r * 0.08f), col, t);
      dl.AddBezierQuadratic(ImVec2(c.x + r * 0.34f, c.y + r * 0.14f),
                            ImVec2(c.x + r * 0.82f, c.y + r * 0.32f),
                            ImVec2(c.x + r * 0.88f, c.y + r * 0.80f), col, t);
      break;
    }
    case 3: {  // Status bars
      dl.AddRect(ImVec2(c.x - r * 0.82f, c.y + r * 0.05f),
                 ImVec2(c.x - r * 0.36f, c.y + r * 0.82f), col, 0.0f, 0, t);
      dl.AddRect(ImVec2(c.x - r * 0.22f, c.y - r * 0.80f),
                 ImVec2(c.x + r * 0.22f, c.y + r * 0.82f), col, 0.0f, 0, t);
      dl.AddRect(ImVec2(c.x + r * 0.36f, c.y - r * 0.26f),
                 ImVec2(c.x + r * 0.82f, c.y + r * 0.82f), col, 0.0f, 0, t);
      break;
    }
    case 4: {  // Settings sliders
      const float y0 = c.y - r * 0.42f;
      const float y1 = c.y + r * 0.42f;
      dl.AddLine(ImVec2(c.x - r * 0.85f, y0), ImVec2(c.x + r * 0.12f, y0), col, t);
      dl.AddLine(ImVec2(c.x + r * 0.56f, y0), ImVec2(c.x + r * 0.85f, y0), col, t);
      dl.AddCircle(ImVec2(c.x + r * 0.34f, y0), r * 0.22f, col, 14, t);
      dl.AddLine(ImVec2(c.x - r * 0.85f, y1), ImVec2(c.x - r * 0.56f, y1), col, t);
      dl.AddLine(ImVec2(c.x - r * 0.12f, y1), ImVec2(c.x + r * 0.85f, y1), col, t);
      dl.AddCircle(ImVec2(c.x - r * 0.34f, y1), r * 0.22f, col, 14, t);
      break;
    }
    default: {  // Game floppy save icon
      dl.AddRect(ImVec2(c.x - r * 0.72f, c.y - r * 0.76f),
                 ImVec2(c.x + r * 0.72f, c.y + r * 0.76f), col, 0.0f, 0, t);
      dl.AddRect(ImVec2(c.x - r * 0.34f, c.y - r * 0.76f),
                 ImVec2(c.x + r * 0.34f, c.y - r * 0.24f), col, 0.0f, 0, t);
      dl.AddRect(ImVec2(c.x - r * 0.42f, c.y + r * 0.14f),
                 ImVec2(c.x + r * 0.42f, c.y + r * 0.76f), col, 0.0f, 0, t);
      break;
    }
  }
}

void FormatDistance(float meters, char* buf, size_t buf_size) {
  if (meters >= 1000.0f) {
    std::snprintf(buf, buf_size, "%.1f km", meters / 1000.0f);
  } else {
    std::snprintf(buf, buf_size, "%d m", std::max(0, static_cast<int>(meters + 0.5f)));
  }
}

const char* MapMarkerKindLabel(int32_t kind, const std::string& raw) {
  if (!raw.empty()) return raw.c_str();
  if (kind == 0x1E) return "Mission";
  if (kind >= 0x21 && kind <= 0x33) return "Crime / Activity";
  return "Point of Interest";
}

ImU32 MapMarkerKindColor(int32_t kind, ImU32 accent) {
  if (kind == 0x1E) return IM_COL32(232, 34, 43, 255);
  if (kind >= 0x21 && kind <= 0x33) return IM_COL32(255, 138, 42, 255);
  return accent;
}

const char* AlignmentLabel(float norm, bool valid) {
  if (!valid) return "Balanced";
  if (norm >= 0.80f) return "Hero";
  if (norm >= 0.60f) return "Leaning Hero";
  if (norm > 0.40f) return "Balanced";
  if (norm > 0.20f) return "Ruled by the symbiote";
  return "Symbiote";
}

}  // namespace

void TouchOverlay::ClosePauseHub(bool resume_game) {
  SaveAllSettingsToConfig();
  pause_hub_open_ = false;
  pause_dismissed_ = true;
  pause_game_confirm_ = 0;
  swallow_until_release_ = true;
  wos::hooks::SetPauseHubInputBlocked(false);
  controls_.SetUiBlockerRect(0.0f, 0.0f, 0.0f, 0.0f);
  if (resume_game) {
    wos::hooks::RequestPlayUiSfx("ui_button_cancel");
    wos::hooks::RequestClosePauseMenu();
  } else {
    wos::hooks::RequestPlayUiSfx("ui_button_ok");
  }
}

void TouchOverlay::DrawPauseHub(ImGuiIO& io, const wos::hooks::GuestSnapshot& snapshot) {
  (void)snapshot;
  const int64_t now_ms = ControlState::NowMs();
  const float dt = std::clamp(io.DeltaTime > 0.0f ? io.DeltaTime : 0.016f, 0.001f, 0.08f);

  // Ensure vector/pack font metrics match physical panel resolution.
  {
    const rex::ui::WindowSize win = ui_->GetWindowSize();
    if (win.width_px > 0 && io.DisplaySize.x > 1.0f) {
      g_menu_pixel_ratio =
          std::clamp(static_cast<float>(win.width_px) / io.DisplaySize.x, 1.0f, 8.0f);
      ui::Global().SetPixelRatio(g_menu_pixel_ratio);
    }
  }

  // Refresh guest data on dirty flag (e.g. post-purchase) or every 350ms.
  if (wos::hooks::TakePendingPauseDataRefresh() || (now_ms - pause_data_last_poll_ms_) >= 350) {
    pause_data_ = wos::hooks::SamplePauseMenuSnapshot();
    pause_data_last_poll_ms_ = now_ms;
  }

  const float w = io.DisplaySize.x;
  const float h = io.DisplaySize.y;
  const float k = std::min(w / 1600.0f, h / 900.0f);
  const float pad_x = std::max(14.0f, 44.0f * k);
  const float top_y = std::max(10.0f, 24.0f * k);
  const float nav_h = std::clamp(h * 0.105f, 48.0f, 84.0f);
  const float nav_w = std::clamp(nav_h * 1.12f, 52.0f, 94.0f);
  const float nav_gap = std::max(4.0f, 7.0f * k);
  const float hint_h = std::clamp(h * 0.056f, 26.0f, 42.0f);
  const float content_top = top_y + nav_h + std::max(14.0f, 26.0f * k);
  const float content_bottom = h - hint_h - std::max(8.0f, 14.0f * k);
  const int tab_count = static_cast<int>(PauseHubTab::kCount);

  // Dynamic Hero <-> Symbiote accent color matching WoS City screenshots.
  const ImU32 col_red = IM_COL32(232, 34, 43, 255);
  const ImU32 col_sym = IM_COL32(139, 116, 255, 255);
  const ImU32 col_neutral = IM_COL32(220, 224, 236, 255);
  const float align_norm = std::clamp(pause_data_.alignment_norm, 0.0f, 1.0f);
  const float bad_pct = (1.0f - align_norm) * 100.0f;
  ImU32 accent = col_red;
  if (pause_hub_tab_ == PauseHubTab::kSkills) {
    accent = pause_skill_suit_ ? col_sym : col_red;
  } else {
    const float bias = (bad_pct - 50.0f) / 50.0f;
    const float v = std::clamp(std::fabs(bias) * 2.0f, 0.0f, 1.0f);
    accent = LerpColor(col_neutral, bias < 0.0f ? col_red : col_sym, v);
  }
  const ImU32 accent_glow = (accent & 0x00FFFFFFu) | (52u << 24);
  const ImU32 accent_wash = (accent & 0x00FFFFFFu) | (28u << 24);

  // Poll controller + touch-nav inputs.
  const NavInput nav = PollOptionsNav(io);
  const auto lg = wos::hid_bridge::LooseGamepad().Read();
  const PadState tp = controls_.ReadUiNavPad();
  const uint16_t btns = static_cast<uint16_t>(lg.buttons | tp.buttons);
  const uint8_t lt = std::max(lg.left_trigger, tp.left_trigger);
  const uint8_t rt = std::max(lg.right_trigger, tp.right_trigger);
  const bool x_down = (btns & kX) != 0 || ImGui::IsKeyDown(ImGuiKey_Q) ||
                      ImGui::IsKeyDown(ImGuiKey_GamepadFaceLeft);
  const bool x_edge = x_down && !pause_prev_x_down_;
  pause_prev_x_down_ = x_down;
  const bool start_down = (btns & kStart) != 0 || ImGui::IsKeyDown(ImGuiKey_GamepadStart);
  const bool start_edge = start_down && !pause_prev_start_down_;
  pause_prev_start_down_ = start_down;

  const bool controller_activity =
      nav.delta_y != 0 || nav.delta_x != 0 || nav.confirm || nav.back || nav.tab_delta != 0 ||
      x_edge || start_edge || std::abs(lg.thumb_rx) > 8000 || std::abs(lg.thumb_ry) > 8000;
  if (io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f || io.MouseDown[0]) {
    last_pointer_ms_ = now_ms;
  } else if (controller_activity) {
    last_pointer_ms_ = now_ms - 100000;
  }

  if (nav.back || start_edge) {
    ClosePauseHub(true);
    return;
  }
  if (nav.tab_delta != 0) {
    pause_hub_tab_ = static_cast<PauseHubTab>(
        WrapIndex(static_cast<int>(pause_hub_tab_), nav.tab_delta, tab_count));
    pause_game_confirm_ = 0;
    wos::hooks::RequestPlayUiSfx("ui_SCREEN_SWITCH");
  }

  // Smooth spring animation for top nav highlight tile.
  pause_nav_hi_pos_ +=
      (static_cast<float>(pause_hub_tab_) - pause_nav_hi_pos_) * std::min(1.0f, dt * 16.0f);

  // --- Fullscreen dark backdrop + ambient radial wash matching WoS City ---
  ImDrawList& bg = *ImGui::GetBackgroundDrawList();
  bg.AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(w, h), IM_COL32(8, 10, 15, 246));
  const ImVec2 glow_c(w * 0.86f, h * 0.94f);
  const float glow_r = std::max(w, h) * 0.58f;
  bg.AddCircleFilled(glow_c, glow_r, accent_wash, 64);
  bg.AddCircleFilled(glow_c, glow_r * 0.52f, accent_glow, 48);
  bg.AddRectFilledMultiColor(ImVec2(0.0f, 0.0f), ImVec2(w, h), IM_COL32(6, 7, 12, 165),
                             IM_COL32(6, 7, 12, 85), IM_COL32(6, 7, 12, 40),
                             IM_COL32(6, 7, 12, 165));

  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));

  bool request_resume = false;
  bool request_native_pause = false;

  if (ImGui::Begin("##wos-pause-hub", nullptr,
                   kPanelWindow | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar |
                       ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNav)) {
    ImDrawList& dl = *ImGui::GetWindowDrawList();
    const ui::Skin& skin = MenuSkin();

    // --- Top Tile Navigation Bar: LB [Map][Skills][Allies][Status][Settings][Game] RB ---
    const float cue_h = std::clamp(nav_h * 0.36f, 20.0f, 30.0f);
    const float cue_w = std::max(cue_h * 1.42f, 30.0f);
    float nx = pad_x;
    const float nav_cy = top_y + nav_h * 0.5f;
    // LB badge (tappable too!)
    {
      const ImVec2 b0(nx, nav_cy - cue_h * 0.5f);
      const ImVec2 b1(nx + cue_w, nav_cy + cue_h * 0.5f);
      ImGui::SetCursorScreenPos(b0);
      if (ImGui::InvisibleButton("##ph-lb", ImVec2(cue_w, cue_h))) {
        pause_hub_tab_ = static_cast<PauseHubTab>(
            WrapIndex(static_cast<int>(pause_hub_tab_), -1, tab_count));
        wos::hooks::RequestPlayUiSfx("ui_SCREEN_SWITCH");
      }
      dl.AddRect(b0, b1, IM_COL32(255, 255, 255, 130), 2.0f, 0, MenuPx(1.5f));
      const float fs = cue_h * 0.50f;
      MenuText(dl, ImVec2((b0.x + b1.x) * 0.5f, nav_cy - MenuLineHeight(fs) * 0.5f), "LB", fs,
               IM_COL32(226, 230, 240, 240), ui::TextAlign::kCenter);
      nx += cue_w + nav_gap + 2.0f;
    }

    const float tiles_x0 = nx;
    // Animated sliding white highlight tile behind active tab.
    {
      const float hx = tiles_x0 + pause_nav_hi_pos_ * (nav_w + nav_gap);
      const ImVec2 h0(hx, top_y);
      const ImVec2 h1(hx + nav_w, top_y + nav_h);
      dl.AddRectFilled(h0, h1, IM_COL32(255, 255, 255, 255));
      dl.AddRectFilled(ImVec2(h0.x, h1.y + 3.0f), ImVec2(h1.x, h1.y + 7.0f), accent);
    }

    const float tile_lbl_sz = std::clamp(nav_h * 0.21f, 10.5f, 15.0f);
    for (int i = 0; i < tab_count; ++i) {
      const bool active = static_cast<int>(pause_hub_tab_) == i;
      const ImVec2 t0(tiles_x0 + i * (nav_w + nav_gap), top_y);
      const ImVec2 t1(t0.x + nav_w, top_y + nav_h);
      ImGui::SetCursorScreenPos(t0);
      char bid[24];
      std::snprintf(bid, sizeof(bid), "##ph-tab-%d", i);
      if (ImGui::InvisibleButton(bid, ImVec2(nav_w, nav_h))) {
        if (!active) {
          pause_hub_tab_ = static_cast<PauseHubTab>(i);
          pause_game_confirm_ = 0;
          wos::hooks::RequestPlayUiSfx("ui_SCREEN_SWITCH");
        }
      }
      const bool hot = ImGui::IsItemHovered();
      if (!active) {
        dl.AddRectFilled(t0, t1, hot ? IM_COL32(255, 255, 255, 42) : IM_COL32(255, 255, 255, 18));
      }
      const ImU32 fg = active ? IM_COL32(16, 18, 24, 255) : IM_COL32(244, 246, 252, 238);
      DrawPauseTabIcon(dl, i, ImVec2((t0.x + t1.x) * 0.5f, t0.y + nav_h * 0.40f), nav_h * 0.38f,
                       fg);
      const float fit = FitTextSize(kPauseTabNames[i], tile_lbl_sz, nav_w - 6.0f);
      MenuText(dl, ImVec2((t0.x + t1.x) * 0.5f, t1.y - MenuLineHeight(fit) - nav_h * 0.11f),
               kPauseTabNames[i], fit, fg, ui::TextAlign::kCenter);
    }
    nx = tiles_x0 + tab_count * (nav_w + nav_gap) + 2.0f;
    // RB badge (tappable too!)
    {
      const ImVec2 b0(nx, nav_cy - cue_h * 0.5f);
      const ImVec2 b1(nx + cue_w, nav_cy + cue_h * 0.5f);
      ImGui::SetCursorScreenPos(b0);
      if (ImGui::InvisibleButton("##ph-rb", ImVec2(cue_w, cue_h))) {
        pause_hub_tab_ = static_cast<PauseHubTab>(
            WrapIndex(static_cast<int>(pause_hub_tab_), 1, tab_count));
        wos::hooks::RequestPlayUiSfx("ui_SCREEN_SWITCH");
      }
      dl.AddRect(b0, b1, IM_COL32(255, 255, 255, 130), 2.0f, 0, MenuPx(1.5f));
      const float fs = cue_h * 0.50f;
      MenuText(dl, ImVec2((b0.x + b1.x) * 0.5f, nav_cy - MenuLineHeight(fs) * 0.5f), "RB", fs,
               IM_COL32(226, 230, 240, 240), ui::TextAlign::kCenter);
    }

    // --- Top-Right XP & Hero <-> Symbiote Alignment Bar ---
    const float bar_w = std::clamp(w * 0.21f, 150.0f, 300.0f);
    const float bar_x1 = w - pad_x;
    const float bar_x0 = bar_x1 - bar_w;
    if (bar_x0 > nx + cue_w + 18.0f) {
      char xp_buf[32];
      std::snprintf(xp_buf, sizeof(xp_buf), "%d", pause_data_.xp);
      const float xp_num_sz = std::clamp(nav_h * 0.36f, 16.0f, 28.0f);
      const float xp_lbl_sz = xp_num_sz * 0.60f;
      const float xp_y = top_y + nav_h * 0.06f;
      MenuText(dl, ImVec2(bar_x1, xp_y), xp_buf, xp_num_sz, IM_COL32(255, 255, 255, 255),
               ui::TextAlign::kRight);
      const float num_w = MenuTextWidth(xp_buf, xp_num_sz);
      MenuText(dl,
               ImVec2(bar_x1 - num_w - 8.0f,
                      xp_y + (MenuLineHeight(xp_num_sz) - MenuLineHeight(xp_lbl_sz)) * 0.55f),
               "XP", xp_lbl_sz, IM_COL32(196, 202, 218, 230), ui::TextAlign::kRight);

      const float bar_y = top_y + nav_h * 0.52f;
      const float bar_h = std::max(6.0f, 10.0f * k);
      const float mid_x = (bar_x0 + bar_x1) * 0.5f;
      dl.AddRectFilledMultiColor(ImVec2(bar_x0, bar_y), ImVec2(mid_x - 1.0f, bar_y + bar_h),
                                 IM_COL32(232, 34, 43, 255), IM_COL32(122, 26, 36, 255),
                                 IM_COL32(122, 26, 36, 255), IM_COL32(232, 34, 43, 255));
      dl.AddRectFilled(ImVec2(mid_x - 1.0f, bar_y), ImVec2(mid_x + 1.0f, bar_y + bar_h),
                       IM_COL32(255, 255, 255, 255));
      dl.AddRectFilledMultiColor(ImVec2(mid_x + 1.0f, bar_y), ImVec2(bar_x1, bar_y + bar_h),
                                 IM_COL32(51, 43, 99, 255), IM_COL32(139, 116, 255, 255),
                                 IM_COL32(139, 116, 255, 255), IM_COL32(51, 43, 99, 255));
      const float needle_x = bar_x0 + bar_w * std::clamp(bad_pct / 100.0f, 0.0f, 1.0f);
      dl.AddRectFilled(ImVec2(needle_x - 4.0f, bar_y - 4.0f),
                       ImVec2(needle_x + 4.0f, bar_y + bar_h + 4.0f), IM_COL32(10, 12, 18, 255));
      dl.AddRectFilled(ImVec2(needle_x - 2.0f, bar_y - 3.0f),
                       ImVec2(needle_x + 2.0f, bar_y + bar_h + 3.0f), IM_COL32(255, 255, 255, 255));

      const float cap_sz = std::clamp(nav_h * 0.175f, 9.5f, 13.0f);
      const float cap_y = bar_y + bar_h + 4.0f;
      MenuText(dl, ImVec2(bar_x0, cap_y), "Hero", cap_sz, IM_COL32(198, 204, 218, 225));
      MenuText(dl, ImVec2(mid_x, cap_y),
               AlignmentLabel(align_norm, pause_data_.has_alignment), cap_sz,
               IM_COL32(226, 230, 240, 235), ui::TextAlign::kCenter);
      MenuText(dl, ImVec2(bar_x1, cap_y), "Symbiote", cap_sz, IM_COL32(198, 204, 218, 225),
               ui::TextAlign::kRight);
    }

    // Reusable helper: sliding white vertical menu list matching WoS City.
    auto draw_sliding_list = [&](const char* id_prefix, const char* const* items, int count,
                                 int& sel, float x, float y, float lw, float ih,
                                 int& out_clicked) {
      out_clicked = -1;
      pause_list_hi_y_ += (static_cast<float>(sel) - pause_list_hi_y_) * std::min(1.0f, dt * 16.0f);
      if (pause_list_hi_y_ > static_cast<float>(count - 1)) {
        pause_list_hi_y_ = static_cast<float>(count - 1);
      }
      const float hy = y + pause_list_hi_y_ * ih;
      dl.AddRectFilled(ImVec2(x, hy), ImVec2(x + lw, hy + ih - 2.0f), IM_COL32(255, 255, 255, 255));
      dl.AddRectFilled(ImVec2(x - 6.0f, hy), ImVec2(x - 2.0f, hy + ih - 2.0f), accent);
      const float fs = std::clamp(ih * 0.42f, 13.0f, 19.0f);
      for (int i = 0; i < count; ++i) {
        const ImVec2 r0(x, y + i * ih);
        const ImVec2 r1(x + lw, r0.y + ih - 2.0f);
        ImGui::SetCursorScreenPos(r0);
        char btn_id[48];
        std::snprintf(btn_id, sizeof(btn_id), "##%s-%d", id_prefix, i);
        if (ImGui::InvisibleButton(btn_id, ImVec2(lw, ih))) {
          sel = i;
          out_clicked = i;
        }
        if (ImGui::IsItemHovered() && sel != i) {
          sel = i;
          wos::hooks::RequestPlayUiSfx("ui_scroll_up");
        }
        const bool is_sel = (sel == i);
        MenuText(dl, ImVec2(r0.x + 16.0f, r0.y + (ih - 2.0f - MenuLineHeight(fs)) * 0.5f),
                 items[i], fs,
                 is_sel ? IM_COL32(16, 18, 24, 255) : IM_COL32(236, 240, 248, 238));
      }
    };

    // ==================== TAB 0: MAP ====================
    if (pause_hub_tab_ == PauseHubTab::kMap) {
      const float left_w = std::clamp(w * 0.25f, 190.0f, 320.0f);
      const float heading_sz = std::clamp(h * 0.056f, 24.0f, 42.0f);
      const float sub_sz = std::clamp(h * 0.025f, 12.0f, 18.0f);
      const char* m_title =
          pause_data_.mission_title.empty() ? "New York" : pause_data_.mission_title.c_str();
      const float title_fit = FitTextSize(m_title, heading_sz, left_w + 60.0f);
      MenuText(dl, ImVec2(pad_x, content_top + 4.0f), m_title, title_fit,
               IM_COL32(255, 255, 255, 255));
      float ly = content_top + 4.0f + MenuLineHeight(title_fit) + 8.0f;
      if (pause_data_.mission_objectives.empty()) {
        MenuText(dl, ImVec2(pad_x, ly), "Game paused.", sub_sz, IM_COL32(174, 180, 194, 235));
        ly += MenuLineHeight(sub_sz) + 6.0f;
      } else {
        for (const std::string& obj : pause_data_.mission_objectives) {
          const float ofit = FitTextSize(obj.c_str(), sub_sz, left_w + 40.0f);
          MenuText(dl, ImVec2(pad_x, ly), obj.c_str(), ofit, IM_COL32(198, 204, 218, 240));
          ly += MenuLineHeight(ofit) + 4.0f;
        }
      }

      static constexpr const char* kMapItems[] = {
          "Resume game", "Show me on the map", "Whole city", "Original pause menu",
      };
      if (nav.delta_y != 0) {
        pause_map_sel_ = WrapIndex(pause_map_sel_, nav.delta_y, 4);
        wos::hooks::RequestPlayUiSfx(nav.delta_y < 0 ? "ui_scroll_up" : "ui_scroll_down");
      }
      int map_clicked = -1;
      const float list_y = std::max(ly + 24.0f * k, content_top + (content_bottom - content_top) * 0.34f);
      const float list_ih = std::clamp(h * 0.068f, 34.0f, 48.0f);
      draw_sliding_list("ph-map", kMapItems, 4, pause_map_sel_, pad_x, list_y, left_w, list_ih,
                        map_clicked);
      const int map_act = map_clicked >= 0 ? map_clicked : (nav.confirm ? pause_map_sel_ : -1);

      // Compute city bounds from live markers + player position (fallback to Manhattan scale).
      float min_x = -1200.0f, max_x = 1200.0f, min_z = -2400.0f, max_z = 2400.0f;
      if (!pause_data_.markers.empty() || pause_data_.has_player_pos) {
        bool seeded = false;
        auto grow = [&](float px, float pz) {
          if (!seeded) {
            min_x = max_x = px;
            min_z = max_z = pz;
            seeded = true;
          } else {
            min_x = std::min(min_x, px);
            max_x = std::max(max_x, px);
            min_z = std::min(min_z, pz);
            max_z = std::max(max_z, pz);
          }
        };
        if (pause_data_.has_player_pos) grow(pause_data_.player_x, pause_data_.player_z);
        for (const auto& mk : pause_data_.markers) grow(mk.x, mk.z);
        const float pad_world = 420.0f;
        min_x -= pad_world;
        max_x += pad_world;
        min_z -= pad_world;
        max_z += pad_world;
      }
      const float city_cx = (min_x + max_x) * 0.5f;
      const float city_cz = (min_z + max_z) * 0.5f;
      const float city_span = std::max({800.0f, max_x - min_x, max_z - min_z});

      if (!pause_map_initialized_) {
        pause_map_initialized_ = true;
        if (pause_data_.has_player_pos) {
          pause_map_cam_x_ = pause_map_target_x_ = pause_data_.player_x;
          pause_map_cam_z_ = pause_map_target_z_ = pause_data_.player_z;
          pause_map_zoom_ = pause_map_target_zoom_ = 1.9f;
        } else {
          pause_map_cam_x_ = pause_map_target_x_ = city_cx;
          pause_map_cam_z_ = pause_map_target_z_ = city_cz;
          pause_map_zoom_ = pause_map_target_zoom_ = 1.0f;
        }
      }

      if (map_act == 0) {
        request_resume = true;
      } else if (map_act == 1 && pause_data_.has_player_pos) {
        pause_map_target_x_ = pause_data_.player_x;
        pause_map_target_z_ = pause_data_.player_z;
        pause_map_target_zoom_ = 2.4f;
        wos::hooks::RequestPlayUiSfx("ui_button_ok");
      } else if (map_act == 2) {
        pause_map_target_x_ = city_cx;
        pause_map_target_z_ = city_cz;
        pause_map_target_zoom_ = 1.0f;
        wos::hooks::RequestPlayUiSfx("ui_button_ok");
      } else if (map_act == 3) {
        request_native_pause = true;
      }

      // Interactive Tactical Map Canvas
      const float map_x0 = pad_x + left_w + std::max(18.0f, 34.0f * k);
      const float map_y0 = content_top;
      const float map_x1 = w - pad_x;
      const float map_y1 = content_bottom;
      const float map_w = std::max(120.0f, map_x1 - map_x0);
      const float map_h = std::max(120.0f, map_y1 - map_y0);
      const ImVec2 mc((map_x0 + map_x1) * 0.5f, (map_y0 + map_y1) * 0.5f);

      // Right-stick pan & LT/RT zoom
      if (std::abs(lg.thumb_rx) > 7000 || std::abs(lg.thumb_ry) > 7000) {
        const float px_per_unit = (std::min(map_w, map_h) * 0.85f * pause_map_zoom_) / city_span;
        const float pan_spd = 420.0f / std::max(0.05f, px_per_unit);
        pause_map_target_x_ += (static_cast<float>(lg.thumb_rx) / 32767.0f) * pan_spd * dt;
        pause_map_target_z_ -= (static_cast<float>(lg.thumb_ry) / 32767.0f) * pan_spd * dt;
      }
      if (lt > 40 || rt > 40) {
        const float dz = (static_cast<float>(rt) - static_cast<float>(lt)) / 255.0f;
        pause_map_target_zoom_ =
            std::clamp(pause_map_target_zoom_ * std::exp(dz * dt * 1.8f), 0.65f, 6.0f);
      }

      // Map card surface + touch pan/wheel zoom hit area
      dl.AddRectFilled(ImVec2(map_x0, map_y0), ImVec2(map_x1, map_y1), IM_COL32(12, 16, 26, 224),
                       6.0f);
      dl.AddRect(ImVec2(map_x0, map_y0), ImVec2(map_x1, map_y1), IM_COL32(255, 255, 255, 26),
                 6.0f, 0, MenuPx(1.0f));
      ImGui::SetCursorScreenPos(ImVec2(map_x0, map_y0));
      ImGui::InvisibleButton("##ph-map-canvas", ImVec2(map_w, map_h));
      const bool map_hovered = ImGui::IsItemHovered();
      if (ImGui::IsItemActive() && io.MouseDown[0]) {
        const float px_per_unit = (std::min(map_w, map_h) * 0.85f * pause_map_zoom_) / city_span;
        if (px_per_unit > 0.0001f &&
            (std::fabs(io.MouseDelta.x) > 0.1f || std::fabs(io.MouseDelta.y) > 0.1f)) {
          pause_map_target_x_ -= io.MouseDelta.x / px_per_unit;
          pause_map_target_z_ -= io.MouseDelta.y / px_per_unit;
          pause_map_dragging_ = true;
        }
      } else {
        pause_map_dragging_ = false;
      }
      if (map_hovered && std::fabs(io.MouseWheel) > 0.01f) {
        pause_map_target_zoom_ =
            std::clamp(pause_map_target_zoom_ * std::exp(io.MouseWheel * 0.18f), 0.65f, 6.0f);
      }

      // Smooth camera interpolation
      pause_map_cam_x_ += (pause_map_target_x_ - pause_map_cam_x_) * std::min(1.0f, dt * 10.0f);
      pause_map_cam_z_ += (pause_map_target_z_ - pause_map_cam_z_) * std::min(1.0f, dt * 10.0f);
      pause_map_zoom_ += (pause_map_target_zoom_ - pause_map_zoom_) * std::min(1.0f, dt * 10.0f);

      const float ppu = (std::min(map_w, map_h) * 0.85f * pause_map_zoom_) / city_span;
      auto to_screen = [&](float wx, float wz) -> ImVec2 {
        return ImVec2(mc.x + (wx - pause_map_cam_x_) * ppu, mc.y + (wz - pause_map_cam_z_) * ppu);
      };

      dl.PushClipRect(ImVec2(map_x0 + 2.0f, map_y0 + 2.0f), ImVec2(map_x1 - 2.0f, map_y1 - 2.0f),
                      true);
      // Blueprint district grid
      const float grid_step_world = 250.0f;
      const float gx_start = std::floor((pause_map_cam_x_ - map_w / std::max(0.01f, ppu)) / grid_step_world) * grid_step_world;
      const float gx_end = pause_map_cam_x_ + map_w / std::max(0.01f, ppu);
      const float gz_start = std::floor((pause_map_cam_z_ - map_h / std::max(0.01f, ppu)) / grid_step_world) * grid_step_world;
      const float gz_end = pause_map_cam_z_ + map_h / std::max(0.01f, ppu);
      for (float gx = gx_start; gx <= gx_end; gx += grid_step_world) {
        const ImVec2 a = to_screen(gx, gz_start);
        const ImVec2 b = to_screen(gx, gz_end);
        dl.AddLine(a, b, IM_COL32(72, 98, 138, 34), 1.0f);
      }
      for (float gz = gz_start; gz <= gz_end; gz += grid_step_world) {
        const ImVec2 a = to_screen(gx_start, gz);
        const ImVec2 b = to_screen(gx_end, gz);
        dl.AddLine(a, b, IM_COL32(72, 98, 138, 34), 1.0f);
      }
      // City bounds silhouette frame
      const ImVec2 cb0 = to_screen(min_x, min_z);
      const ImVec2 cb1 = to_screen(max_x, max_z);
      dl.AddRectFilled(cb0, cb1, IM_COL32(28, 42, 68, 92), 18.0f);
      dl.AddRect(cb0, cb1, IM_COL32(102, 138, 194, 90), 18.0f, 0, MenuPx(1.5f));

      // Pulsing radar ring around player
      if (pause_data_.has_player_pos) {
        const ImVec2 sp = to_screen(pause_data_.player_x, pause_data_.player_z);
        const float pulse = std::fmod(static_cast<float>(now_ms) * 0.00055f, 1.0f);
        const float pr = (18.0f + pulse * 62.0f) * std::clamp(pause_map_zoom_, 0.8f, 1.6f);
        const ImU32 pc = (accent & 0x00FFFFFFu) | (static_cast<ImU32>((1.0f - pulse) * 140.0f) << 24);
        dl.AddCircle(sp, pr, pc, 40, MenuPx(2.0f));
      }

      // Live MapMgr markers
      const bool can_tap_markers = !pause_map_dragging_ && io.MouseClicked[0] && map_hovered;
      for (size_t i = 0; i < pause_data_.markers.size(); ++i) {
        const auto& mk = pause_data_.markers[i];
        const ImVec2 p = to_screen(mk.x, mk.z);
        if (p.x < map_x0 - 20.0f || p.x > map_x1 + 20.0f || p.y < map_y0 - 20.0f || p.y > map_y1 + 20.0f) {
          continue;
        }
        const ImU32 mcol = MapMarkerKindColor(mk.kind, accent);
        const bool is_mission = (mk.kind == 0x1E);
        const bool is_sel = (pause_map_selected_marker_ == static_cast<int>(i));
        const float mr = is_mission ? 11.0f : 7.5f;
        if (is_mission) {
          const ImVec2 dm[4] = {ImVec2(p.x, p.y - mr - 2.0f), ImVec2(p.x + mr + 2.0f, p.y),
                                ImVec2(p.x, p.y + mr + 2.0f), ImVec2(p.x - mr - 2.0f, p.y)};
          dl.AddConvexPolyFilled(dm, 4, mcol);
          dl.AddPolyline(dm, 4, IM_COL32(255, 255, 255, 240), ImDrawFlags_Closed, MenuPx(1.8f));
        } else {
          dl.AddCircleFilled(p, mr, mcol, 16);
          dl.AddCircle(p, mr, IM_COL32(255, 255, 255, is_sel ? 255 : 185), 16,
                       MenuPx(is_sel ? 2.4f : 1.2f));
        }
        if (is_mission && pause_data_.has_player_pos) {
          const float dx = mk.x - pause_data_.player_x;
          const float dz = mk.z - pause_data_.player_z;
          char db[24];
          FormatDistance(std::sqrt(dx * dx + dz * dz), db, sizeof(db));
          const float dsz = std::max(10.5f, 12.5f * k);
          MenuText(dl, ImVec2(p.x, p.y + mr + 5.0f), db, dsz, IM_COL32(255, 255, 255, 245),
                   ui::TextAlign::kCenter);
        }
        if (can_tap_markers) {
          const float ddx = io.MousePos.x - p.x;
          const float ddy = io.MousePos.y - p.y;
          if (ddx * ddx + ddy * ddy <= (mr + 14.0f) * (mr + 14.0f)) {
            pause_map_selected_marker_ = static_cast<int>(i);
            wos::hooks::RequestPlayUiSfx("ui_scroll_up");
          }
        }
      }

      // Player pin
      if (pause_data_.has_player_pos) {
        const ImVec2 sp = to_screen(pause_data_.player_x, pause_data_.player_z);
        dl.AddTriangleFilled(ImVec2(sp.x - 6.0f, sp.y - 10.0f), ImVec2(sp.x + 6.0f, sp.y - 10.0f),
                             sp, IM_COL32(255, 255, 255, 255));
        dl.AddCircleFilled(ImVec2(sp.x, sp.y - 18.0f), 11.5f, accent, 20);
        dl.AddCircle(ImVec2(sp.x, sp.y - 18.0f), 11.5f, IM_COL32(255, 255, 255, 255), 20,
                     MenuPx(2.0f));
      } else {
        const float nsz = std::max(13.0f, 15.0f * k);
        MenuText(dl, ImVec2(mc.x, mc.y - MenuLineHeight(nsz) * 0.5f),
                 "Player position unavailable while loading", nsz, IM_COL32(180, 188, 204, 210),
                 ui::TextAlign::kCenter);
      }

      // Compact touch zoom toolbar (+ / - / ME / ALL) pinned top-right of map canvas
      {
        const float bs = std::clamp(map_h * 0.088f, 28.0f, 40.0f);
        const float bgap = 6.0f;
        const float bx0 = map_x1 - bs - 10.0f;
        float by0 = map_y0 + 10.0f;
        auto map_btn = [&](const char* id, const char* lbl, auto on_tap) {
          const ImVec2 p0(bx0, by0);
          const ImVec2 p1(bx0 + bs, by0 + bs);
          ImGui::SetCursorScreenPos(p0);
          if (ImGui::InvisibleButton(id, ImVec2(bs, bs))) {
            on_tap();
            wos::hooks::RequestPlayUiSfx("ui_button_ok");
          }
          const bool hov = ImGui::IsItemHovered();
          dl.AddRectFilled(p0, p1, hov ? IM_COL32(48, 54, 70, 240) : IM_COL32(16, 20, 30, 224),
                           4.0f);
          dl.AddRect(p0, p1, hov ? accent : IM_COL32(255, 255, 255, 90), 4.0f, 0, MenuPx(1.2f));
          const float f = bs * 0.40f;
          MenuText(dl, ImVec2((p0.x + p1.x) * 0.5f, (p0.y + p1.y - MenuLineHeight(f)) * 0.5f),
                   lbl, f, IM_COL32(255, 255, 255, 245), ui::TextAlign::kCenter);
          by0 += bs + bgap;
        };
        map_btn("##ph-zm-in", "+", [&] {
          pause_map_target_zoom_ = std::clamp(pause_map_target_zoom_ * 1.35f, 0.65f, 6.0f);
        });
        map_btn("##ph-zm-out", "-", [&] {
          pause_map_target_zoom_ = std::clamp(pause_map_target_zoom_ / 1.35f, 0.65f, 6.0f);
        });
        if (pause_data_.has_player_pos) {
          map_btn("##ph-zm-me", "ME", [&] {
            pause_map_target_x_ = pause_data_.player_x;
            pause_map_target_z_ = pause_data_.player_z;
            pause_map_target_zoom_ = 2.4f;
          });
        }
        map_btn("##ph-zm-all", "ALL", [&] {
          pause_map_target_x_ = city_cx;
          pause_map_target_z_ = city_cz;
          pause_map_target_zoom_ = 1.0f;
        });
      }

      // Selected marker info strip (bottom-left of map canvas)
      if (pause_map_selected_marker_ >= 0 &&
          pause_map_selected_marker_ < static_cast<int>(pause_data_.markers.size())) {
        const auto& mk = pause_data_.markers[pause_map_selected_marker_];
        char dist_s[32] = "";
        if (pause_data_.has_player_pos) {
          const float dx = mk.x - pause_data_.player_x;
          const float dz = mk.z - pause_data_.player_z;
          FormatDistance(std::sqrt(dx * dx + dz * dz), dist_s, sizeof(dist_s));
        }
        const ImVec2 c0(map_x0 + 12.0f, map_y1 - 54.0f);
        const ImVec2 c1(map_x0 + std::min(320.0f, map_w * 0.62f), map_y1 - 12.0f);
        dl.AddRectFilled(c0, c1, IM_COL32(8, 10, 16, 232), 4.0f);
        dl.AddRectFilled(c0, ImVec2(c0.x + 4.0f, c1.y), MapMarkerKindColor(mk.kind, accent));
        const float lsz = 13.5f;
        MenuText(dl, ImVec2(c0.x + 12.0f, c0.y + 5.0f), MapMarkerKindLabel(mk.kind, mk.label), lsz,
                 IM_COL32(255, 255, 255, 250));
        if (dist_s[0] != '\0') {
          MenuText(dl, ImVec2(c0.x + 12.0f, c0.y + 23.0f), dist_s, 11.5f,
                   IM_COL32(182, 190, 206, 235));
        }
      }
      dl.PopClipRect();
    }
    // ==================== TAB 1: SKILLS ====================
    else if (pause_hub_tab_ == PauseHubTab::kSkills) {
      if (x_edge) {
        pause_skill_suit_ = 1 - pause_skill_suit_;
        pause_skill_cat_ = 0;
        pause_skill_sel_idx_ = -1;
        wos::hooks::RequestPlayUiSfx("ui_SCREEN_SWITCH");
      }
      const float suit_w = std::clamp(w * 0.14f, 120.0f, 180.0f);
      const float suit_h = std::clamp(h * 0.056f, 28.0f, 40.0f);
      const float sw_half = suit_w * 0.5f;
      for (int s = 0; s < 2; ++s) {
        const ImVec2 b0(pad_x + s * sw_half, content_top);
        const ImVec2 b1(b0.x + sw_half, b0.y + suit_h);
        ImGui::SetCursorScreenPos(b0);
        if (ImGui::InvisibleButton(s == 0 ? "##ph-suit-red" : "##ph-suit-blk",
                                   ImVec2(sw_half, suit_h))) {
          if (pause_skill_suit_ != s) {
            pause_skill_suit_ = s;
            pause_skill_cat_ = 0;
            pause_skill_sel_idx_ = -1;
            wos::hooks::RequestPlayUiSfx("ui_SCREEN_SWITCH");
          }
        }
        const bool on = (pause_skill_suit_ == s);
        dl.AddRectFilled(b0, b1, on ? accent : IM_COL32(255, 255, 255, 20));
        const float fs = suit_h * 0.44f;
        MenuText(dl, ImVec2((b0.x + b1.x) * 0.5f, (b0.y + b1.y - MenuLineHeight(fs)) * 0.5f),
                 s == 0 ? "Red" : "Black", fs, IM_COL32(255, 255, 255, on ? 255 : 210),
                 ui::TextAlign::kCenter);
      }

      // Build category list for active suit
      const int max_cats = pause_skill_suit_ == 0 ? 6 : 7;
      int cat_owned[7]{};
      int cat_total[7]{};
      for (const auto& u : pause_data_.upgrades) {
        if ((u.black_suit ? 1 : 0) != pause_skill_suit_) continue;
        const int ci = std::clamp(static_cast<int>(u.category), 0, 6);
        ++cat_total[ci];
        if (u.state == 3) ++cat_owned[ci];
      }
      if (pause_skill_cat_ >= max_cats) pause_skill_cat_ = 0;
      static bool s_sk_lt_prev = false, s_sk_rt_prev = false;
      const bool sk_lt_e = (lt > 128) && !s_sk_lt_prev;
      const bool sk_rt_e = (rt > 128) && !s_sk_rt_prev;
      s_sk_lt_prev = (lt > 128);
      s_sk_rt_prev = (rt > 128);
      if (sk_lt_e || sk_rt_e) {
        pause_skill_cat_ = WrapIndex(pause_skill_cat_, sk_rt_e ? 1 : -1, max_cats);
        pause_skill_sel_idx_ = -1;
        wos::hooks::RequestPlayUiSfx("ui_scroll_up");
      }

      const float cat_y0 = content_top + suit_h + 14.0f;
      const float cat_w = std::clamp(w * 0.19f, 150.0f, 240.0f);
      const float cat_ih = std::clamp(h * 0.062f, 30.0f, 44.0f);
      for (int c = 0; c < max_cats; ++c) {
        const ImVec2 r0(pad_x, cat_y0 + c * cat_ih);
        const ImVec2 r1(r0.x + cat_w, r0.y + cat_ih - 2.0f);
        ImGui::SetCursorScreenPos(r0);
        char cid[24];
        std::snprintf(cid, sizeof(cid), "##ph-scat-%d", c);
        if (ImGui::InvisibleButton(cid, ImVec2(cat_w, cat_ih))) {
          pause_skill_cat_ = c;
          pause_skill_sel_idx_ = -1;
          wos::hooks::RequestPlayUiSfx("ui_scroll_up");
        }
        const bool sel = (c == pause_skill_cat_);
        if (sel) {
          dl.AddRectFilled(r0, r1, IM_COL32(255, 255, 255, 255));
          dl.AddRectFilled(ImVec2(r0.x - 5.0f, r0.y), ImVec2(r0.x - 1.0f, r1.y), accent);
        } else if (ImGui::IsItemHovered()) {
          dl.AddRectFilled(r0, r1, IM_COL32(255, 255, 255, 18));
        }
        const float fs = std::clamp(cat_ih * 0.41f, 12.0f, 17.0f);
        const ImU32 tc = sel ? IM_COL32(16, 18, 24, 255) : IM_COL32(232, 236, 246, 238);
        MenuText(dl, ImVec2(r0.x + 12.0f, r0.y + (cat_ih - 2.0f - MenuLineHeight(fs)) * 0.5f),
                 kPauseSkillCatNames[c], fs, tc);
        char cnt[24];
        std::snprintf(cnt, sizeof(cnt), "%d/%d", cat_owned[c], cat_total[c]);
        MenuText(dl, ImVec2(r1.x - 10.0f, r0.y + (cat_ih - 2.0f - MenuLineHeight(fs * 0.85f)) * 0.5f),
                 cnt, fs * 0.85f,
                 sel ? IM_COL32(60, 66, 80, 220) : IM_COL32(160, 168, 186, 210),
                 ui::TextAlign::kRight);
      }

      // Collect filtered upgrades
      std::vector<const wos::hooks::PauseUpgradeEntry*> items;
      for (const auto& u : pause_data_.upgrades) {
        if ((u.black_suit ? 1 : 0) == pause_skill_suit_ &&
            static_cast<int>(u.category) == pause_skill_cat_) {
          items.push_back(&u);
        }
      }
      int sel_pos = 0;
      if (!items.empty()) {
        bool found = false;
        for (size_t i = 0; i < items.size(); ++i) {
          if (items[i]->index == pause_skill_sel_idx_) {
            sel_pos = static_cast<int>(i);
            found = true;
            break;
          }
        }
        if (!found) {
          pause_skill_sel_idx_ = items[0]->index;
          sel_pos = 0;
        }
        if (nav.delta_x != 0 || nav.delta_y != 0) {
          const int cols = 4;
          const int d = nav.delta_x + nav.delta_y * cols;
          sel_pos = WrapIndex(sel_pos, d, static_cast<int>(items.size()));
          pause_skill_sel_idx_ = items[static_cast<size_t>(sel_pos)]->index;
          wos::hooks::RequestPlayUiSfx("ui_scroll_up");
        }
      }

      const float detail_h = std::clamp(h * 0.20f, 88.0f, 138.0f);
      const float grid_x = pad_x + cat_w + std::max(18.0f, 28.0f * k);
      const float grid_w = std::max(200.0f, w - pad_x - grid_x);
      const float grid_h = std::max(80.0f, content_bottom - content_top - detail_h - 10.0f);
      ImGui::SetCursorScreenPos(ImVec2(grid_x, content_top));
      PushMenuScrollbarStyle();
      ImGui::BeginChild("##ph-skill-grid", ImVec2(grid_w, grid_h), false,
                        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoNav);
      {
        BeginChildSwipe(g_rows_swipe, io, now_ms, 12.0f);
        ImDrawList& sdl = *ImGui::GetWindowDrawList();
        const int cols = grid_w > 540.0f ? 4 : 3;
        const float gap = 10.0f;
        const float card_w = (grid_w - gap * (cols - 1) - 8.0f) / static_cast<float>(cols);
        const float card_h = std::clamp(card_w * 0.56f, 52.0f, 76.0f);
        const ImVec2 base = ImGui::GetCursorScreenPos();
        const int rows = (static_cast<int>(items.size()) + cols - 1) / cols;
        for (size_t i = 0; i < items.size(); ++i) {
          const auto* u = items[i];
          const int r = static_cast<int>(i) / cols;
          const int c = static_cast<int>(i) % cols;
          const ImVec2 p0(base.x + 4.0f + c * (card_w + gap), base.y + 4.0f + r * (card_h + gap));
          const ImVec2 p1(p0.x + card_w, p0.y + card_h);
          ImGui::SetCursorScreenPos(p0);
          char uid[32];
          std::snprintf(uid, sizeof(uid), "##ph-u-%d", u->index);
          if (ImGui::InvisibleButton(uid, ImVec2(card_w, card_h)) &&
              !g_rows_swipe.dragging_v && !g_rows_swipe.just_released_drag) {
            pause_skill_sel_idx_ = u->index;
            wos::hooks::RequestPlayUiSfx("ui_scroll_up");
          }
          const bool sel = (u->index == pause_skill_sel_idx_);
          const bool owned = (u->state == 3);
          const bool avail = (u->state == 1);
          sdl.AddRectFilled(p0, p1,
                            owned ? IM_COL32(28, 32, 46, 245)
                                  : (avail ? IM_COL32(24, 28, 40, 238) : IM_COL32(18, 20, 28, 224)),
                            2.0f);
          if (owned) {
            sdl.AddRectFilled(ImVec2(p0.x, p1.y - 5.0f), p1, accent);
          } else if (avail) {
            sdl.AddRect(p0, p1, IM_COL32(255, 255, 255, 220), 2.0f, 0, MenuPx(1.8f));
          } else {
            sdl.AddRect(p0, p1, IM_COL32(255, 255, 255, 28), 2.0f, 0, MenuPx(1.0f));
          }
          if (sel) {
            sdl.AddRect(ImVec2(p0.x - 3.0f, p0.y - 3.0f), ImVec2(p1.x + 3.0f, p1.y + 3.0f),
                        IM_COL32(255, 255, 255, 255), 3.0f, 0, MenuPx(3.0f));
          }
          const float nsz = FitTextSize(u->name.c_str(), 13.5f, card_w - 14.0f);
          MenuText(sdl, ImVec2(p0.x + 8.0f, p0.y + 8.0f), u->name.c_str(), nsz,
                   owned ? IM_COL32(255, 255, 255, 255)
                         : (avail ? IM_COL32(236, 240, 248, 245) : IM_COL32(142, 150, 168, 215)));
          const char* badge = owned ? "LEARNED" : (avail ? "AVAILABLE" : "LOCKED");
          char cost_lbl[32];
          if (avail && u->cost > 0.0f) {
            std::snprintf(cost_lbl, sizeof(cost_lbl), "%d XP", static_cast<int>(u->cost));
            badge = cost_lbl;
          }
          MenuText(sdl, ImVec2(p0.x + 8.0f, p1.y - MenuLineHeight(10.5f) - 8.0f), badge, 10.5f,
                   owned ? accent : (avail ? IM_COL32(255, 255, 255, 220) : IM_COL32(118, 126, 144, 200)));
        }
        ImGui::SetCursorScreenPos(ImVec2(base.x, base.y + rows * (card_h + gap) + 8.0f));
        ImGui::Dummy(ImVec2(grid_w - 8.0f, 4.0f));
        EndChildSwipe(g_rows_swipe, io);
      }
      ImGui::EndChild();
      PopMenuScrollbarStyle();

      // Bottom Selected Upgrade Detail Bar
      const ImVec2 d0(grid_x, content_bottom - detail_h);
      const ImVec2 d1(w - pad_x, content_bottom);
      dl.AddRectFilled(d0, d1, IM_COL32(14, 17, 26, 238), 4.0f);
      dl.AddRect(d0, d1, IM_COL32(255, 255, 255, 24), 4.0f, 0, MenuPx(1.0f));
      if (!items.empty()) {
        const auto* u = items[static_cast<size_t>(sel_pos)];
        const bool owned = (u->state == 3);
        const bool avail = (u->state == 1);
        const bool can_afford = avail && pause_data_.xp >= static_cast<int32_t>(u->cost);
        const float tsz = std::clamp(detail_h * 0.24f, 16.0f, 24.0f);
        MenuText(dl, ImVec2(d0.x + 16.0f, d0.y + 10.0f), u->name.c_str(), tsz,
                 IM_COL32(255, 255, 255, 255));
        const char* body = !u->desc.empty() ? u->desc.c_str()
                                            : (!u->instr.empty() ? u->instr.c_str()
                                                                 : "Combat upgrade from UpgradeMgr.");
        MenuText(dl, ImVec2(d0.x + 16.0f, d0.y + 12.0f + MenuLineHeight(tsz) + 2.0f), body,
                 FitTextSize(body, 13.0f, (d1.x - d0.x) - 220.0f), IM_COL32(198, 204, 218, 235));
        if (!u->instr.empty() && !u->desc.empty()) {
          MenuText(dl, ImVec2(d0.x + 16.0f, d1.y - MenuLineHeight(12.0f) - 10.0f),
                   u->instr.c_str(), FitTextSize(u->instr.c_str(), 12.0f, (d1.x - d0.x) - 220.0f),
                   IM_COL32(166, 174, 192, 220));
        }

        const float bw = std::clamp((d1.x - d0.x) * 0.24f, 120.0f, 180.0f);
        const float bh = std::clamp(detail_h * 0.40f, 34.0f, 46.0f);
        const ImVec2 b0(d1.x - bw - 16.0f, d1.y - bh - 12.0f);
        const ImVec2 b1(d1.x - 16.0f, d1.y - 12.0f);
        const char* btn_lbl = owned ? "Learned" : (avail ? (can_afford ? "Learn" : "Need XP") : "Locked");
        if (u->cost > 0.0f && !owned) {
          char cost_b[32];
          std::snprintf(cost_b, sizeof(cost_b), "%d XP", static_cast<int>(u->cost));
          MenuText(dl, ImVec2(b0.x, d0.y + 12.0f), cost_b, 20.0f, IM_COL32(255, 255, 255, 255));
        }
        ImGui::SetCursorScreenPos(b0);
        const bool btn_hit = ImGui::InvisibleButton("##ph-skill-buy", ImVec2(bw, bh));
        const bool trigger_buy = (btn_hit || nav.confirm) && can_afford;
        if (trigger_buy) {
          wos::hooks::RequestUpgradePurchase(u->index);
        } else if ((btn_hit || nav.confirm) && !owned) {
          wos::hooks::RequestPlayUiSfx("ui_button_deny");
        }
        dl.AddRectFilled(b0, b1,
                         can_afford ? IM_COL32(255, 255, 255, 255) : IM_COL32(255, 255, 255, 28),
                         2.0f);
        MenuText(dl, ImVec2((b0.x + b1.x) * 0.5f, (b0.y + b1.y - MenuLineHeight(15.0f)) * 0.5f),
                 btn_lbl, 15.0f,
                 can_afford ? IM_COL32(16, 18, 24, 255) : IM_COL32(195, 200, 212, 235),
                 ui::TextAlign::kCenter);
      }
    }
    // ==================== TAB 2: ALLIES ====================
    else if (pause_hub_tab_ == PauseHubTab::kAllies) {
      if (nav.delta_y != 0) {
        pause_ally_sel_ = WrapIndex(pause_ally_sel_, nav.delta_y, 7);
        wos::hooks::RequestPlayUiSfx(nav.delta_y < 0 ? "ui_scroll_up" : "ui_scroll_down");
      }
      const float lw = std::clamp(w * 0.28f, 200.0f, 320.0f);
      const float ih = std::clamp(h * 0.068f, 32.0f, 48.0f);
      float ay = content_top;
      for (int i = 0; i < 7; ++i) {
        if (i == 0 || i == 3) {
          MenuText(dl, ImVec2(pad_x, ay + (i == 3 ? 10.0f : 0.0f)),
                   i == 0 ? "Hero allies" : "Symbiote allies", 13.0f,
                   IM_COL32(174, 180, 194, 230));
          ay += (i == 3 ? 30.0f : 20.0f);
        }
        const auto& al = pause_data_.allies[i];
        const ImVec2 r0(pad_x, ay);
        const ImVec2 r1(pad_x + lw, ay + ih - 4.0f);
        ImGui::SetCursorScreenPos(r0);
        char aid[24];
        std::snprintf(aid, sizeof(aid), "##ph-ally-%d", i);
        if (ImGui::InvisibleButton(aid, ImVec2(lw, ih - 2.0f))) {
          pause_ally_sel_ = i;
          wos::hooks::RequestPlayUiSfx("ui_scroll_up");
        }
        const bool sel = (pause_ally_sel_ == i);
        const ImU32 acol = al.symbiote_side ? col_sym : col_red;
        dl.AddRectFilled(r0, r1, sel ? IM_COL32(255, 255, 255, 255) : IM_COL32(255, 255, 255, 16));
        dl.AddRectFilled(r0, ImVec2(r0.x + 5.0f, r1.y), acol);
        const float fs = std::clamp(ih * 0.40f, 13.0f, 18.0f);
        MenuText(dl, ImVec2(r0.x + 16.0f, r0.y + (ih - 4.0f - MenuLineHeight(fs)) * 0.5f),
                 al.name, fs, sel ? IM_COL32(16, 18, 24, 255) : IM_COL32(240, 244, 252, 240));
        MenuText(dl, ImVec2(r1.x - 10.0f, r0.y + (ih - 4.0f - MenuLineHeight(11.0f)) * 0.5f),
                 al.unlocked ? "UNLOCKED" : "LOCKED", 11.0f,
                 al.unlocked ? (sel ? acol : IM_COL32(110, 224, 152, 240))
                             : (sel ? IM_COL32(80, 86, 102, 220) : IM_COL32(138, 146, 164, 200)),
                 ui::TextAlign::kRight);
        ay += ih;
      }

      // Detail card
      const auto& al = pause_data_.allies[pause_ally_sel_];
      const float dx = pad_x + lw + 36.0f;
      const ImU32 acol = al.symbiote_side ? col_sym : col_red;
      MenuText(dl, ImVec2(dx, content_top + 18.0f), al.name, 36.0f, IM_COL32(255, 255, 255, 255));
      dl.AddRectFilled(ImVec2(dx, content_top + 64.0f), ImVec2(dx + 120.0f, content_top + 68.0f), acol);
      MenuText(dl, ImVec2(dx, content_top + 82.0f), al.role, 16.0f, IM_COL32(204, 210, 224, 238));
      MenuText(dl, ImVec2(dx, content_top + 116.0f),
               al.unlocked ? "Ready to summon in combat with D-Pad Down."
                           : "Progress further in the story to unlock this ally.",
               14.0f, al.unlocked ? IM_COL32(118, 228, 158, 238) : IM_COL32(168, 176, 194, 220));
    }
    // ==================== TAB 3: STATUS ====================
    else if (pause_hub_tab_ == PauseHubTab::kStatus) {
      MenuText(dl, ImVec2(pad_x, content_top + 4.0f), "Spider-Man status",
               std::clamp(h * 0.056f, 24.0f, 40.0f), IM_COL32(255, 255, 255, 255));
      const float gx0 = pad_x;
      const float gy0 = content_top + std::clamp(h * 0.11f, 52.0f, 82.0f);
      const float cw = std::clamp(w * 0.24f, 180.0f, 280.0f);
      const float ch = std::clamp(h * 0.18f, 76.0f, 118.0f);
      auto stat_card = [&](int col, int row, const char* lbl, const char* val, const char* sub,
                           ImU32 bar_col) {
        const ImVec2 p0(gx0 + col * (cw + 18.0f), gy0 + row * (ch + 16.0f));
        const ImVec2 p1(p0.x + cw, p0.y + ch);
        dl.AddRectFilled(p0, p1, IM_COL32(18, 22, 34, 220), 4.0f);
        dl.AddRectFilled(p0, ImVec2(p0.x + 4.0f, p1.y), bar_col);
        MenuText(dl, ImVec2(p0.x + 14.0f, p0.y + 10.0f), lbl, 13.0f, IM_COL32(184, 190, 206, 235));
        MenuText(dl, ImVec2(p0.x + 14.0f, p0.y + 30.0f), val, std::clamp(ch * 0.36f, 24.0f, 36.0f),
                 IM_COL32(255, 255, 255, 255));
        MenuText(dl, ImVec2(p0.x + 14.0f, p1.y - MenuLineHeight(12.0f) - 10.0f), sub, 12.0f,
                 IM_COL32(166, 174, 192, 225));
      };
      char b1[32], b2[32], b3[64], b4[32], b5[32], b6[32];
      std::snprintf(b1, sizeof(b1), "%d", pause_data_.best_combo);
      std::snprintf(b2, sizeof(b2), "%d", pause_data_.spiders_collected);
      if (pause_data_.spiders_next_level > 0) {
        std::snprintf(b3, sizeof(b3), "%d more to next level", pause_data_.spiders_next_level);
      } else {
        std::snprintf(b3, sizeof(b3), "of %d total collectibles", pause_data_.spiders_total);
      }
      const int red_pct = pause_data_.red_total > 0
                              ? (pause_data_.red_owned * 100 / pause_data_.red_total)
                              : 0;
      const int blk_pct = pause_data_.black_total > 0
                              ? (pause_data_.black_owned * 100 / pause_data_.black_total)
                              : 0;
      std::snprintf(b4, sizeof(b4), "%d %%", red_pct);
      std::snprintf(b5, sizeof(b5), "%d %%", blk_pct);
      std::snprintf(b6, sizeof(b6), "Lv %d", pause_data_.hero_level);
      stat_card(0, 0, "Best combo", b1, "hits in a row", accent);
      stat_card(1, 0, "Spiders collected", b2, b3, accent);
      stat_card(2, 0, "Hero level", b6, "from collected spiders", accent);
      stat_card(0, 1, "Red suit", b4, "upgrades bought", col_red);
      stat_card(1, 1, "Black suit", b5, "upgrades bought", col_sym);
      stat_card(2, 1, "Alignment", AlignmentLabel(align_norm, pause_data_.has_alignment),
                "shapes which allies answer", accent);
    }
    // ==================== TAB 4: SETTINGS (Reuses ALL Port Settings!) ====================
    else if (pause_hub_tab_ == PauseHubTab::kSettings) {
      const float cat_w = std::clamp(w * 0.19f, 148.0f, 224.0f);
      const float cat_ih = std::clamp(h * 0.056f, 26.0f, 36.0f);
      const int sec_cnt = static_cast<int>(MenuSection::kCount);
      ImGui::SetCursorScreenPos(ImVec2(pad_x, content_top));
      PushMenuScrollbarStyle();
      ImGui::BeginChild("##ph-set-cats", ImVec2(cat_w, content_bottom - content_top), false,
                        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoNav);
      {
        BeginChildSwipe(g_sidebar_swipe, io, now_ms, 0.0f);
        ImDrawList& sdl = *ImGui::GetWindowDrawList();
        const bool sb_block = g_sidebar_swipe.dragging_v || g_sidebar_swipe.just_released_drag;
        for (int i = 0; i < sec_cnt; ++i) {
          const bool active = static_cast<int>(active_section_) == i;
          const ImVec2 r0 = ImGui::GetCursorScreenPos();
          const ImVec2 r1(r0.x + cat_w - 6.0f, r0.y + cat_ih - 2.0f);
          if (ImGui::InvisibleButton(kMenuSectionIds[i], ImVec2(cat_w - 6.0f, cat_ih)) && !sb_block) {
            active_section_ = static_cast<MenuSection>(i);
            selected_row_ = 0;
            section_changed_ = true;
            focus_ = MenuFocus::kPane;
            wos::hooks::RequestPlayUiSfx("ui_scroll_up");
          }
          if (active) {
            sdl.AddRectFilled(r0, r1, IM_COL32(255, 255, 255, 255));
            sdl.AddRectFilled(ImVec2(r0.x, r0.y), ImVec2(r0.x + 4.0f, r1.y), accent);
          } else if (ImGui::IsItemHovered() && !sb_block) {
            sdl.AddRectFilled(r0, r1, IM_COL32(255, 255, 255, 18));
          }
          const float fs = std::clamp(cat_ih * 0.42f, 11.5f, 15.5f);
          MenuText(sdl, ImVec2(r0.x + 14.0f, r0.y + (cat_ih - 2.0f - MenuLineHeight(fs)) * 0.5f),
                   kMenuSectionNames[i], fs,
                   active ? IM_COL32(16, 18, 24, 255) : IM_COL32(230, 236, 246, 235));
        }
        EndChildSwipe(g_sidebar_swipe, io);
      }
      ImGui::EndChild();
      PopMenuScrollbarStyle();

      // Switch settings category via LT / RT
      static bool s_st_lt_prev = false, s_st_rt_prev = false;
      const bool st_lt_e = (lt > 128) && !s_st_lt_prev;
      const bool st_rt_e = (rt > 128) && !s_st_rt_prev;
      s_st_lt_prev = (lt > 128);
      s_st_rt_prev = (rt > 128);
      if (st_lt_e || st_rt_e) {
        active_section_ = static_cast<MenuSection>(
            WrapIndex(static_cast<int>(active_section_), st_rt_e ? 1 : -1, sec_cnt));
        selected_row_ = 0;
        section_changed_ = true;
        wos::hooks::RequestPlayUiSfx("ui_scroll_up");
      }

      if (nav.delta_y != 0 && row_count_ > 0) {
        selected_row_ = WrapIndex(selected_row_, nav.delta_y, row_count_);
        g_pending_row_scroll = true;
        wos::hooks::RequestPlayUiSfx(nav.delta_y < 0 ? "ui_scroll_up" : "ui_scroll_down");
      }

      const float pane_x = pad_x + cat_w + 20.0f;
      const float desc_h = std::clamp(h * 0.08f, 34.0f, 52.0f);
      const float pane_w = std::max(200.0f, w - pad_x - pane_x);
      const float pane_h = std::max(60.0f, content_bottom - content_top - desc_h - 8.0f);
      g_row_description = SectionDescription(static_cast<int>(active_section_));
      g_rows_view_top = content_top;
      g_rows_view_bottom = content_top + pane_h;
      g_selected_row_visible = false;
      g_visible_row_min = 0x7fffffff;
      g_visible_row_max = -1;

      ImGui::SetCursorScreenPos(ImVec2(pane_x, content_top));
      ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
      PushMenuScrollbarStyle();
      ImGui::BeginChild("##ph-set-rows", ImVec2(pane_w, pane_h), false,
                        ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollbar);
      if (section_changed_) {
        ImGui::SetScrollY(0.0f);
        g_rows_swipe = {};
        section_changed_ = false;
      }
      g_setting_changed_this_frame = false;
      BeginChildSwipe(g_rows_swipe, io, now_ms, 14.0f);
      int row_cursor = 0;
      DrawSectionBody(active_section_, row_cursor, nav.delta_x, nav.confirm, true);
      row_count_ = std::max(1, row_cursor);
      selected_row_ = std::clamp(selected_row_, 0, row_count_ - 1);
      g_pending_row_scroll = false;
      if (std::abs(lg.thumb_ry) > 10000 && ImGui::GetScrollMaxY() > 1.0f) {
        const float rs = -static_cast<float>(lg.thumb_ry) / 32767.0f;
        ImGui::SetScrollY(std::clamp(ImGui::GetScrollY() + rs * 420.0f * dt, 0.0f,
                                     ImGui::GetScrollMaxY()));
      }
      EndChildSwipe(g_rows_swipe, io);
      if (g_setting_changed_this_frame) {
        g_pending_save_deadline_ms = now_ms + 350;
      } else if (g_pending_save_deadline_ms != 0 && now_ms >= g_pending_save_deadline_ms) {
        g_pending_save_deadline_ms = 0;
        SaveAllSettingsToConfig();
      }
      ImGui::EndChild();
      PopMenuScrollbarStyle();
      ImGui::PopStyleVar();

      // Description strip
      const ImVec2 d0(pane_x, content_bottom - desc_h);
      const ImVec2 d1(w - pad_x, content_bottom);
      dl.AddRectFilled(d0, d1, IM_COL32(14, 17, 26, 232), 3.0f);
      dl.AddRectFilled(d0, ImVec2(d0.x + 3.0f, d1.y), accent);
      DrawDescriptionText(dl,
                          g_row_description.empty()
                              ? std::string(SectionDescription(static_cast<int>(active_section_)))
                              : g_row_description,
                          d0, d1);
    }
    // ==================== TAB 5: GAME ====================
    else {
      static constexpr const char* kGameItems[] = {
          "Continue", "Original pause menu", "Restart app", "Quit",
      };
      if (pause_game_confirm_ != 0 && now_ms >= pause_game_confirm_deadline_ms_) {
        pause_game_confirm_ = 0;
      }
      if (nav.delta_y != 0) {
        pause_game_sel_ = WrapIndex(pause_game_sel_, nav.delta_y, 4);
        wos::hooks::RequestPlayUiSfx(nav.delta_y < 0 ? "ui_scroll_up" : "ui_scroll_down");
      }
      int g_clicked = -1;
      const float lw = std::clamp(w * 0.27f, 200.0f, 320.0f);
      const float ih = std::clamp(h * 0.068f, 34.0f, 48.0f);
      draw_sliding_list("ph-game", kGameItems, 4, pause_game_sel_, pad_x, content_top + 10.0f, lw,
                        ih, g_clicked);
      const int g_act = g_clicked >= 0 ? g_clicked : (nav.confirm ? pause_game_sel_ : -1);
      if (g_act == 0) {
        request_resume = true;
      } else if (g_act == 1) {
        request_native_pause = true;
      } else if (g_act == 2) {
        if (pause_game_confirm_ == 1) {
          SaveAllSettingsToConfig();
          rex::app::RequestRestart();
        } else {
          pause_game_confirm_ = 1;
          pause_game_confirm_deadline_ms_ = now_ms + 4000;
          wos::hooks::RequestPlayUiSfx("ui_button_ok");
        }
      } else if (g_act == 3) {
        if (pause_game_confirm_ == 2) {
          SaveAllSettingsToConfig();
          rex::app::RequestShutdown(0);
        } else {
          pause_game_confirm_ = 2;
          pause_game_confirm_deadline_ms_ = now_ms + 4000;
          wos::hooks::RequestPlayUiSfx("ui_button_ok");
        }
      }

      // Live Save Slots info panel (read from SaveMgr)
      const float rx = pad_x + lw + 36.0f;
      MenuText(dl, ImVec2(rx, content_top + 8.0f),
               pause_data_.can_save ? "Manual saving is available"
                                    : "Cannot save during an active mission",
               22.0f, IM_COL32(255, 255, 255, 255));
      MenuText(dl, ImVec2(rx, content_top + 38.0f),
               "Open \"Original pause menu\" to save or load with the game's native dialogs.",
               13.5f, IM_COL32(180, 188, 204, 230));
      float sy = content_top + 74.0f;
      for (int i = 0; i < 4; ++i) {
        const auto& sl = pause_data_.save_slots[i];
        const ImVec2 p0(rx, sy);
        const ImVec2 p1(rx + std::min(380.0f, w - pad_x - rx), sy + 44.0f);
        dl.AddRectFilled(p0, p1, IM_COL32(18, 22, 34, 220), 3.0f);
        dl.AddRectFilled(p0, ImVec2(p0.x + 3.0f, p1.y),
                         sl.valid ? accent : IM_COL32(90, 96, 114, 180));
        char sname[32], stime[48];
        if (i == 0) {
          std::snprintf(sname, sizeof(sname), "Autosave");
        } else {
          std::snprintf(sname, sizeof(sname), "Slot %d", i + 1);
        }
        if (sl.valid) {
          std::snprintf(stime, sizeof(stime), "%04d-%02d-%02d  %02d:%02d", sl.year, sl.month,
                        sl.day, sl.hour, sl.minute);
        } else {
          std::snprintf(stime, sizeof(stime), "Empty");
        }
        MenuText(dl, ImVec2(p0.x + 14.0f, p0.y + 12.0f), sname, 15.0f,
                 IM_COL32(246, 248, 252, 245));
        MenuText(dl, ImVec2(p1.x - 14.0f, p0.y + 13.0f), stime, 13.0f,
                 sl.valid ? IM_COL32(204, 210, 224, 235) : IM_COL32(128, 136, 154, 200),
                 ui::TextAlign::kRight);
        sy += 52.0f;
      }
      if (pause_game_confirm_ != 0) {
        MenuText(dl, ImVec2(pad_x, content_top + 10.0f + 4 * ih + 16.0f),
                 pause_game_confirm_ == 1 ? "Press again to restart."
                                          : "Press again to quit.",
                 15.0f, accent);
      }
    }

    // --- Bottom Contextual Legend Bar ---
    const float hint_y = h - hint_h;
    dl.AddRectFilled(ImVec2(0.0f, hint_y), ImVec2(w, h), IM_COL32(8, 10, 15, 248));
    dl.AddRectFilled(ImVec2(0.0f, hint_y), ImVec2(w, hint_y + 2.0f), accent);
    const float lsz = hint_h * 0.36f;
    const float lline = MenuLineHeight(lsz);
    const bool pointer_legend = (now_ms - last_pointer_ms_) < 2500;
    const char* tips =
        pointer_legend
            ? (pause_hub_tab_ == PauseHubTab::kMap
                   ? "TAP TABS     DRAG MAP TO PAN     +/- OR WHEEL TO ZOOM     TAP MARKER"
                   : (pause_hub_tab_ == PauseHubTab::kSkills
                          ? "TAP SUIT / CATEGORY / CARD     TAP LEARN TO PURCHASE"
                          : "TAP TABS     SWIPE TO SCROLL     TAP OPTIONS TO CHANGE"))
            : (pause_hub_tab_ == PauseHubTab::kMap
                   ? "LB/RB: TAB     R-STICK: PAN     LT/RT: ZOOM     A: SELECT     B: RESUME"
                   : (pause_hub_tab_ == PauseHubTab::kSkills
                          ? "LB/RB: TAB     LT/RT: CATEGORY     X: SUIT     A: LEARN     B: RESUME"
                          : "LB/RB: TAB     D-PAD: NAVIGATE     A: SELECT     B: RESUME"));
    MenuText(dl, ImVec2(pad_x, hint_y + (hint_h - lline) * 0.5f), tips, lsz,
             IM_COL32(214, 220, 232, 235));

    // Always-tappable RESUME pill
    {
      const float ch = std::max(24.0f, hint_h * 0.72f);
      const float cw = std::max(ch * 3.4f, MenuTextWidth("RESUME", lsz) + ch * 1.3f);
      const ImVec2 b0(w - pad_x - cw, hint_y + (hint_h - ch) * 0.5f);
      const ImVec2 b1(w - pad_x, b0.y + ch);
      ImGui::SetCursorScreenPos(b0);
      const bool hit = ImGui::InvisibleButton("##ph-resume", ImVec2(cw, ch));
      const bool hov = ImGui::IsItemHovered();
      dl.AddRectFilled(b0, b1, hov ? IM_COL32(255, 255, 255, 255) : IM_COL32(24, 28, 38, 240),
                       2.0f);
      dl.AddRect(b0, b1, hov ? accent : IM_COL32(255, 255, 255, 110), 2.0f, 0, MenuPx(1.2f));
      MenuText(dl, ImVec2((b0.x + b1.x) * 0.5f, b0.y + (ch - lline) * 0.5f), "RESUME", lsz,
               hov ? IM_COL32(16, 18, 24, 255) : IM_COL32(248, 250, 255, 250),
               ui::TextAlign::kCenter);
      if (hit) request_resume = true;
    }

    (void)skin;
    if (close_requested_) {
      close_requested_ = false;
      request_resume = true;
    }
    controls_.SetUiBlockerRect(0.0f, 0.0f, 1.0f, 1.0f);
  }
  ImGui::End();
  ImGui::PopStyleVar(4);

  if (request_resume) {
    ClosePauseHub(true);
  } else if (request_native_pause) {
    ClosePauseHub(false);
  }
}

namespace {
const char* ElementDescription(std::string_view id) noexcept {
  if (id == "hud_minimap") return "Minimap — Live radar; tap to open Pause / Map";
  if (id == "hud_health") return "Health Bar — Player health & special meter";
  if (id == "hud_boss_bar") return "Boss Bar — Boss & active target health bar";
  if (id == "hud_fps") return "FPS Meter — Live frame rate & frame time overlay";
  if (id == "lstick") return "Move — Floating left thumbstick for movement";
  if (id == "pause") return "Pause — Open the in-game Pause Menu";
  if (id == "map") return "Map — Open the city map & mission tracker";
  if (id == "allies") return "Allies — Call or dismiss Hero / Villain support";
  if (id == "suit") return "Switch Suit — Toggle Red / Black Symbiote suit";
  if (id == "sense") return "Spider-Sense — Hold to scan; tap to lock target";
  if (id == "attack") return "Attack — Ground, air & wall melee combos";
  if (id == "swing") return "Web Swing — Hold to swing; tap to Web-Zip";
  if (id == "boost") return "Jump / Boost — Jump, leap & boost swings";
  if (id == "strike") return "Web Strike — Zip straight into locked enemies";
  if (id == "shot") return "Web Shot / Grab — Shoot webs, grab & save";
  if (id == "climb") return "Climb / Wall Run — Sprint along walls & poles";
  if (id == "shield") return "Block — Guard incoming attacks & counter";
  if (id == "dodge") return "Evade — Dodge rolls & quick combat dashes";
  if (id == "special") return "Specials — Open radial suit special attacks";
  if (id == "talk") return "Interact — Speak with allies & trigger prompts";
  return "Tap or drag any button or HUD element to customize";
}
}  // namespace

void TouchOverlay::DrawEditorBar(ImGuiIO& io) {
  const float w = io.DisplaySize.x;
  const float h = io.DisplaySize.y;
  PushNativeCardStyle(io);
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(5.0f, 2.5f));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4.0f, 3.0f));
  const float bar_w = std::clamp(w * 0.56f, 400.0f, 600.0f);
  const float est_h = 122.0f;
  if (editor_bar_x_ < 0.0f || editor_bar_y_ < 0.0f) {
    // Default bottom-center so Top-Left Minimap, Health, Boss Bar & FPS Meter are 100% uncovered!
    editor_bar_x_ = 0.50f;
    editor_bar_y_ = std::clamp((h - est_h - 14.0f) / std::max(1.0f, h), 0.02f, 0.90f);
  }
  const float win_x = std::clamp(editor_bar_x_ * w - bar_w * 0.5f, 6.0f,
                                 std::max(6.0f, w - bar_w - 6.0f));
  const float win_y = std::clamp(editor_bar_y_ * h, 6.0f, std::max(6.0f, h - 108.0f));
  ImGui::SetNextWindowPos(ImVec2(win_x, win_y), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(bar_w, 0.0f), ImGuiCond_Always);
  if (ImGui::Begin("##touch-editor-bar", nullptr, kPanelWindow | ImGuiWindowFlags_AlwaysAutoResize)) {
    const Layout layout = controls_.GetLayout();
    const Control* sel = layout.Find(selected_);

    // Compact draggable title / grip handle + 1-tap bottom/top snap toggle.
    const float snap_btn_w = 34.0f;
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.20f, 0.27f, 0.85f));
    ImGui::Button("::  LAYOUT EDITOR  (drag to move)", ImVec2(bar_w - snap_btn_w - 22.0f, 19.0f));
    ImGui::PopStyleColor();
    if (ImGui::IsItemActivated()) {
      editor_bar_dragging_ = true;
      editor_bar_drag_ox_ = win_x;
      editor_bar_drag_oy_ = win_y;
    }
    if (editor_bar_dragging_ && ImGui::IsItemActive()) {
      const ImVec2 d = ImGui::GetMouseDragDelta(0, 0.0f);
      editor_bar_x_ = std::clamp((editor_bar_drag_ox_ + d.x + bar_w * 0.5f) / w, 0.10f, 0.90f);
      editor_bar_y_ = std::clamp((editor_bar_drag_oy_ + d.y) / h, 0.01f, 0.88f);
    }
    if (editor_bar_dragging_ && ImGui::IsItemDeactivated()) {
      editor_bar_dragging_ = false;
    }
    ImGui::SameLine(0.0f, 4.0f);
    const bool near_top = editor_bar_y_ < 0.45f;
    if (ImGui::Button(near_top ? "v" : "^", ImVec2(snap_btn_w, 19.0f))) {
      editor_bar_x_ = 0.50f;
      editor_bar_y_ = near_top ? std::clamp((h - est_h - 14.0f) / std::max(1.0f, h), 0.02f, 0.90f)
                               : 0.02f;
    }

    // Row 1: Single compact row of context preview tabs.
    static constexpr GameplayContext kTabs[] = {
        GameplayContext::kDefault, GameplayContext::kAirborne, GameplayContext::kCombat,
        GameplayContext::kWall,    GameplayContext::kQte,      GameplayContext::kStory,
    };
    const float tab_w = (bar_w - 36.0f) / 6.0f;
    for (size_t i = 0; i < 6; ++i) {
      if (i > 0) ImGui::SameLine(0.0f, 3.0f);
      const bool active = (editor_preview_ctx_ == kTabs[i]);
      if (active) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.84f, 0.16f, 0.22f, 0.96f));
      if (ImGui::Button(GameplayContextName(kTabs[i]), ImVec2(tab_w, 21.0f))) {
        editor_preview_ctx_ = kTabs[i];
        controls_.SetPreviewContext(editor_preview_ctx_);
      }
      if (active) ImGui::PopStyleColor();
    }

    // Row 2: Selected control / HUD widget sliders + compact 1-line description.
    const bool sel_is_hud = (selected_ == "hud_minimap" || selected_ == "hud_health" ||
                             selected_ == "hud_boss_bar" || selected_ == "hud_fps");
    ImGui::TextColored(ImVec4(0.86f, 0.90f, 0.96f, 0.92f), "%s",
                       editor_global_mode_ ? "Global — Scale & opacity for all touch buttons"
                                           : ElementDescription(selected_));

    if (editor_global_mode_) {
      float gs = static_cast<float>(Settings().scale.Get());
      float go_pct = std::clamp(static_cast<float>(Settings().opacity.Get()) * 100.0f, 20.0f, 100.0f);
      ImGui::TextUnformatted("Size:");
      ImGui::SameLine();
      ImGui::SetNextItemWidth(bar_w * 0.28f);
      if (ImGui::SliderFloat("##ed_gs", &gs, 0.60f, 1.60f, "%.2fx")) {
        (void)Settings().scale.Set(gs);
      }
      ImGui::SameLine();
      ImGui::TextUnformatted("Opacity:");
      ImGui::SameLine();
      ImGui::SetNextItemWidth(bar_w * 0.28f);
      if (ImGui::SliderFloat("##ed_go", &go_pct, 20.0f, 100.0f, "%.0f%%")) {
        (void)Settings().opacity.Set(std::clamp(go_pct * 0.01f, 0.20f, 1.0f));
      }
    } else if (sel_is_hud) {
      const HudWidgetLayout hw =
          selected_ == "hud_minimap"
              ? layout.hud_minimap
              : (selected_ == "hud_health"
                     ? layout.hud_health
                     : (selected_ == "hud_boss_bar" ? layout.hud_boss_bar : layout.hud_fps));
      float hscale = hw.scale;
      ImGui::TextUnformatted("Size:");
      ImGui::SameLine();
      ImGui::SetNextItemWidth(bar_w * 0.42f);
      if (ImGui::SliderFloat("##ed_hscale", &hscale, 0.60f, 1.50f, "%.2fx")) {
        controls_.ScaleHudWidget(selected_, hscale);
      }
      ImGui::SameLine();
      ImGui::TextDisabled("Pos (%.0f%%, %.0f%%)", hw.x * 100.0f, hw.y * 100.0f);
    } else if (sel) {
      ImGui::TextUnformatted("Size:");
      ImGui::SameLine();
      float size_mul = std::clamp(sel->radius / 0.072f, 0.60f, 1.60f);
      ImGui::SetNextItemWidth(bar_w * 0.25f);
      if (ImGui::SliderFloat("##ed_rad", &size_mul, 0.60f, 1.60f, "%.2fx")) {
        controls_.ScaleControl(sel->id, size_mul * 0.072f);
      }
      ImGui::SameLine();
      ImGui::TextUnformatted("Opacity:");
      ImGui::SameLine();
      float op_pct = std::clamp(sel->opacity * 100.0f, 20.0f, 100.0f);
      ImGui::SetNextItemWidth(bar_w * 0.25f);
      if (ImGui::SliderFloat("##ed_op", &op_pct, 20.0f, 100.0f, "%.0f%%")) {
        controls_.SetControlOpacity(sel->id, std::clamp(op_pct * 0.01f, 0.20f, 1.0f));
      }
      ImGui::SameLine();
      bool vis = sel->visible;
      if (ImGui::SmallButton(vis ? "Shown" : "Hidden")) {
        controls_.PushUndo();
        controls_.SetControlVisible(sel->id, !vis);
      }
    }

    // Row 3: Compact action row (SAVE always fits cleanly inside bar_w).
    if (ImGui::SmallButton(editor_global_mode_ ? "Per-Btn" : "Global")) {
      editor_global_mode_ = !editor_global_mode_;
    }
    ImGui::SameLine();
    bool snap = Settings().snap_grid.Get();
    if (ImGui::SmallButton(snap ? "Grid:ON" : "Grid:OFF")) {
      (void)Settings().snap_grid.Set(!snap);
      controls_.SetSnapGrid(!snap);
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Mirror")) {
      controls_.PushUndo();
      controls_.MirrorActiveLayout();
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Undo")) {
      (void)controls_.Undo();
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Reset") && (sel || sel_is_hud)) {
      controls_.PushUndo();
      if (sel_is_hud) {
        controls_.ResetHudWidget(selected_);
      } else {
        controls_.ResetControl(sel->id);
      }
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Defaults")) {
      controls_.PushUndo();
      controls_.ResetAllControls();
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Cancel")) {
      controls_.SetLayout(editor_backup_);
      controls_.SetPreviewContext(std::nullopt);
      (void)Settings().edit_mode.Set(false);
    }
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.84f, 0.16f, 0.22f, 0.96f));
    if (ImGui::SmallButton("SAVE")) {
      Layout current = controls_.GetLayout();
      current.opacity = std::clamp(static_cast<float>(Settings().opacity.Get()), 0.20f, 1.0f);
      current.scale = static_cast<float>(Settings().scale.Get());
      current.labels = Settings().labels.Get();
      (void)Settings().left_handed.Set(current.left_handed);
      (void)Settings().layout.Set(LayoutToJson(current));
      applied_layout_ = Settings().layout.Get();
      SaveAllSettingsToConfig();
      controls_.SetPreviewContext(std::nullopt);
      (void)Settings().edit_mode.Set(false);
    }
    ImGui::PopStyleColor();
    const ImVec2 wp = ImGui::GetWindowPos();
    const ImVec2 ws = ImGui::GetWindowSize();
    controls_.SetUiBlockerRect(wp.x / w, wp.y / h, (wp.x + ws.x) / w, (wp.y + ws.y) / h);
  }
  ImGui::End();
  ImGui::PopStyleVar(2);
  PopNativeCardStyle();
}

void TouchOverlay::DrawEditor(ImGuiIO& io, const DrawList& list, bool show_demo_backdrop) {
  ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
  ImGui::SetNextWindowSize(io.DisplaySize, ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  if (ImGui::Begin("##touch-editor", nullptr, kTransparentWindow)) {
    ImDrawList& dl = *ImGui::GetBackgroundDrawList();
    const float w = io.DisplaySize.x;
    const float h = io.DisplaySize.y;
    const float md = std::min(w, h);
    if (show_demo_backdrop) {
      // Crisp tactical dark viewport (NO stretched low-res pixelated backdrop!).
      dl.AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(10, 12, 18, 255));
    } else {
      dl.AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(5, 7, 12, 110));
    }
    if (Settings().snap_grid.Get()) {
      const float step_x = w * 0.05f;
      const float step_y = h * 0.05f;
      for (float gx = step_x; gx < w; gx += step_x) {
        dl.AddLine(ImVec2(gx, 0), ImVec2(gx, h), IM_COL32(255, 255, 255, 18));
      }
      for (float gy = step_y; gy < h; gy += step_y) {
        dl.AddLine(ImVec2(0, gy), ImVec2(w, gy), IM_COL32(255, 255, 255, 18));
      }
    }
    // Draggable & resizable in-game HUD widgets (synced live to guest memory in zero-lag O(1)).
    const Layout ed_layout = controls_.GetLayout();
    auto draw_hud_handle = [&](const char* id, const char* badge, const HudWidgetLayout& hw,
                               float hw_w, float hw_h, bool circle) {
      const float cx = hw.x * w;
      const float cy = hw.y * h;
      const float pw = hw_w * hw.scale;
      const float ph = hw_h * hw.scale;
      const bool is_sel = (selected_ == id);
      const ImU32 fill = is_sel ? IM_COL32(255, 57, 74, 48) : IM_COL32(90, 155, 255, 30);
      const ImU32 edge = is_sel ? IM_COL32(255, 57, 74, 240) : IM_COL32(120, 185, 255, 160);
      const float ew = is_sel ? 2.6f : 1.5f;
      if (circle) {
        dl.AddCircleFilled(ImVec2(cx, cy), ph * 0.5f, fill, 40);
        dl.AddCircle(ImVec2(cx, cy), ph * 0.5f, edge, 40, ew);
      } else {
        dl.AddRectFilled(ImVec2(cx - pw * 0.5f, cy - ph * 0.5f),
                         ImVec2(cx + pw * 0.5f, cy + ph * 0.5f), fill, 6.0f);
        dl.AddRect(ImVec2(cx - pw * 0.5f, cy - ph * 0.5f),
                   ImVec2(cx + pw * 0.5f, cy + ph * 0.5f), edge, 6.0f, 0, ew);
      }
      const float bfsz = std::max(11.0f, md * 0.022f);
      MenuText(dl, ImVec2(cx, cy - MenuLineHeight(bfsz) * 0.5f), badge, bfsz,
               is_sel ? IM_COL32(255, 240, 240, 255) : IM_COL32(210, 230, 255, 225),
               wos::ui::TextAlign::kCenter);
      ImGui::SetCursorScreenPos(ImVec2(cx - pw * 0.5f, cy - ph * 0.5f));
      const std::string btn_id = std::string("##") + id;
      ImGui::InvisibleButton(btn_id.c_str(), ImVec2(pw, ph));
      const bool active = ImGui::IsItemActive();
      if (active) {
        selected_ = id;
      }
      if (ImGui::IsItemActivated()) {
        controls_.PushUndo();
        dragging_ = id;
        drag_origin_x_ = cx;
        drag_origin_y_ = cy;
      }
      if (active && dragging_ == id) {
        const ImVec2 delta = ImGui::GetMouseDragDelta(0, 0.0f);
        controls_.MoveHudWidget(id, (drag_origin_x_ + delta.x) / w,
                                (drag_origin_y_ + delta.y) / h);
      }
      if (ImGui::IsItemDeactivated() && dragging_ == id) {
        dragging_.clear();
      }
    };
    draw_hud_handle("hud_minimap", "HUD: Minimap", ed_layout.hud_minimap, 0.23f * md, 0.23f * md,
                    true);
    draw_hud_handle("hud_health", "HUD: Health", ed_layout.hud_health, 0.16f * w, 0.12f * h,
                    false);
    draw_hud_handle("hud_boss_bar", "HUD: Boss Bar", ed_layout.hud_boss_bar, 0.30f * w, 0.08f * h,
                    false);
    draw_hud_handle("hud_fps", "HUD: FPS Meter", ed_layout.hud_fps, 0.135f * w, 0.055f * h,
                    false);
    // Top Tutorial Bar reference zone
    dl.AddRectFilled(ImVec2(0.0f, 0.16f * h), ImVec2(w, 0.24f * h), IM_COL32(255, 255, 255, 10));
    dl.AddRect(ImVec2(0.0f, 0.16f * h), ImVec2(w, 0.24f * h), IM_COL32(120, 180, 255, 65), 0.0f, 0,
               1.0f);
    DrawControls(io, list, true);
    for (const DrawItem& item : list.items) {
      const std::string id = "##touch-" + item.control->id;
      const ImVec2 top_left(item.x - item.radius, item.y - item.radius);
      ImGui::SetCursorScreenPos(top_left);
      ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(1, 1, 1, 0.04f));
      ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1, 1, 1, 0.14f));
      ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(1.0f, 0.22f, 0.29f, 0.28f));
      ImGui::InvisibleButton(id.c_str(), ImVec2(item.radius * 2.0f, item.radius * 2.0f));
      const bool active = ImGui::IsItemActive();
      if (active) {
        selected_ = item.control->id;
      }
      if (ImGui::IsItemActivated()) {
        controls_.PushUndo();
        dragging_ = item.control->id;
        drag_origin_x_ = item.x;
        drag_origin_y_ = item.y;
      }
      if (active && dragging_ == item.control->id) {
        const ImVec2 delta = ImGui::GetMouseDragDelta(0, 0.0f);
        const float x = (drag_origin_x_ + delta.x) / io.DisplaySize.x;
        const float y = (drag_origin_y_ + delta.y) / io.DisplaySize.y;
        controls_.MoveControl(item.control->id, x, y);
      }
      if (ImGui::IsItemDeactivated() && dragging_ == item.control->id) {
        dragging_.clear();
      }
      if (selected_ == item.control->id) {
        dl.AddCircle(ImVec2(item.x, item.y), item.radius + 5.0f, IM_COL32(255, 57, 74, 255), 40,
                     3.0f);
      }
      ImGui::PopStyleColor(3);
    }
  }
  ImGui::End();
  ImGui::PopStyleVar();
}

}  // namespace wos::touch
