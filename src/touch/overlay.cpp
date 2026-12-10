#include "touch/overlay.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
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
#include "touch/atlas.h"
#include "touch/controls.h"
#include "touch/layout.h"
#include "touch/settings.h"
#include "touch/sprites.h"
#include "wos/loose_gamepad.h"
#include "wos/video_settings.h"

namespace wos::touch {

namespace {

constexpr ImU32 kControlColor = IM_COL32(255, 255, 255, 255);
constexpr ImU32 kPressedColor = IM_COL32(225, 45, 57, 255);    // Spider-Man crimson active glow
constexpr ImU32 kSprintColor = IM_COL32(139, 92, 246, 255);    // Symbiote violet outer-rim sprint
constexpr ImU32 kStickColor = IM_COL32(255, 255, 255, 255);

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

}  // namespace

std::unique_ptr<rex::ui::IDialog> TouchOverlay::Create(rex::ui::IUISystem& ui) {
  return std::unique_ptr<rex::ui::IDialog>(new TouchOverlay(ui));
}

bool TouchOverlay::NeedsContinuousPaint() const {
  if (quick_options_open_ || Settings().edit_mode.Get() || wos::hooks::IsMainMenuOptionsOpen() ||
      wos::hooks::IsInOptionsMenu()) {
    return true;
  }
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

  const Layout current_layout = controls_.GetLayout();
  if (std::fabs(settings.opacity.Get() - static_cast<double>(current_layout.opacity)) > 1e-4 ||
      std::fabs(settings.scale.Get() - static_cast<double>(current_layout.scale)) > 1e-4 ||
      settings.labels.Get() != current_layout.labels) {
    Layout layout = current_layout;
    layout.opacity = static_cast<float>(settings.opacity.Get());
    layout.scale = static_cast<float>(settings.scale.Get());
    layout.labels = settings.labels.Get();
    controls_.SetLayout(layout);
  }
}

void TouchOverlay::SyncAspectSettings(bool movie_playing) {
  const rex::ui::WindowSize win = ui_->GetWindowSize();
  const wos::hooks::AspectMode mode = wos::hooks::ParseAspectMode(Video().aspect_mode.Get());
  const bool fmv_fill = Video().fmv_fill.Get();
  const wos::hooks::PresentAspectPlan plan = wos::hooks::ComputePresentAspectPlan(
      mode, movie_playing, fmv_fill, static_cast<int32_t>(win.width_px),
      static_cast<int32_t>(win.height_px));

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
  aspect_initialized_ = true;

  const wos::hooks::GuestSnapshot snap = wos::hooks::CurrentGuestSnapshot();
  if (snap.memory_ready) {
    wos::hooks::SyncGuestAspectRatio(plan.guest_aspect);
  }
}

bool TouchOverlay::Draw(ImGuiIO& io) {
  ApplyTouchSettings();

  wos::hooks::RefreshProcessGameState();
  const wos::hooks::GuestSnapshot snapshot = wos::hooks::CurrentGuestSnapshot();
  const bool in_options = wos::hooks::IsInOptionsMenu();
  if (!in_options) {
    menu_hidden_ = false;
  } else if (menu_hidden_ && ControlState::NowMs() >= menu_hidden_until_ms_) {
    // The guest never acted on our Back pulse. Reopen rather than leave the player with a dead
    // screen and no way back into the menu.
    menu_hidden_ = false;
  }
  if (in_options && !was_in_options_) {
    focus_ = MenuFocus::kSidebar;
    selected_row_ = 0;
    section_changed_ = true;
    exit_confirm_ = 0;
    restart_needed_ = false;
  }
  was_in_options_ = in_options;

  SyncAspectSettings(wos::hooks::IsMoviePlaying(snapshot));

  const bool edit_mode = Settings().edit_mode.Get();
  controls_.SetEditingLayout(edit_mode);

  const wos::hooks::GameUiMode observed_mode = wos::hooks::CurrentGameUiMode();
  const wos::hooks::GameUiMode effective_mode =
      (edit_mode || !Settings().auto_hide.Get()) ? wos::hooks::GameUiMode::kGameplay : observed_mode;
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

  if (Settings().enabled.Get()) {
    if (!size_logged_) {
      size_logged_ = true;
      REXLOG_INFO("touch: controls laid out for a {}x{} window, drawn at {}x{} ({:.2f}x scale)",
                  static_cast<int>(list.width), static_cast<int>(list.height),
                  static_cast<int>(io.DisplaySize.x), static_cast<int>(io.DisplaySize.y), sx);
    }
    if (logical.ui_mode == wos::hooks::GameUiMode::kGameplay) {
      if (!in_options && !quick_options_open_) {
        DrawControls(io, logical);
      }
    } else if (logical.ui_mode != wos::hooks::GameUiMode::kUnknown &&
               !wos::hooks::IsMainMenuOptionsOpen()) {
      DrawContextUi(io, logical);
    }
  }

  if (edit_mode) {
    quick_options_open_ = false;
    controls_.SetOptionsNavActive(false, false);
    DrawEditor(io, logical);
    DrawEditorBar(io);
  } else if ((in_options && !menu_hidden_) || quick_options_open_) {
    // Our menu owns the pad and the whole screen while it is up: no guest nav, no touch drops.
    controls_.SetOptionsNavActive(true, true);
    DrawOptionsHub(io, true);
    DrawFpsHud(io);
    return true;
  } else if (logical.ui_mode == wos::hooks::GameUiMode::kGameplay && Settings().enabled.Get()) {
    controls_.SetOptionsNavActive(false, false);
    // Sleek compact Quick-Options trigger in the top utility row during gameplay.
    const float w = io.DisplaySize.x;
    const float h = io.DisplaySize.y;
    const float sz = std::clamp(h * 0.072f, 28.0f, 44.0f);
    const float gx = w * 0.715f - sz * 0.5f;
    const float gy = h * 0.082f - sz * 0.5f;
    ImGui::SetNextWindowPos(ImVec2(gx, gy), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(sz, sz), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, sz * 0.5f);
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.08f, 0.11f, 0.17f, 0.72f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.22f, 0.30f, 0.44f, 0.90f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.84f, 0.18f, 0.24f, 0.96f));
    if (ImGui::Begin("##wos-quick-opt-btn", nullptr, kTransparentWindow | ImGuiWindowFlags_NoBackground)) {
      if (ImGui::Button("##open_quick_opt", ImVec2(sz, sz))) {
        quick_options_open_ = true;
        focus_ = MenuFocus::kSidebar;
        selected_row_ = 0;
      }
      ImDrawList& dl = *ImGui::GetWindowDrawList();
      const float cx = gx + sz * 0.5f;
      const float cy = gy + sz * 0.5f;
      dl.AddCircle(ImVec2(cx, cy), sz * 0.48f, IM_COL32(228, 238, 255, 165), 0, 1.5f);
      if (atlas_.Ensure()) {
        if (const sprites::Sprite* gear = atlas_.Find("icon_free_settings")) {
          DrawSprite(dl, atlas_, *gear, cx, cy, sz * 0.56f, IM_COL32(255, 255, 255, 235));
        }
      }
      controls_.SetUiBlockerRect(gx / w, gy / h, (gx + sz) / w, (gy + sz) / h);
    }
    ImGui::End();
    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar(2);
    DrawFpsHud(io);
    return true;
  }
  controls_.SetOptionsNavActive(false, false);
  controls_.SetUiBlockerRect(0.0f, 0.0f, 0.0f, 0.0f);
  DrawFpsHud(io);
  return true;
}

void TouchOverlay::DrawFpsHud(const ImGuiIO& io) {
  if (!Video().fps_overlay.Get()) {
    return;
  }
  const rex::gpu::FrameStats stats = QueryActiveFrameStats();
  const double fps = stats.fps > 0.1 ? stats.fps : static_cast<double>(io.Framerate);
  const double ft_ms = stats.frame_time_ms > 0.0 ? stats.frame_time_ms
                                                 : (fps > 0.1 ? 1000.0 / fps : 0.0);

  ImDrawList& dl = *ImGui::GetForegroundDrawList();
  ImFont* font = ImGui::GetFont();
  const float font_sz = std::max(13.0f, ImGui::GetFontSize() * 0.96f);
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.0f FPS | %.1f ms", fps, ft_ms);
  const ImVec2 tsz = font->CalcTextSizeA(font_sz, FLT_MAX, 0.0f, buf);
  const float pad_x = 12.0f;
  const float pad_y = 5.0f;
  const float box_w = tsz.x + pad_x * 2.0f;
  const float box_h = tsz.y + pad_y * 2.0f;
  const float x0 = (io.DisplaySize.x - box_w) * 0.5f;
  const float y0 = std::max(6.0f, io.DisplaySize.y * 0.012f);
  const float x1 = x0 + box_w;
  const float y1 = y0 + box_h;

  const ImU32 accent =
      fps >= 45.0 ? IM_COL32(72, 224, 130, 255)
                  : (fps >= 25.0 ? IM_COL32(250, 195, 65, 255) : IM_COL32(235, 75, 85, 255));
  dl.AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(9, 11, 16, 220), 0.0f);
  dl.AddRect(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(150, 168, 194, 150), 0.0f, 0, 1.0f);
  dl.AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + 3.0f, y1), accent);
  dl.AddText(font, font_sz, ImVec2(x0 + pad_x, y0 + pad_y), accent, buf);
}

void TouchOverlay::DrawControls(ImGuiIO& io, const DrawList& list) {
  ImDrawList& dl = *ImGui::GetForegroundDrawList();
  const float alpha = std::clamp(list.opacity, 0.05f, 1.0f);
  const float rim = std::max(2.0f, 3.0f * io.DisplayFramebufferScale.x);
  const float font_size = ImGui::GetFontSize() * 1.05f;
  const bool sprites = atlas_.Ensure();
  const bool auto_sprint = Settings().auto_sprint.Get();
  for (const DrawItem& item : list.items) {
    const Control& c = *item.control;
    const ImVec2 center(item.x, item.y);
    if (c.kind == ControlKind::kLeftStick && auto_sprint && item.pressed) {
      const float travel = std::hypot(item.knob_dx, item.knob_dy);
      if (item.radius > 1.0f && travel >= item.radius * 0.86f) {
        dl.AddCircle(center, item.radius * 1.06f, WithAlpha(kSprintColor, alpha * 0.92f), 0,
                     rim * 1.3f);
      }
    }
    const ImU32 fill = item.pressed ? kPressedColor : kControlColor;
    if (sprites && DrawSpriteControl(dl, atlas_, item, c, alpha, list.labels, font_size)) {
      continue;
    }
    if (c.IsStick()) {
      dl.AddCircleFilled(center, item.radius, WithAlpha(kControlColor, alpha * 0.18f));
      dl.AddCircle(center, item.radius, WithAlpha(kStickColor, alpha * 0.9f), 0, rim);
      const ImVec2 knob(item.x + item.knob_dx, item.y + item.knob_dy);
      dl.AddCircleFilled(knob, item.radius * 0.42f, WithAlpha(fill, alpha));
      dl.AddCircle(knob, item.radius * 0.42f, WithAlpha(kStickColor, alpha), 0, rim * 0.6f);
      if (list.labels) {
        DrawLabel(dl, c.label.c_str(), knob, font_size, WithAlpha(IM_COL32(0, 0, 0, 255), alpha));
      }
    } else {
      const float flash = item.pressed ? 1.0f : std::clamp(item.press_flash, 0.0f, 1.0f);
      const float r = item.radius * (1.0f + 0.10f * flash);
      dl.AddCircleFilled(center, r,
                         WithAlpha(flash > 0.01f ? kPressedColor : fill,
                                   alpha * (0.45f + 0.45f * flash)));
      dl.AddCircle(center, r, WithAlpha(kControlColor, alpha * (0.8f + 0.2f * flash)), 0, rim);
      if (list.labels) {
        DrawLabel(dl, c.label.c_str(), center, font_size, WithAlpha(IM_COL32(0, 0, 0, 255), alpha));
      }
    }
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
  ImGui::Dummy(ImVec2(0.0f, 3.0f));
  const ImVec2 p0 = ImGui::GetCursorScreenPos();
  const float avail = ImGui::GetContentRegionAvail().x;
  const float row_h = std::max(20.0f, ImGui::GetFontSize() * 1.15f);
  ImDrawList& dl = *ImGui::GetWindowDrawList();
  dl.AddRectFilled(p0, ImVec2(p0.x + 3.0f, p0.y + row_h - 3.0f), IM_COL32(204, 30, 42, 255));
  dl.AddLine(ImVec2(p0.x, p0.y + row_h - 1.0f), ImVec2(p0.x + avail, p0.y + row_h - 1.0f),
             IM_COL32(150, 168, 194, 65), 1.0f);
  ImFont* font = ImGui::GetFont();
  const float fsz = ImGui::GetFontSize() * 0.88f;
  dl.AddText(font, fsz, ImVec2(p0.x + 9.0f, p0.y + 1.0f), IM_COL32(165, 182, 206, 235), title);
  ImGui::Dummy(ImVec2(avail, row_h));
  return true;
}

// Set for one frame when the pad moved the selection, so the row pane follows the cursor without
// hijacking the player's own mouse-wheel scrolling on the other frames.
bool g_pending_row_scroll = false;
// Set when a row was clicked, so the pane takes the focus off the section list on a touch tap.
bool g_row_clicked = false;

int DrawNativeRow(const char* id, const char* label, const char* value_text, int& row_cursor,
                  int& selected_row, int nav_delta_x, bool nav_confirm, bool is_focused,
                  bool scroll_here, bool is_action = false) {
  const int idx = row_cursor++;
  const float avail_w = ImGui::GetContentRegionAvail().x;
  const float row_h = std::max(28.0f, ImGui::GetFontSize() * 1.72f);
  const ImVec2 p0 = ImGui::GetCursorScreenPos();
  const ImVec2 p1(p0.x + avail_w, p0.y + row_h);

  const bool clicked = ImGui::InvisibleButton(id, ImVec2(avail_w, row_h));
  const bool hovered = ImGui::IsItemHovered();
  if (clicked) {
    selected_row = idx;
    g_row_clicked = true;
  }

  const bool selected = is_focused && (selected_row == idx);
  if (selected && (scroll_here || g_pending_row_scroll)) {
    ImGui::SetScrollHereY(0.5f);
  }

  int step = 0;
  if (clicked) {
    if (is_action) {
      step = 1;
    } else {
      const float mx = ImGui::GetIO().MousePos.x;
      const float val_zone_start = p0.x + avail_w * 0.56f;
      const float val_zone_mid = p0.x + avail_w * 0.78f;
      step = (mx >= val_zone_start && mx < val_zone_mid) ? -1 : 1;
    }
  } else if (selected) {
    if (nav_delta_x != 0) {
      step = nav_delta_x;
    } else if (nav_confirm) {
      step = 1;
    }
  }

  ImDrawList& dl = *ImGui::GetWindowDrawList();
  if (selected) {
    dl.AddRectFilled(p0, p1, IM_COL32(246, 248, 252, 255));
    dl.AddRectFilled(p0, ImVec2(p0.x + 4.0f, p1.y), IM_COL32(204, 30, 42, 255));
  } else {
    if (hovered) {
      dl.AddRectFilled(p0, p1, IM_COL32(34, 42, 58, 175));
    }
    dl.AddLine(ImVec2(p0.x, p1.y - 1.0f), ImVec2(p1.x, p1.y - 1.0f),
               IM_COL32(255, 255, 255, 22), 1.0f);
  }

  ImFont* font = ImGui::GetFont();
  const float fsz = ImGui::GetFontSize() * 0.94f;
  const ImU32 fg_label =
      selected ? IM_COL32(8, 10, 14, 255)
               : (is_action ? IM_COL32(236, 110, 118, 255) : IM_COL32(224, 232, 242, 255));
  const ImU32 fg_val = selected ? IM_COL32(8, 10, 14, 255) : IM_COL32(158, 178, 204, 255);

  const ImVec2 lsz = font->CalcTextSizeA(fsz, FLT_MAX, 0.0f, label);
  dl.AddText(font, fsz, ImVec2(p0.x + 12.0f, p0.y + (row_h - lsz.y) * 0.5f), fg_label, label);

  if (value_text != nullptr && *value_text != '\0') {
    char buf[96];
    if (is_action) {
      std::snprintf(buf, sizeof(buf), "%s", value_text);
    } else {
      std::snprintf(buf, sizeof(buf), "<  %s  >", value_text);
    }
    const ImVec2 vsz = font->CalcTextSizeA(fsz, FLT_MAX, 0.0f, buf);
    dl.AddText(font, fsz, ImVec2(p1.x - vsz.x - 12.0f, p0.y + (row_h - vsz.y) * 0.5f), fg_val, buf);
  }
  return step;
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
      ImGui::IsKeyDown(ImGuiKey_GamepadDpadUp)) {
    mask |= 1u << 0;
  }
  if ((btns & kDPadDown) != 0 || lg.thumb_ly < -14000 || ImGui::IsKeyDown(ImGuiKey_DownArrow) ||
      ImGui::IsKeyDown(ImGuiKey_GamepadDpadDown)) {
    mask |= 1u << 1;
  }
  if ((btns & kDPadLeft) != 0 || lg.thumb_lx < -14000 || ImGui::IsKeyDown(ImGuiKey_LeftArrow) ||
      ImGui::IsKeyDown(ImGuiKey_GamepadDpadLeft)) {
    mask |= 1u << 2;
  }
  if ((btns & kDPadRight) != 0 || lg.thumb_lx > 14000 || ImGui::IsKeyDown(ImGuiKey_RightArrow) ||
      ImGui::IsKeyDown(ImGuiKey_GamepadDpadRight)) {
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
    "PLAY",     "GAME",     "SAVES", "ACHIEVEMENTS", "CHEATS",  "DISPLAY",
    "GRAPHICS", "AUDIO",    "CONTROLS", "TWEAKS",    "MODS",    "EXIT",
};

constexpr const char* kMenuSectionIds[] = {
    "##sec_play", "##sec_game", "##sec_saves", "##sec_achievements", "##sec_cheats",
    "##sec_display", "##sec_graphics", "##sec_audio", "##sec_controls",
    "##sec_tweaks", "##sec_mods", "##sec_exit",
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

/** A toggle row backed by a settings-registry key. Returns the step, like DrawNativeRow. */
int DrawToggleSettingRow(const char* id, const char* label, const char* setting, bool fallback,
                         int& row_cursor, int& selected_row, int nav_delta_x, bool nav_confirm,
                         bool is_focused) {
  const bool value = ReadSettingBool(setting, fallback);
  const int step = DrawNativeRow(id, label, value ? "ON" : "OFF", row_cursor, selected_row,
                                 nav_delta_x, nav_confirm, is_focused, false);
  if (step != 0) {
    (void)WriteSettingText(setting, value ? "false" : "true");
  }
  return step;
}

/** A numeric row backed by a settings-registry key, stepped by `step` and clamped to [lo, hi]. */
int DrawNumericSettingRow(const char* id, const char* label, const char* setting,
                          const char* format, double step, double lo, double hi, int& row_cursor,
                          int& selected_row, int nav_delta_x, bool nav_confirm, bool is_focused) {
  const double value = std::clamp(ReadSettingDouble(setting, lo), lo, hi);
  char buf[32];
  std::snprintf(buf, sizeof(buf), format, value);
  const int delta = DrawNativeRow(id, label, buf, row_cursor, selected_row, nav_delta_x, nav_confirm,
                                  is_focused, false);
  if (delta != 0) {
    const double next = std::clamp(value + static_cast<double>(delta) * step, lo, hi);
    char out[32];
    std::snprintf(out, sizeof(out), "%.4f", next);
    (void)WriteSettingText(setting, out);
  }
  return delta;
}

/** A row that cycles the text of a settings-registry key over `values`. */
int DrawChoiceSettingRow(const char* id, const char* label, const char* setting,
                         const char* const* values, const char* const* labels, int count,
                         int& row_cursor, int& selected_row, int nav_delta_x, bool nav_confirm,
                         bool is_focused, int* out_index = nullptr) {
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
  const int delta = DrawNativeRow(id, label, labels[index], row_cursor, selected_row, nav_delta_x,
                                  nav_confirm, is_focused, false);
  if (delta != 0) {
    index = WrapIndex(index, delta, count);
    (void)WriteSettingText(setting, values[index]);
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
      // C++17 has no clock_cast: convert the file clock delta into the system clock's duration
      // before adding it, or the two durations (ns vs us) will not convert on libc++.
      const auto delta = std::chrono::duration_cast<std::chrono::system_clock::duration>(
          written - std::filesystem::file_time_type::clock::now());
      const auto sys = std::chrono::system_clock::now() + delta;
      const std::time_t tt = std::chrono::system_clock::to_time_t(sys);
      std::tm tm_buf{};
#if defined(_WIN32)
      if (const std::tm* local = std::localtime(&tt)) {
        tm_buf = *local;
      }
#else
      localtime_r(&tt, &tm_buf);
#endif
      char buf[32];
      std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tm_buf);
      when = buf;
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

/** Achievement row with the G badge, score and unlock state read from the runtime catalog. */
void DrawAchievementRow(const char* id, const wos::hooks::AchievementEntry& entry, int& row_cursor,
                        int& selected_row, bool is_focused) {
  const int idx = row_cursor++;
  const float avail_w = ImGui::GetContentRegionAvail().x;
  const float row_h = std::max(30.0f, ImGui::GetFontSize() * 1.85f);
  const ImVec2 p0 = ImGui::GetCursorScreenPos();
  const ImVec2 p1(p0.x + avail_w, p0.y + row_h);
  const bool clicked = ImGui::InvisibleButton(id, ImVec2(avail_w, row_h));
  const bool hovered = ImGui::IsItemHovered();
  if (clicked) {
    selected_row = idx;
    g_row_clicked = true;
  }
  const bool selected = is_focused && selected_row == idx;
  if (selected && g_pending_row_scroll) {
    ImGui::SetScrollHereY(0.5f);
  }

  ImDrawList& dl = *ImGui::GetWindowDrawList();
  if (selected) {
    dl.AddRectFilled(p0, p1, IM_COL32(246, 248, 252, 255));
    dl.AddRectFilled(p0, ImVec2(p0.x + 4.0f, p1.y), IM_COL32(204, 30, 42, 255));
  } else {
    if (hovered) {
      dl.AddRectFilled(p0, p1, IM_COL32(34, 42, 58, 175));
    }
    dl.AddLine(ImVec2(p0.x, p1.y - 1.0f), ImVec2(p1.x, p1.y - 1.0f),
               IM_COL32(255, 255, 255, 22), 1.0f);
  }

  const float cy = p0.y + row_h * 0.5f;
  const float badge_r = row_h * 0.30f;
  const ImVec2 badge(p0.x + 10.0f + badge_r, cy);
  const ImU32 badge_fill = entry.unlocked ? IM_COL32(204, 30, 42, 255)
                                          : (selected ? IM_COL32(120, 130, 146, 255)
                                                      : IM_COL32(44, 52, 68, 255));
  dl.AddCircleFilled(badge, badge_r, badge_fill, 20);
  dl.AddCircle(badge, badge_r, selected ? IM_COL32(30, 36, 48, 120)
                                        : IM_COL32(150, 168, 194, 90), 20, 1.2f);
  ImFont* font = ImGui::GetFont();
  const float badge_font = badge_r * 1.28f;
  const ImVec2 gsz = font->CalcTextSizeA(badge_font, FLT_MAX, 0.0f, "G");
  dl.AddText(font, badge_font, ImVec2(badge.x - gsz.x * 0.5f, cy - gsz.y * 0.5f),
             entry.unlocked ? IM_COL32(255, 255, 255, 255) : IM_COL32(214, 224, 238, 235), "G");

  const float fsz = ImGui::GetFontSize() * 0.92f;
  const ImU32 fg_label =
      selected ? IM_COL32(8, 10, 14, 255)
               : (entry.unlocked ? IM_COL32(236, 242, 250, 255) : IM_COL32(150, 164, 184, 235));
  const float label_x = badge.x + badge_r + 10.0f;

  char score[32];
  std::snprintf(score, sizeof(score), "%u G", entry.gamerscore);
  const ImVec2 ssz = font->CalcTextSizeA(fsz, FLT_MAX, 0.0f, score);
  const float score_x = p1.x - ssz.x - 14.0f;

  dl.PushClipRect(ImVec2(label_x, p0.y), ImVec2(score_x - 8.0f, p1.y), true);
  dl.AddText(font, fsz, ImVec2(label_x, cy - fsz * 0.62f), fg_label, entry.label.c_str());
  dl.PopClipRect();

  dl.AddText(font, fsz, ImVec2(score_x, cy - ssz.y * 0.5f),
             selected ? IM_COL32(8, 10, 14, 255)
                      : (entry.unlocked ? IM_COL32(236, 120, 128, 255)
                                        : IM_COL32(126, 140, 158, 220)),
             score);
}

}  // namespace

void TouchOverlay::CloseOptionsMenu() {
  SaveAllSettingsToConfig();
  const bool guest_options_open = wos::hooks::IsInOptionsMenu();
  if (wos::hooks::IsMainMenuOptionsOpen()) {
    wos::hooks::CloseMainMenuOptions();
  } else if (guest_options_open) {
    // The game's own pause Options page is still underneath. Hand Back to it and stay hidden until
    // it closes, so our overlay and the guest page never fight over the same screen. The nav
    // suppression is released first, otherwise the Back pulse would be swallowed before the guest
    // ever sees it.
    controls_.SetOptionsNavActive(false, false);
    controls_.PulseButton(kB, 140);
    menu_hidden_ = true;
    menu_hidden_until_ms_ = ControlState::NowMs() + 1600;
  }
  quick_options_open_ = false;
  focus_ = MenuFocus::kSidebar;
  selected_row_ = 0;
}

void TouchOverlay::DrawSectionBody(MenuSection section, int& row_cursor, int nav_delta_x,
                                   bool nav_confirm, bool is_focused) {
  switch (section) {
    case MenuSection::kPlay:
      DrawPlaySection(row_cursor, nav_delta_x, nav_confirm, is_focused);
      break;
    case MenuSection::kGame:
      DrawGameSection(row_cursor, nav_delta_x, nav_confirm, is_focused);
      break;
    case MenuSection::kSaves:
      DrawSavesSection(row_cursor, nav_delta_x, nav_confirm, is_focused);
      break;
    case MenuSection::kAchievements:
      DrawAchievementsSection(row_cursor, nav_delta_x, nav_confirm, is_focused);
      break;
    case MenuSection::kCheats:
      DrawCheatsSection(row_cursor, nav_delta_x, nav_confirm, is_focused);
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
    case MenuSection::kCheats:
    case MenuSection::kDisplay:
    case MenuSection::kGraphics:
    case MenuSection::kAudio:
    case MenuSection::kControls:
    case MenuSection::kTweaks:
      DrawNativeSection("CONFIG");
      if (DrawNativeRow("##wos_save_config", "SAVE SETTINGS TO CONFIG", "SAVE", row_cursor,
                        selected_row_, nav_delta_x, nav_confirm, is_focused, false, true) != 0) {
        SaveAllSettingsToConfig();
      }
      break;
    default:
      break;
  }
}

void TouchOverlay::DrawPlaySection(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                   bool is_focused) {
  const wos::hooks::GuestSnapshot snap = wos::hooks::CurrentGuestSnapshot();
  DrawNativeSection("SESSION");
  if (DrawNativeRow("##p_resume", "CLOSE OPTIONS MENU", "CLOSE", row_cursor, selected_row_,
                    nav_delta_x, nav_confirm, is_focused, false, true) != 0) {
    close_requested_ = true;
  }
  if (DrawNativeRow("##p_resume_save", "SAVE SETTINGS AND CLOSE", "SAVE & CLOSE", row_cursor,
                    selected_row_, nav_delta_x, nav_confirm, is_focused, false, true) != 0) {
    SaveAllSettingsToConfig();
    close_requested_ = true;
  }

  DrawNativeSection("LIVE STATE");
  ImGui::TextDisabled("MODE: %s", wos::hooks::GameUiModeName(wos::hooks::CurrentGameUiMode()));
  if (snap.memory_ready) {
    ImGui::TextDisabled("MISSION %u   LOAD %u   SUB %u", snap.game_mission_state,
                        snap.game_load_state, snap.game_sub_state);
    ImGui::TextDisabled("FRONT END %u   WORLD READY %s", snap.frontend_state,
                        snap.world_ready_byte != 0 ? "YES" : "NO");
  } else {
    ImGui::TextDisabled("GUEST MEMORY: NOT MAPPED YET");
  }
}

void TouchOverlay::DrawGameSection(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                   bool is_focused) {
  DrawNativeSection("GAMEPLAY");
  if (const auto vibration = wos::hooks::ReadGuestVibration()) {
    if (DrawNativeRow("##g_vib", "CONTROLLER VIBRATION", *vibration ? "ON" : "OFF", row_cursor,
                      selected_row_, nav_delta_x, nav_confirm, is_focused, false) != 0) {
      (void)wos::hooks::WriteGuestVibration(!*vibration);
    }
  } else {
    ImGui::TextDisabled("CONTROLLER VIBRATION: WAITING FOR THE INPUT MANAGER");
  }

  if (const auto gamma = wos::hooks::ReadGuestGamma()) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%.2f", *gamma);
    if (const int step = DrawNativeRow("##g_gamma", "IN-GAME BRIGHTNESS", buf, row_cursor,
                                       selected_row_, nav_delta_x, nav_confirm, is_focused, false)) {
      const float next = std::clamp(*gamma + static_cast<float>(step) * 0.05f, 0.0f, 1.0f);
      (void)wos::hooks::WriteGuestGamma(next);
    }
  } else {
    ImGui::TextDisabled("IN-GAME BRIGHTNESS: WAITING FOR PROFILE DATA");
  }

  DrawNativeSection("PROFILE");
  const wos::hooks::GuestSnapshot snap = wos::hooks::CurrentGuestSnapshot();
  ImGui::TextDisabled("OPTIONS STRUCT: %s", snap.memory_ready ? "READABLE" : "NOT MAPPED");
  ImGui::TextDisabled("VIBRATION BYTE: %s",
                      wos::hooks::ReadGuestVibration() ? "READABLE" : "NOT READABLE");
}

void TouchOverlay::DrawSavesSection(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                    bool is_focused) {
  const std::vector<SaveEntry>& saves = CachedSaveFiles(false);
  DrawNativeSection("AUTOSAVE DATA");
  if (saves.empty()) {
    ImGui::TextDisabled("NO SAVE FILES FOUND UNDER THE PLAYER DATA ROOT.");
  } else {
    (void)DrawNativeRow("##s_auto", "AUTOSAVE DATA", saves.front().detail.c_str(), row_cursor,
                        selected_row_, nav_delta_x, nav_confirm, is_focused, false, true);
  }

  if (saves.size() > 1) {
    DrawNativeSection("SAVE FILES");
    int shown = 0;
    for (size_t i = 1; i < saves.size() && shown < 12; ++i, ++shown) {
      const std::string id = "##s_file" + std::to_string(i);
      (void)DrawNativeRow(id.c_str(), saves[i].name.c_str(), saves[i].detail.c_str(), row_cursor,
                          selected_row_, nav_delta_x, nav_confirm, is_focused, false, true);
    }
  }

  DrawNativeSection("STORAGE");
  const std::filesystem::path root = REX_PATHS().user_root.Get();
  ImGui::TextDisabled("PLAYER DATA ROOT:");
  ImGui::TextWrapped("%s", root.empty() ? "(not configured)" : root.string().c_str());
  if (DrawNativeRow("##s_refresh", "RESCAN SAVE DEVICE", "RESCAN", row_cursor, selected_row_,
                    nav_delta_x, nav_confirm, is_focused, false, true) != 0) {
    (void)CachedSaveFiles(true);
  }
  ImGui::TextDisabled("Save files are written and validated by the game itself.");
}

void TouchOverlay::DrawAchievementsSection(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                           bool is_focused) {
  const std::vector<wos::hooks::AchievementEntry>& list = wos::hooks::ListAchievements();
  DrawNativeSection("ACHIEVEMENTS");
  if (list.empty()) {
    ImGui::TextDisabled("THE TITLE REPORTS NO ACHIEVEMENT CATALOG YET.");
    ImGui::TextDisabled("It is read from the executable's XDBF after the title loads.");
    if (DrawNativeRow("##a_refresh", "RELOAD ACHIEVEMENT CATALOG", "RELOAD", row_cursor,
                      selected_row_, nav_delta_x, nav_confirm, is_focused, false, true) != 0) {
      wos::hooks::InvalidateAchievements();
    }
    return;
  }

  uint32_t unlocked_score = 0;
  uint32_t total_score = 0;
  int unlocked_count = 0;
  for (const wos::hooks::AchievementEntry& entry : list) {
    total_score += entry.gamerscore;
    if (entry.unlocked) {
      unlocked_score += entry.gamerscore;
      ++unlocked_count;
    }
  }
  ImGui::TextDisabled("%u / %u G   %d / %zu UNLOCKED", unlocked_score, total_score, unlocked_count,
                      list.size());
  for (size_t i = 0; i < list.size(); ++i) {
    const std::string id = "##a_row" + std::to_string(i);
    DrawAchievementRow(id.c_str(), list[i], row_cursor, selected_row_, is_focused);
  }
  if (DrawNativeRow("##a_refresh", "RELOAD ACHIEVEMENT CATALOG", "RELOAD", row_cursor,
                    selected_row_, nav_delta_x, nav_confirm, is_focused, false, true) != 0) {
    wos::hooks::InvalidateAchievements();
  }
}

void TouchOverlay::DrawCheatsSection(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                     bool is_focused) {
  TouchSettings& settings = Settings();
  DrawNativeSection("ASSISTS");
  if (const auto easy = wos::hooks::ReadGuestEasySwinging()) {
    if (DrawNativeRow("##c_swing", "EASY WEB SWINGING", *easy ? "ON" : "OFF", row_cursor,
                      selected_row_, nav_delta_x, nav_confirm, is_focused, false) != 0) {
      (void)wos::hooks::WriteGuestEasySwinging(!*easy);
    }
  } else {
    ImGui::TextDisabled("EASY WEB SWINGING: AVAILABLE ONCE PROFILE DATA LOADS.");
  }

  bool auto_sprint = settings.auto_sprint.Get();
  if (DrawNativeRow("##c_sprint", "AUTO-SPRINT ON STICK RIM", auto_sprint ? "ON" : "OFF", row_cursor,
                    selected_row_, nav_delta_x, nav_confirm, is_focused, false) != 0) {
    (void)settings.auto_sprint.Set(!auto_sprint);
  }

  DrawNativeSection("NOTES");
  ImGui::TextWrapped(
      "The game's own cheat codes are typed through its in-game pause menu. This build does not "
      "inject codes into the title.");
}

void TouchOverlay::DrawDisplaySection(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                      bool is_focused) {
  const rex::ui::WindowSize win = ui_->GetWindowSize();
  ImGui::TextDisabled("PANEL %ux%u", win.width_px, win.height_px);

  DrawNativeSection("SCREEN");
  static constexpr const char* kAspectValues[] = {"ultrawide", "16:9", "stretch"};
  static constexpr const char* kAspectLabels[] = {"ULTRAWIDE HOR+", "16:9 CLASSIC", "STRETCH FILL"};
  if (DrawChoiceSettingRow("##d_aspect", "ASPECT RATIO MODE", "wos.aspect_mode", kAspectValues,
                           kAspectLabels, 3, row_cursor, selected_row_, nav_delta_x, nav_confirm,
                           is_focused) != 0) {
    SyncAspectSettings(wos::hooks::IsMoviePlaying(wos::hooks::CurrentGuestSnapshot()));
  }

  bool fmv_fill = Video().fmv_fill.Get();
  if (DrawNativeRow("##d_fmv", "EXPAND 16:9 CUTSCENES", fmv_fill ? "ON" : "OFF", row_cursor,
                    selected_row_, nav_delta_x, nav_confirm, is_focused, false) != 0) {
    (void)Video().fmv_fill.Set(!fmv_fill);
  }

  bool fps_overlay = Video().fps_overlay.Get();
  if (DrawNativeRow("##d_fps", "ON-SCREEN FPS COUNTER", fps_overlay ? "ON" : "OFF", row_cursor,
                    selected_row_, nav_delta_x, nav_confirm, is_focused, false) != 0) {
    (void)Video().fps_overlay.Set(!fps_overlay);
  }

  DrawNativeSection("RENDERING");
  static constexpr const char* kScaleValues[] = {"1", "2", "3"};
  static constexpr const char* kScaleLabels[] = {"1X (720P)", "2X (1440P)", "3X (2160P)"};
  {
    const std::string current = ReadSettingText("gpu.resolution_scale_x", "1");
    int idx = 0;
    for (int i = 0; i < 3; ++i) {
      if (current == kScaleValues[i]) {
        idx = i;
        break;
      }
    }
    const int step = DrawNativeRow("##d_res", "INTERNAL RESOLUTION", kScaleLabels[idx], row_cursor,
                                   selected_row_, nav_delta_x, nav_confirm, is_focused, false);
    if (step != 0) {
      idx = WrapIndex(idx, step, 3);
      (void)WriteSettingText("gpu.resolution_scale_x", kScaleValues[idx]);
      (void)WriteSettingText("gpu.resolution_scale_y", kScaleValues[idx]);
      restart_needed_ = true;
    }
  }

  DrawNumericSettingRow("##d_refresh", "TITLE REFRESH RATE", "ui.video_mode_refresh_rate",
                        "%.0f HZ", 10.0, 24.0, 240.0, row_cursor, selected_row_, nav_delta_x,
                        nav_confirm, is_focused);

  if (restart_needed_) {
    ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.28f, 1.0f),
                       "* SAVE CONFIG AND RELAUNCH TO APPLY THE RESOLUTION CHANGE.");
  }
}

void TouchOverlay::DrawGraphicsSection(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                       bool is_focused) {
  const rex::gpu::FrameStats stats = QueryActiveFrameStats();
  const double fps = stats.fps > 0.1 ? stats.fps : static_cast<double>(ImGui::GetIO().Framerate);
  const double ft_ms = stats.frame_time_ms > 0.0 ? stats.frame_time_ms
                                                 : (fps > 0.1 ? 1000.0 / fps : 0.0);
  ImGui::TextDisabled("%.1f FPS   %.1f MS", fps, ft_ms);

  DrawNativeSection("PERFORMANCE PRESET");
  static constexpr const char* kPresetValues[] = {"performance", "balanced", "quality"};
  static constexpr const char* kPresetLabels[] = {"FAST (MOBILE)", "BALANCED", "HIGH QUALITY"};
  if (DrawChoiceSettingRow("##v_preset", "PERFORMANCE PRESET", "wos.perf_preset", kPresetValues,
                           kPresetLabels, 3, row_cursor, selected_row_, nav_delta_x, nav_confirm,
                           is_focused) != 0) {
    const std::string preset = Video().perf_preset.Get();
    if (preset == "performance") {
      (void)WriteSettingText("gpu.resolution_scale_x", "1");
      (void)WriteSettingText("gpu.resolution_scale_y", "1");
      (void)WriteSettingText("gpu.xenos.native_2x_msaa", "false");
      (void)WriteSettingText("gpu.xenos.gamma_render_target_as_unorm16", "false");
      (void)WriteSettingText("gpu.anisotropic_override", "0");
      (void)WriteSettingText("gpu.vulkan.allow_present_mode_mailbox", "true");
      (void)WriteSettingText("gpu.vsync", "false");
      (void)WriteSettingText("gpu.xenos.vblank_rate", "60.0");
      (void)WriteSettingText("gpu.xenos.occlusion_query_enable", "false");
      (void)WriteSettingText("gpu.xenos.async_shader_compilation", "true");
    } else if (preset == "balanced") {
      (void)WriteSettingText("gpu.resolution_scale_x", "1");
      (void)WriteSettingText("gpu.resolution_scale_y", "1");
      (void)WriteSettingText("gpu.xenos.native_2x_msaa", "false");
      (void)WriteSettingText("gpu.xenos.gamma_render_target_as_unorm16", "false");
      (void)WriteSettingText("gpu.anisotropic_override", "2");
      (void)WriteSettingText("gpu.vulkan.allow_present_mode_mailbox", "true");
      (void)WriteSettingText("gpu.vsync", "false");
      (void)WriteSettingText("gpu.xenos.vblank_rate", "60.0");
      (void)WriteSettingText("gpu.xenos.occlusion_query_enable", "false");
      (void)WriteSettingText("gpu.xenos.async_shader_compilation", "true");
    } else {
      (void)WriteSettingText("gpu.resolution_scale_x", "2");
      (void)WriteSettingText("gpu.resolution_scale_y", "2");
      (void)WriteSettingText("gpu.xenos.native_2x_msaa", "true");
      (void)WriteSettingText("gpu.xenos.gamma_render_target_as_unorm16", "true");
      (void)WriteSettingText("gpu.anisotropic_override", "3");
      (void)WriteSettingText("gpu.vulkan.allow_present_mode_mailbox", "true");
      (void)WriteSettingText("gpu.vsync", "true");
      (void)WriteSettingText("gpu.xenos.vblank_rate", "60.0");
      (void)WriteSettingText("gpu.xenos.occlusion_query_enable", "true");
      (void)WriteSettingText("gpu.xenos.async_shader_compilation", "true");
    }
    restart_needed_ = true;
  }

  DrawNativeSection("ANTI-ALIASING & FILTERING");
  DrawToggleSettingRow("##v_msaa", "NATIVE 2X MSAA", "gpu.xenos.native_2x_msaa", true, row_cursor,
                       selected_row_, nav_delta_x, nav_confirm, is_focused);

  static constexpr const char* kFxaaValues[] = {"none", "fxaa", "fxaa_extreme"};
  static constexpr const char* kFxaaLabels[] = {"OFF", "FXAA", "FXAA+"};
  if (DrawChoiceSettingRow("##v_fxaa", "POST-PROCESS AA", "gpu.xenos.swap_post_effect", kFxaaValues,
                           kFxaaLabels, 3, row_cursor, selected_row_, nav_delta_x, nav_confirm,
                           is_focused) != 0) {
    restart_needed_ = true;
  }

  static constexpr const char* kAnisoValues[] = {"-1", "0", "2", "3", "4", "5"};
  static constexpr const char* kAnisoLabels[] = {"AUTO", "OFF", "2X", "4X", "8X", "16X"};
  (void)DrawChoiceSettingRow("##v_aniso", "ANISOTROPIC FILTERING", "gpu.anisotropic_override",
                             kAnisoValues, kAnisoLabels, 6, row_cursor, selected_row_, nav_delta_x,
                             nav_confirm, is_focused);

  DrawToggleSettingRow("##v_unorm16", "16-BIT GAMMA TARGET",
                       "gpu.xenos.gamma_render_target_as_unorm16", true, row_cursor, selected_row_,
                       nav_delta_x, nav_confirm, is_focused);

  DrawNativeSection("FRAME PACING");
  DrawToggleSettingRow("##v_vsync", "VSYNC", "gpu.vsync", false, row_cursor, selected_row_,
                       nav_delta_x, nav_confirm, is_focused);
  if (DrawToggleSettingRow("##v_mailbox", "MAILBOX PRESENT", "gpu.vulkan.allow_present_mode_mailbox",
                           false, row_cursor, selected_row_, nav_delta_x, nav_confirm,
                           is_focused) != 0) {
    restart_needed_ = true;
  }
  static constexpr const char* kFpsLimitValues[] = {"0", "30", "45", "60", "90", "120"};
  static constexpr const char* kFpsLimitLabels[] = {"MAX", "30 FPS", "45 FPS",
                                                    "60 FPS", "90 FPS", "120 FPS"};
  (void)DrawChoiceSettingRow("##v_limit", "FPS LIMIT", "gpu.frame_limit", kFpsLimitValues,
                             kFpsLimitLabels, 6, row_cursor, selected_row_, nav_delta_x,
                             nav_confirm, is_focused);

  DrawNativeSection("XENOS PIPELINE");
  DrawToggleSettingRow("##v_async", "ASYNC SHADER COMPILE",
                       "gpu.xenos.async_shader_compilation", true, row_cursor, selected_row_,
                       nav_delta_x, nav_confirm, is_focused);
  DrawToggleSettingRow("##v_occl", "OCCLUSION QUERIES", "gpu.xenos.occlusion_query_enable", true,
                       row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused);
  DrawToggleSettingRow("##v_page", "REFRESH GPU PAGES", "gpu.xenos.clear_memory_page_state", true,
                       row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused);
  DrawToggleSettingRow("##v_dither", "SWAPCHAIN DITHERING", "gpu.xenos.present_dither", false,
                       row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused);

  if (restart_needed_) {
    ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.28f, 1.0f),
                       "* SAVE CONFIG AND RELAUNCH TO APPLY THE MARKED CHANGES.");
  }
}

void TouchOverlay::DrawAudioSection(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                    bool is_focused) {
  DrawNativeSection("OUTPUT");
  if (DrawToggleSettingRow("##au_mute", "MUTE ALL AUDIO", "apu.mute", false, row_cursor,
                           selected_row_, nav_delta_x, nav_confirm, is_focused) != 0) {
    SaveAllSettingsToConfig();
  }
  (void)DrawNumericSettingRow("##au_gain", "MASTER GAIN", "apu.gain", "%.2fX", 0.05, 0.0, 4.0,
                              row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused);
  DrawToggleSettingRow("##au_unfocused", "MUTE WHEN UNFOCUSED", "apu.mute_unfocused", false,
                       row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused);
  (void)DrawNumericSettingRow("##au_peak", "PEAK SILENCE THRESHOLD", "apu.peak_limit", "%.2f", 0.25,
                              0.0, 8.0, row_cursor, selected_row_, nav_delta_x, nav_confirm,
                              is_focused);

  DrawNativeSection("SURROUND MIX");
  (void)DrawNumericSettingRow("##au_center", "CENTER CHANNEL", "apu.center", "%.2f", 0.05, 0.0, 2.0,
                              row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused);
  (void)DrawNumericSettingRow("##au_surround", "SURROUND CHANNELS", "apu.surround", "%.2f", 0.05,
                              0.0, 2.0, row_cursor, selected_row_, nav_delta_x, nav_confirm,
                              is_focused);
  (void)DrawNumericSettingRow("##au_lfe", "LFE CHANNEL", "apu.lfe", "%.2f", 0.05, 0.0, 2.0,
                              row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused);
  if (DrawToggleSettingRow("##au_stereo", "FORCE STEREO OUTPUT *", "apu.force_stereo", false,
                           row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused) != 0) {
    restart_needed_ = true;
  }
  ImGui::TextDisabled("* Takes effect after a relaunch.");
}

void TouchOverlay::DrawControlsSection(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                       bool is_focused) {
  TouchSettings& settings = Settings();
  DrawNativeSection("TOUCH OVERLAY");
  bool enabled = settings.enabled.Get();
  if (DrawNativeRow("##t_en", "ON-SCREEN TOUCH CONTROLS", enabled ? "ON" : "OFF", row_cursor,
                    selected_row_, nav_delta_x, nav_confirm, is_focused, false) != 0) {
    (void)settings.enabled.Set(!enabled);
  }
  bool auto_hide = settings.auto_hide.Get();
  if (DrawNativeRow("##t_hide", "AUTO-HIDE IN MENUS & CUTSCENES", auto_hide ? "ON" : "OFF",
                    row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused, false) != 0) {
    (void)settings.auto_hide.Set(!auto_hide);
  }
  bool labels = settings.labels.Get();
  if (DrawNativeRow("##t_labels", "SPIDER-MAN ACTION ICONS", labels ? "ON" : "OFF", row_cursor,
                    selected_row_, nav_delta_x, nav_confirm, is_focused, false) != 0) {
    (void)settings.labels.Set(!labels);
  }
  {
    const float opacity = static_cast<float>(settings.opacity.Get());
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%.0f%%", opacity * 100.0f);
    if (const int step = DrawNativeRow("##t_op", "BUTTON OPACITY", buf, row_cursor, selected_row_,
                                       nav_delta_x, nav_confirm, is_focused, false)) {
      (void)settings.opacity.Set(std::clamp(opacity + static_cast<float>(step) * 0.05f, 0.15f, 1.0f));
    }
  }
  {
    const float scale = static_cast<float>(settings.scale.Get());
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%.2fX", scale);
    if (const int step = DrawNativeRow("##t_sc", "GLOBAL CONTROL SIZE", buf, row_cursor,
                                       selected_row_, nav_delta_x, nav_confirm, is_focused, false)) {
      (void)settings.scale.Set(std::clamp(scale + static_cast<float>(step) * 0.05f, 0.55f, 2.0f));
    }
  }
  {
    const float dz = static_cast<float>(settings.deadzone.Get());
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%.2f", dz);
    if (const int step = DrawNativeRow("##t_dz", "LEFT STICK DEADZONE", buf, row_cursor,
                                       selected_row_, nav_delta_x, nav_confirm, is_focused, false)) {
      (void)settings.deadzone.Set(std::clamp(dz + static_cast<float>(step) * 0.02f, 0.05f, 0.40f));
    }
  }
  {
    const float sens = static_cast<float>(settings.camera_sensitivity.Get());
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%.2fX", sens);
    if (const int step = DrawNativeRow("##t_cam", "TOUCH CAMERA SENSITIVITY", buf, row_cursor,
                                       selected_row_, nav_delta_x, nav_confirm, is_focused, false)) {
      (void)settings.camera_sensitivity.Set(
          std::clamp(sens + static_cast<float>(step) * 0.10f, 0.40f, 2.50f));
    }
  }

  DrawNativeSection("CONTROLLER");
  (void)DrawNumericSettingRow("##t_hid_l", "GUEST LEFT STICK DEADZONE",
                              "hid.left_stick_deadzone", "%.2f", 0.02, 0.0, 0.99, row_cursor,
                              selected_row_, nav_delta_x, nav_confirm, is_focused);
  (void)DrawNumericSettingRow("##t_hid_r", "GUEST RIGHT STICK DEADZONE",
                              "hid.right_stick_deadzone", "%.2f", 0.02, 0.0, 0.99, row_cursor,
                              selected_row_, nav_delta_x, nav_confirm, is_focused);

  DrawNativeSection("BUTTON LAYOUT");
  const Layout layout = controls_.GetLayout();
  if (selected_.empty() || layout.Find(selected_) == nullptr) {
    selected_ = layout.controls.empty() ? std::string{} : layout.controls.front().id;
  }
  if (!layout.controls.empty()) {
    int sel_idx = 0;
    for (size_t i = 0; i < layout.controls.size(); ++i) {
      if (layout.controls[i].id == selected_) {
        sel_idx = static_cast<int>(i);
        break;
      }
    }
    const Control& sel = layout.controls[static_cast<size_t>(sel_idx)];
    const char* sel_name = sel.label.empty() ? sel.id.c_str() : sel.label.c_str();
    if (const int step = DrawNativeRow("##t_sel", "SELECTED BUTTON", sel_name, row_cursor,
                                       selected_row_, nav_delta_x, nav_confirm, is_focused, false)) {
      sel_idx = WrapIndex(sel_idx, step, static_cast<int>(layout.controls.size()));
      selected_ = layout.controls[static_cast<size_t>(sel_idx)].id;
    }
    if (const Control* c = layout.Find(selected_)) {
      char rbuf[24];
      std::snprintf(rbuf, sizeof(rbuf), "%.3f", c->radius);
      if (const int step = DrawNativeRow("##t_rad", "SELECTED BUTTON SIZE", rbuf, row_cursor,
                                         selected_row_, nav_delta_x, nav_confirm, is_focused,
                                         false)) {
        controls_.ScaleControl(selected_,
                               std::clamp(c->radius + static_cast<float>(step) * 0.005f, 0.02f,
                                          0.30f));
      }
      if (DrawNativeRow("##t_vis", "SHOW SELECTED BUTTON", c->visible ? "ON" : "OFF", row_cursor,
                        selected_row_, nav_delta_x, nav_confirm, is_focused, false) != 0) {
        Layout edited = controls_.GetLayout();
        if (Control* target = edited.Find(selected_)) {
          target->visible = !c->visible;
        }
        controls_.SetLayout(edited);
      }
    }
  }

  if (DrawNativeRow("##t_edit", "REPOSITION CONTROLS ON SCREEN", "OPEN", row_cursor, selected_row_,
                    nav_delta_x, nav_confirm, is_focused, false, true) != 0) {
    (void)settings.enabled.Set(true);
    (void)settings.edit_mode.Set(true);
  }
  if (DrawNativeRow("##t_reset", "RESET DEFAULT TOUCH LAYOUT", "RESET", row_cursor, selected_row_,
                    nav_delta_x, nav_confirm, is_focused, false, true) != 0) {
    (void)settings.layout.Set(std::string{});
    applied_layout_.clear();
    layout_initialized_ = true;
    Layout reset = DefaultLayout();
    reset.opacity = static_cast<float>(settings.opacity.Get());
    reset.scale = static_cast<float>(settings.scale.Get());
    reset.labels = settings.labels.Get();
    controls_.SetLayout(reset);
  }
}

void TouchOverlay::DrawTweaksSection(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                     bool is_focused) {
  DrawNativeSection("GUEST DIAGNOSTICS");
  const wos::hooks::GuestSnapshot snap = wos::hooks::CurrentGuestSnapshot();
  if (snap.memory_ready) {
    ImGui::TextDisabled("FRONT END STATE %u   ACTIVE %s   DIALOG %s", snap.frontend_state,
                        snap.frontend_active != 0 ? "YES" : "NO",
                        snap.dialog_visible ? "YES" : "NO");
    ImGui::TextDisabled("GAME LOAD %u   MISSION %u   SUB %u   WORLD READY %s",
                        snap.game_load_state, snap.game_mission_state, snap.game_sub_state,
                        snap.world_ready_byte != 0 ? "YES" : "NO");
    ImGui::TextDisabled("CURTAIN FLAG A %u   FLAG B %u   LOAD MASK 0x%X",
                        static_cast<unsigned>(snap.fe_load_flag_a),
                        static_cast<unsigned>(snap.fe_load_flag_b), snap.fe_load_mask);
    ImGui::TextDisabled("BUSY WORLD NODES %u   MOVIE %s", snap.world_busy_nodes,
                        wos::hooks::IsMoviePlaying(snap) ? "PLAYING" : "IDLE");
  } else {
    ImGui::TextDisabled("GUEST MEMORY: NOT MAPPED YET");
  }

  DrawNativeSection("TIMING");
  (void)DrawNumericSettingRow("##tw_vblank", "XENOS VBLANK RATE", "gpu.xenos.vblank_rate",
                              "%.0f HZ", 30.0, 0.0, 240.0, row_cursor, selected_row_, nav_delta_x,
                              nav_confirm, is_focused);

  DrawNativeSection("CACHE");
  const std::filesystem::path cache = REX_PATHS().cache_root.Get();
  ImGui::TextDisabled("SHADER CACHE ROOT:");
  ImGui::TextWrapped("%s", cache.empty() ? "(disabled: pipelines recompile every launch)"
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
    ImGui::TextDisabled("NO MODS FOUND.");
    ImGui::TextWrapped(
        "Drop mod folders into the mods directory next to the configuration file; they are listed "
        "here after a rescan.");
  } else {
    for (size_t i = 0; i < found.size() && i < 16; ++i) {
      const std::string id = "##m_row" + std::to_string(i);
      (void)DrawNativeRow(id.c_str(), found[i].c_str(), "PRESENT", row_cursor, selected_row_,
                          nav_delta_x, nav_confirm, is_focused, false, true);
    }
  }
  ImGui::TextDisabled("MODS DIRECTORY:");
  ImGui::TextWrapped("%s", mods_root.string().c_str());
  if (DrawNativeRow("##m_rescan", "RESCAN MODS DIRECTORY", "RESCAN", row_cursor, selected_row_,
                    nav_delta_x, nav_confirm, is_focused, false, true) != 0) {
  }
}

void TouchOverlay::DrawExitSection(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                   bool is_focused) {
  const int64_t now = ControlState::NowMs();
  const bool restart_armed = exit_confirm_ == 1 && now < exit_confirm_deadline_ms_;
  const bool quit_armed = exit_confirm_ == 2 && now < exit_confirm_deadline_ms_;

  DrawNativeSection("SESSION");
  if (DrawNativeRow("##x_resume", "CLOSE OPTIONS MENU", "CLOSE", row_cursor, selected_row_,
                    nav_delta_x, nav_confirm, is_focused, false, true) != 0) {
    close_requested_ = true;
  }

  DrawNativeSection("APPLICATION");
  if (DrawNativeRow("##x_restart", "RESTART APPLICATION",
                    restart_armed ? "PRESS AGAIN" : "RESTART", row_cursor, selected_row_,
                    nav_delta_x, nav_confirm, is_focused, false, true) != 0) {
    if (restart_armed) {
      SaveAllSettingsToConfig();
      rex::app::RequestRestart();
    } else {
      exit_confirm_ = 1;
      exit_confirm_deadline_ms_ = now + 4000;
    }
  }
  if (DrawNativeRow("##x_quit", "QUIT TO ANDROID", quit_armed ? "PRESS AGAIN" : "QUIT",
                    row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused, false,
                    true) != 0) {
    if (quit_armed) {
      SaveAllSettingsToConfig();
      rex::app::RequestShutdown(0);
    } else {
      exit_confirm_ = 2;
      exit_confirm_deadline_ms_ = now + 4000;
    }
  }
  ImGui::TextDisabled("Restart and quit ask for a second press within four seconds.");
}

void TouchOverlay::DrawOptionsHub(ImGuiIO& io, bool in_options_menu) {
  if (!in_options_menu) {
    controls_.SetUiBlockerRect(0.0f, 0.0f, 0.0f, 0.0f);
    return;
  }

  const float w = io.DisplaySize.x;
  const float h = io.DisplaySize.y;
  const int section_count = static_cast<int>(MenuSection::kCount);

  const NavInput nav = PollOptionsNav(io);
  const int prev_row = selected_row_;
  const MenuSection prev_section = active_section_;

  if (nav.tab_delta != 0) {
    active_section_ = static_cast<MenuSection>(
        WrapIndex(static_cast<int>(active_section_), nav.tab_delta, section_count));
    selected_row_ = 0;
    section_changed_ = true;
    focus_ = MenuFocus::kPane;
  }
  if (focus_ == MenuFocus::kSidebar && nav.delta_y != 0) {
    active_section_ = static_cast<MenuSection>(
        WrapIndex(static_cast<int>(active_section_), nav.delta_y, section_count));
    selected_row_ = 0;
    section_changed_ = true;
  }
  if (focus_ == MenuFocus::kSidebar && nav.confirm) {
    focus_ = MenuFocus::kPane;
    selected_row_ = 0;
  }
  if (nav.back) {
    if (focus_ == MenuFocus::kPane) {
      focus_ = MenuFocus::kSidebar;
    } else {
      CloseOptionsMenu();
      return;
    }
  }
  if (focus_ == MenuFocus::kPane && nav.delta_y != 0 && row_count_ > 0) {
    selected_row_ = WrapIndex(selected_row_, nav.delta_y, row_count_);
  }
  if (selected_row_ != prev_row || active_section_ != prev_section) {
    g_pending_row_scroll = true;
  }

  ImDrawList& backdrop = *ImGui::GetBackgroundDrawList();
  backdrop.AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(w, h), IM_COL32(5, 7, 10, 240));
  backdrop.AddRectFilledMultiColor(ImVec2(0.0f, 0.0f), ImVec2(w, h * 0.5f),
                                   IM_COL32(26, 33, 46, 96), IM_COL32(9, 12, 18, 0),
                                   IM_COL32(9, 12, 18, 0), IM_COL32(26, 33, 46, 96));

  PushNativeCardStyle(io);
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
  if (ImGui::Begin("##wos-options-hub", nullptr,
                   kPanelWindow | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
                       ImGuiWindowFlags_NoNav)) {
    ImDrawList& dl = *ImGui::GetWindowDrawList();
    ImFont* font = ImGui::GetFont();

    const float margin = std::max(12.0f, w * 0.018f);
    const float side_w = std::clamp(w * 0.235f, 150.0f, 300.0f);
    const float top = std::max(14.0f, h * 0.042f);
    const float hint_h = std::clamp(h * 0.055f, 26.0f, 40.0f);
    const float content_x = margin + side_w + margin * 1.4f;
    const float content_w = std::max(180.0f, w - content_x - margin);
    const float content_bottom = h - hint_h - margin * 0.6f;

    const float title_fsz = std::max(20.0f, ImGui::GetFontSize() * 1.55f);
    const char* title = kMenuSectionNames[static_cast<int>(active_section_)];
    dl.AddText(font, title_fsz, ImVec2(content_x + 4.0f, top), IM_COL32(248, 250, 253, 255), title);
    const ImVec2 title_size = font->CalcTextSizeA(title_fsz, FLT_MAX, 0.0f, title);
    const float underline_y = top + title_size.y + 7.0f;
    dl.AddLine(ImVec2(content_x + 4.0f, underline_y),
               ImVec2(content_x + content_w - 4.0f, underline_y), IM_COL32(198, 30, 42, 255), 2.5f);
    dl.AddRectFilled(ImVec2(content_x + 4.0f, underline_y - 1.0f),
                     ImVec2(content_x + content_w - 4.0f, underline_y + 1.0f),
                     IM_COL32(198, 30, 42, 90));
    const float body_top = underline_y + 12.0f;

    {
      const rex::ui::WindowSize win = ui_->GetWindowSize();
      const rex::gpu::FrameStats stats = QueryActiveFrameStats();
      const double fps =
          stats.fps > 0.1 ? stats.fps : static_cast<double>(ImGui::GetIO().Framerate);
      char status[96];
      std::snprintf(status, sizeof(status), "%ux%u   %.0f FPS", win.width_px, win.height_px, fps);
      const float sfsz = ImGui::GetFontSize() * 0.82f;
      const ImVec2 ssz = font->CalcTextSizeA(sfsz, FLT_MAX, 0.0f, status);
      dl.AddText(font, sfsz, ImVec2(content_x + content_w - ssz.x - 6.0f, top + 6.0f),
                 IM_COL32(136, 150, 168, 220), status);
    }

    const float close_w = std::max(64.0f, w * 0.06f);
    const float close_h = std::max(26.0f, ImGui::GetFontSize() * 1.5f);
    ImGui::SetCursorScreenPos(ImVec2(content_x + content_w - close_w - 4.0f, body_top - close_h - 6.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 2.0f);
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.10f, 0.12f, 0.16f, 0.92f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.41f, 0.09f, 0.12f, 0.96f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.93f, 0.95f, 0.98f, 1.0f));
    if (ImGui::Button("CLOSE", ImVec2(close_w, close_h))) {
      CloseOptionsMenu();
      ImGui::PopStyleColor(3);
      ImGui::PopStyleVar();
      ImGui::PopStyleVar();
      ImGui::End();
      PopNativeCardStyle();
      return;
    }
    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar();

    const float item_h = std::clamp(h * 0.050f, 26.0f, 40.0f);
    const float side_y = top + 4.0f;
    ImGui::SetCursorScreenPos(ImVec2(margin, side_y));
    ImGui::BeginChild("##wos-menu-sections", ImVec2(side_w, content_bottom - side_y), false,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoNav);
    for (int i = 0; i < section_count; ++i) {
      const bool active = static_cast<int>(active_section_) == i;
      const ImVec2 p0 = ImGui::GetCursorScreenPos();
      ImGui::InvisibleButton(kMenuSectionIds[i], ImVec2(side_w - 10.0f, item_h));
      if (ImGui::IsItemClicked()) {
        active_section_ = static_cast<MenuSection>(i);
        selected_row_ = 0;
        section_changed_ = true;
        focus_ = MenuFocus::kPane;
      }
      const bool hovered = ImGui::IsItemHovered();
      ImDrawList& sdl = *ImGui::GetWindowDrawList();
      const ImVec2 p1(p0.x + side_w - 10.0f, p0.y + item_h - 2.0f);
      if (active) {
        sdl.AddRectFilled(p0, p1, IM_COL32(255, 255, 255, 18));
        sdl.AddRectFilled(ImVec2(p0.x, p0.y + 3.0f), ImVec2(p0.x + 3.0f, p1.y), IM_COL32(198, 30, 42, 255));
      } else if (hovered) {
        sdl.AddRectFilled(p0, p1, IM_COL32(255, 255, 255, 8));
      }
      if (active && focus_ == MenuFocus::kSidebar) {
        sdl.AddRect(p0, p1, IM_COL32(236, 242, 250, 130), 0.0f, 0, 1.0f);
      }
      const float label_fsz = ImGui::GetFontSize() * 0.95f;
      const ImU32 label_col = active ? IM_COL32(248, 250, 253, 255) : IM_COL32(146, 160, 180, 235);
      sdl.AddText(font, label_fsz,
                  ImVec2(p0.x + 16.0f, p0.y + (item_h - 2.0f - label_fsz) * 0.5f), label_col,
                  kMenuSectionNames[i]);
    }
    ImGui::EndChild();

    ImGui::SetCursorScreenPos(ImVec2(content_x, body_top));
    ImGui::BeginChild("##wos-menu-rows", ImVec2(content_w, content_bottom - body_top), false,
                      ImGuiWindowFlags_NoNav);
    if (section_changed_) {
      ImGui::SetScrollY(0.0f);
      section_changed_ = false;
    }
    int row_cursor = 0;
    const bool pane_focused = focus_ == MenuFocus::kPane;
    DrawSectionBody(active_section_, row_cursor, pane_focused ? nav.delta_x : 0,
                    pane_focused && nav.confirm, pane_focused);
    row_count_ = std::max(1, row_cursor);
    selected_row_ = std::clamp(selected_row_, 0, row_count_ - 1);
    if (g_row_clicked) {
      g_row_clicked = false;
      focus_ = MenuFocus::kPane;
    }
    g_pending_row_scroll = false;
    ImGui::EndChild();

    if (close_requested_) {
      close_requested_ = false;
      CloseOptionsMenu();
      ImGui::PopStyleVar();
      ImGui::End();
      PopNativeCardStyle();
      return;
    }

    const float hint_y = h - hint_h;
    dl.AddRectFilled(ImVec2(0.0f, hint_y), ImVec2(w, h), IM_COL32(11, 14, 20, 242));
    dl.AddLine(ImVec2(0.0f, hint_y), ImVec2(w, hint_y), IM_COL32(120, 138, 164, 70), 1.0f);
    const float hfsz = std::max(12.0f, ImGui::GetFontSize() * 0.84f);
    const char* hints =
        "ARROWS NAVIGATE     ENTER SELECT     (B) BACK     (LB/RB) SECTION";
    dl.AddText(font, hfsz, ImVec2(margin + 4.0f, hint_y + (hint_h - hfsz) * 0.5f),
               IM_COL32(198, 210, 226, 236), hints);
    const char* scope = focus_ == MenuFocus::kSidebar ? "SECTION LIST" : "OPTIONS";
    const ImVec2 scope_size = font->CalcTextSizeA(hfsz, FLT_MAX, 0.0f, scope);
    dl.AddText(font, hfsz,
               ImVec2(w - margin - scope_size.x - 4.0f, hint_y + (hint_h - hfsz) * 0.5f),
               IM_COL32(120, 136, 156, 220), scope);

    controls_.SetUiBlockerRect(0.0f, 0.0f, 1.0f, 1.0f);
  }
  ImGui::End();
  ImGui::PopStyleVar();
  PopNativeCardStyle();
}

void TouchOverlay::DrawEditorBar(ImGuiIO& io) {
  const float w = io.DisplaySize.x;
  const float h = io.DisplaySize.y;
  PushNativeCardStyle(io);
  const float bar_w = std::clamp(w * 0.72f, 340.0f, 700.0f);
  ImGui::SetNextWindowPos(ImVec2((w - bar_w) * 0.5f, std::max(8.0f, h * 0.02f)),
                          ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(bar_w, 0.0f), ImGuiCond_Always);
  if (ImGui::Begin("##touch-editor-bar", nullptr, kPanelWindow | ImGuiWindowFlags_AlwaysAutoResize)) {
    const Layout layout = controls_.GetLayout();
    const Control* sel = layout.Find(selected_);
    ImGui::Text("Drag buttons to move  |  Selected: %s",
                sel ? (sel->label.empty() ? sel->id.c_str() : sel->label.c_str()) : "<tap one>");
    if (sel) {
      float radius = sel->radius;
      ImGui::SetNextItemWidth(bar_w * 0.42f);
      if (ImGui::SliderFloat("##ed_rad", &radius, 0.02f, 0.30f, "Size %.3f")) {
        controls_.ScaleControl(sel->id, radius);
      }
      ImGui::SameLine();
      bool vis = sel->visible;
      if (ImGui::Checkbox("Visible", &vis)) {
        Layout edited = controls_.GetLayout();
        if (Control* target = edited.Find(sel->id)) {
          target->visible = vis;
        }
        controls_.SetLayout(edited);
      }
    }
    const float btn_h = std::max(28.0f, ImGui::GetFrameHeight() * 1.1f);
    if (ImGui::Button("Reset", ImVec2(bar_w * 0.24f, btn_h))) {
      (void)Settings().layout.Set(std::string{});
      applied_layout_.clear();
      controls_.SetLayout(DefaultLayout());
    }
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.80f, 0.14f, 0.20f, 0.96f));
    if (ImGui::Button("SAVE & DONE", ImVec2(-1.0f, btn_h))) {
      Layout current = controls_.GetLayout();
      current.opacity = static_cast<float>(Settings().opacity.Get());
      current.scale = static_cast<float>(Settings().scale.Get());
      current.labels = Settings().labels.Get();
      (void)Settings().layout.Set(LayoutToJson(current));
      SaveAllSettingsToConfig();
      (void)Settings().edit_mode.Set(false);
    }
    ImGui::PopStyleColor();
    const ImVec2 wp = ImGui::GetWindowPos();
    const ImVec2 ws = ImGui::GetWindowSize();
    controls_.SetUiBlockerRect(wp.x / w, wp.y / h, (wp.x + ws.x) / w, (wp.y + ws.y) / h);
  }
  ImGui::End();
  PopNativeCardStyle();
}

void TouchOverlay::DrawEditor(ImGuiIO& io, const DrawList& list) {
  ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
  ImGui::SetNextWindowSize(io.DisplaySize, ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  if (ImGui::Begin("##touch-editor", nullptr, kTransparentWindow)) {
    for (const DrawItem& item : list.items) {
      const std::string id = "##touch-" + item.control->id;
      const ImVec2 top_left(item.x - item.radius, item.y - item.radius);
      ImGui::SetCursorScreenPos(top_left);
      ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(1, 1, 1, 0.12f));
      ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1, 1, 1, 0.25f));
      ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.5f, 0.8f, 1.0f, 0.45f));
      ImGui::InvisibleButton(id.c_str(), ImVec2(item.radius * 2.0f, item.radius * 2.0f));
      const bool active = ImGui::IsItemActive();
      if (active) {
        selected_ = item.control->id;
      }
      if (ImGui::IsItemActivated()) {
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
        ImDrawList& dl = *ImGui::GetWindowDrawList();
        dl.AddCircle(ImVec2(item.x, item.y), item.radius + 4.0f, IM_COL32(120, 200, 255, 255), 0,
                     3.0f);
      }
      ImGui::PopStyleColor(3);
    }
  }
  ImGui::End();
  ImGui::PopStyleVar();
}

}  // namespace wos::touch
