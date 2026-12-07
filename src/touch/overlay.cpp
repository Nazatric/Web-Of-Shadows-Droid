#include "touch/overlay.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>

#include <imgui.h>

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
  if (in_options && !was_in_options_) {
    options_collapsed_ = false;
  } else if (!in_options && was_in_options_) {
    options_collapsed_ = false;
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
  } else if (in_options || quick_options_open_) {
    const bool full_modal = wos::hooks::IsMainMenuOptionsOpen() || quick_options_open_;
    controls_.SetOptionsNavActive(true, full_modal);
    DrawOptionsHub(io, true);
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
        options_collapsed_ = false;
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
  }

  const bool selected = is_focused && (selected_row == idx);
  if (selected && scroll_here) {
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

void TouchOverlay::DrawOptionsHub(ImGuiIO& io, bool in_options_menu) {
  if (!in_options_menu) {
    controls_.SetUiBlockerRect(0.0f, 0.0f, 0.0f, 0.0f);
    return;
  }

  const float w = io.DisplaySize.x;
  const float h = io.DisplaySize.y;
  const bool main_menu_options = wos::hooks::IsMainMenuOptionsOpen();
  const bool in_guest_options = wos::hooks::IsInOptionsMenu();
  const bool full_modal = main_menu_options || quick_options_open_;
  PushNativeCardStyle(io);

  if (!full_modal && options_collapsed_) {
    const float pill_w = std::max(164.0f, w * 0.22f);
    const float pill_h = std::max(32.0f, h * 0.075f);
    const float px = w - pill_w - std::max(14.0f, w * 0.02f);
    const float py = h * 0.140f;
    ImGui::SetNextWindowPos(ImVec2(px, py), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(pill_w, pill_h), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(4.0f, 4.0f));
    if (ImGui::Begin("##wos-opt-pill", nullptr, kPanelWindow | ImGuiWindowFlags_NoScrollbar)) {
      ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.96f, 0.97f, 0.99f, 1.0f));
      ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.03f, 0.04f, 0.06f, 1.0f));
      if (ImGui::Button("VIDEO & CONTROLS", ImVec2(-1.0f, -1.0f))) {
        options_collapsed_ = false;
      }
      ImGui::PopStyleColor(2);
      const ImVec2 wp = ImGui::GetWindowPos();
      const ImVec2 ws = ImGui::GetWindowSize();
      controls_.SetUiBlockerRect(wp.x / w, wp.y / h, (wp.x + ws.x) / w, (wp.y + ws.y) / h);
    }
    ImGui::End();
    ImGui::PopStyleVar();
    PopNativeCardStyle();
    return;
  }

  const NavInput nav = full_modal ? PollOptionsNav(io) : NavInput{};
  if (nav.tab_delta != 0) {
    const int next_tab = WrapIndex(static_cast<int>(active_tab_), nav.tab_delta, 3);
    active_tab_ = static_cast<HubTab>(next_tab);
    selected_row_ = 0;
  }
  if (nav.delta_y != 0 && row_count_ > 0) {
    selected_row_ = WrapIndex(selected_row_, nav.delta_y, row_count_);
  }
  if (nav.back && full_modal) {
    SaveAllSettingsToConfig();
    if (main_menu_options) {
      wos::hooks::CloseMainMenuOptions();
    }
    quick_options_open_ = false;
  }

  const float panel_w =
      full_modal ? std::clamp(w * 0.76f, 430.0f, 840.0f) : std::clamp(w * 0.52f, 340.0f, 590.0f);
  const float panel_h =
      full_modal ? std::clamp(h * 0.82f, 270.0f, 680.0f) : std::max(220.0f, h * 0.72f);
  const float panel_x =
      full_modal ? (w - panel_w) * 0.5f : (w - panel_w - std::max(12.0f, w * 0.02f));
  const float panel_y = full_modal ? (h - panel_h) * 0.5f : std::max(44.0f, h * 0.145f);
  ImGui::SetNextWindowPos(ImVec2(panel_x, panel_y), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(panel_w, panel_h), ImGuiCond_Always);

  if (ImGui::Begin("##wos-options-hub", nullptr, kPanelWindow | ImGuiWindowFlags_NoScrollbar)) {
    const bool sprites_ok = atlas_.Ensure();
    // Native WoS obsidian header plate matching Pause/Main Menu bar.
    const ImVec2 hdr_p0 = ImGui::GetCursorScreenPos();
    const float hdr_w = ImGui::GetContentRegionAvail().x;
    const float hdr_h = std::max(24.0f, ImGui::GetFontSize() * 1.45f);
    ImDrawList& hdr_dl = *ImGui::GetWindowDrawList();
    hdr_dl.AddRectFilled(hdr_p0, ImVec2(hdr_p0.x + hdr_w, hdr_p0.y + hdr_h), IM_COL32(18, 22, 30, 245));
    hdr_dl.AddRectFilled(hdr_p0, ImVec2(hdr_p0.x + 4.0f, hdr_p0.y + hdr_h), IM_COL32(204, 30, 42, 255));
    const char* title_txt = main_menu_options
                                ? "OPTIONS"
                                : (in_guest_options ? "PAUSE MENU  //  OPTIONS" : "QUICK OPTIONS");
    ImFont* hdr_font = ImGui::GetFont();
    const float hdr_fsz = ImGui::GetFontSize() * 1.04f;
    const ImVec2 hdr_tsz = hdr_font->CalcTextSizeA(hdr_fsz, FLT_MAX, 0.0f, title_txt);
    hdr_dl.AddText(hdr_font, hdr_fsz,
                   ImVec2(hdr_p0.x + 12.0f, hdr_p0.y + (hdr_h - hdr_tsz.y) * 0.5f),
                   IM_COL32(242, 246, 252, 255), title_txt);
    ImGui::Dummy(ImVec2(hdr_w, hdr_h + 2.0f));

    const float tab_h = std::max(28.0f, ImGui::GetFrameHeight() * 1.10f);
    const float action_w = std::max(70.0f, panel_w * 0.14f);
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const float tabs_avail = ImGui::GetContentRegionAvail().x - action_w - gap * 3.0f;
    const float tab0_w = std::max(90.0f, tabs_avail * 0.44f);
    const float tab1_w = std::max(72.0f, tabs_avail * 0.30f);
    const float tab2_w = std::max(60.0f, tabs_avail - tab0_w - tab1_w);

    auto draw_tab = [&](const char* id, const char* label, std::string_view icon_name, HubTab tab,
                        float tw) {
      const bool active = active_tab_ == tab;
      if (active) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.96f, 0.97f, 0.99f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
      }
      const ImVec2 pos = ImGui::GetCursorScreenPos();
      const bool clicked = ImGui::Button(id, ImVec2(tw, tab_h));
      if (active) {
        ImGui::PopStyleColor(2);
      }
      if (clicked) {
        active_tab_ = tab;
        selected_row_ = 0;
      }
      ImDrawList& dl = *ImGui::GetWindowDrawList();
      if (active) {
        dl.AddRectFilled(ImVec2(pos.x, pos.y + tab_h - 3.0f), ImVec2(pos.x + tw, pos.y + tab_h),
                         IM_COL32(204, 30, 42, 255));
      }
      ImFont* font = ImGui::GetFont();
      const float font_sz = ImGui::GetFontSize() * 0.92f;
      const ImVec2 tsz = font->CalcTextSizeA(font_sz, FLT_MAX, 0.0f, label);
      const sprites::Sprite* icon = sprites_ok ? atlas_.Find(icon_name) : nullptr;
      const float icon_sz = tab_h * 0.46f;
      const float igap = icon ? icon_sz * 0.24f : 0.0f;
      const float total_w = (icon ? icon_sz : 0.0f) + igap + tsz.x;
      const float start_x = pos.x + (tw - total_w) * 0.5f;
      const float cy = pos.y + tab_h * 0.5f;
      const ImU32 fg = active ? IM_COL32(8, 10, 14, 255) : IM_COL32(236, 242, 250, 255);
      if (icon) {
        DrawSprite(dl, atlas_, *icon, start_x + icon_sz * 0.5f, cy, icon_sz, fg);
      }
      dl.AddText(font, font_sz, ImVec2(start_x + (icon ? icon_sz + igap : 0.0f), cy - tsz.y * 0.5f),
                 fg, label);
    };
    draw_tab("##tab_video", "VIDEO & GRAPHICS", "icon_free_monitor", HubTab::kVideo, tab0_w);
    ImGui::SameLine();
    draw_tab("##tab_touch", "CONTROLS", "icon_free_gamepad", HubTab::kTouch, tab1_w);
    ImGui::SameLine();
    draw_tab("##tab_game", "GAME", "icon_free_settings", HubTab::kGame, tab2_w);
    ImGui::SameLine();
    if (main_menu_options || (quick_options_open_ && !in_guest_options)) {
      ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.80f, 0.14f, 0.20f, 0.96f));
      if (ImGui::Button("BACK", ImVec2(action_w, tab_h))) {
        SaveAllSettingsToConfig();
        if (main_menu_options) {
          wos::hooks::CloseMainMenuOptions();
        }
        quick_options_open_ = false;
      }
      ImGui::PopStyleColor();
    } else if (ImGui::Button("HIDE", ImVec2(action_w, tab_h))) {
      options_collapsed_ = true;
    }

    ImGui::Separator();

    const float footer_h = full_modal ? std::max(24.0f, ImGui::GetFontSize() * 1.45f) : 0.0f;
    ImGui::BeginChild("##wos-opt-scroll", ImVec2(0.0f, -footer_h), false,
                      ImGuiWindowFlags_AlwaysVerticalScrollbar);
    int row_cursor = 0;
    const bool is_focused = full_modal;
    if (active_tab_ == HubTab::kVideo) {
      DrawVideoTab(row_cursor, nav.delta_x, nav.confirm, is_focused);
    } else if (active_tab_ == HubTab::kTouch) {
      DrawTouchTab(row_cursor, nav.delta_x, nav.confirm, is_focused);
    } else {
      DrawGameTab(row_cursor, nav.delta_x, nav.confirm, is_focused);
    }
    row_count_ = std::max(1, row_cursor);
    selected_row_ = std::clamp(selected_row_, 0, row_count_ - 1);
    ImGui::EndChild();

    if (full_modal) {
      const ImVec2 fp0 = ImGui::GetCursorScreenPos();
      const float fw = ImGui::GetContentRegionAvail().x;
      ImDrawList& fdl = *ImGui::GetWindowDrawList();
      fdl.AddLine(fp0, ImVec2(fp0.x + fw, fp0.y), IM_COL32(150, 168, 194, 75), 1.0f);
      const float lfsz = ImGui::GetFontSize() * 0.86f;
      const char* legend = "NAVIGATE    (A) SELECT / CHANGE    (LT/RT) TAB    (B) BACK";
      const ImVec2 ltsz = hdr_font->CalcTextSizeA(lfsz, FLT_MAX, 0.0f, legend);
      fdl.AddText(hdr_font, lfsz, ImVec2(fp0.x + 10.0f, fp0.y + (footer_h - ltsz.y) * 0.5f),
                  IM_COL32(214, 224, 238, 240), legend);
    }

    const ImVec2 wp = ImGui::GetWindowPos();
    const ImVec2 ws = ImGui::GetWindowSize();
    controls_.SetUiBlockerRect(wp.x / w, wp.y / h, (wp.x + ws.x) / w, (wp.y + ws.y) / h);
  }
  ImGui::End();
  PopNativeCardStyle();
}

void TouchOverlay::DrawVideoTab(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                bool is_focused) {
  const rex::ui::WindowSize win = ui_->GetWindowSize();
  const rex::gpu::FrameStats stats = QueryActiveFrameStats();
  const double fps = stats.fps > 0.1 ? stats.fps : static_cast<double>(ImGui::GetIO().Framerate);
  const double ft_ms = stats.frame_time_ms > 0.0 ? stats.frame_time_ms
                                                 : (fps > 0.1 ? 1000.0 / fps : 0.0);
  const bool scroll_here = false;

  ImGui::TextColored(ImVec4(0.68f, 0.76f, 0.86f, 1.0f), "PANEL %ux%u   |   %.1f FPS (%.1f MS)",
                     win.width_px, win.height_px, fps, ft_ms);

  DrawNativeSection("PERFORMANCE & DISPLAY");
  bool show_fps = Video().fps_overlay.Get();
  if (DrawNativeRow("##v_fps_ov", "ON-SCREEN FPS COUNTER", show_fps ? "ON" : "OFF", row_cursor,
                    selected_row_, nav_delta_x, nav_confirm, is_focused, scroll_here) != 0) {
    (void)Video().fps_overlay.Set(!show_fps);
  }

  int preset_idx = 0;
  {
    const std::string p = Video().perf_preset.Get();
    if (p == "balanced") {
      preset_idx = 1;
    } else if (p == "quality") {
      preset_idx = 2;
    }
  }
  const std::array preset_names{"FAST (MOBILE)", "BALANCED", "HIGH QUALITY"};
  if (const int step =
          DrawNativeRow("##v_preset", "PERFORMANCE PRESET", preset_names[preset_idx], row_cursor,
                        selected_row_, nav_delta_x, nav_confirm, is_focused, scroll_here)) {
    preset_idx = WrapIndex(preset_idx, step, 3);
    if (preset_idx == 0) {
      (void)Video().perf_preset.Set("performance");
      (void)WriteSettingText("gpu.resolution_scale_x", "1");
      (void)WriteSettingText("gpu.resolution_scale_y", "1");
      (void)WriteSettingText("gpu.xenos.native_2x_msaa", "false");
      (void)WriteSettingText("gpu.xenos.gamma_render_target_as_unorm16", "false");
      (void)WriteSettingText("gpu.xenos.readback_memexport", "false");
      (void)WriteSettingText("gpu.anisotropic_override", "0");
      (void)WriteSettingText("gpu.vulkan.allow_present_mode_mailbox", "true");
      (void)WriteSettingText("gpu.vsync", "false");
      (void)WriteSettingText("gpu.xenos.vblank_rate", "60.0");
      (void)WriteSettingText("gpu.xenos.occlusion_query_enable", "false");
      (void)WriteSettingText("gpu.xenos.async_shader_compilation", "true");
    } else if (preset_idx == 1) {
      (void)Video().perf_preset.Set("balanced");
      (void)WriteSettingText("gpu.resolution_scale_x", "1");
      (void)WriteSettingText("gpu.resolution_scale_y", "1");
      (void)WriteSettingText("gpu.xenos.native_2x_msaa", "false");
      (void)WriteSettingText("gpu.xenos.gamma_render_target_as_unorm16", "false");
      (void)WriteSettingText("gpu.xenos.readback_memexport", "false");
      (void)WriteSettingText("gpu.anisotropic_override", "2");
      (void)WriteSettingText("gpu.vulkan.allow_present_mode_mailbox", "true");
      (void)WriteSettingText("gpu.vsync", "false");
      (void)WriteSettingText("gpu.xenos.vblank_rate", "60.0");
      (void)WriteSettingText("gpu.xenos.occlusion_query_enable", "false");
      (void)WriteSettingText("gpu.xenos.async_shader_compilation", "true");
    } else {
      (void)Video().perf_preset.Set("quality");
      (void)WriteSettingText("gpu.resolution_scale_x", "2");
      (void)WriteSettingText("gpu.resolution_scale_y", "2");
      (void)WriteSettingText("gpu.xenos.native_2x_msaa", "true");
      (void)WriteSettingText("gpu.xenos.gamma_render_target_as_unorm16", "true");
      (void)WriteSettingText("gpu.xenos.readback_memexport", "false");
      (void)WriteSettingText("gpu.anisotropic_override", "3");
      (void)WriteSettingText("gpu.vulkan.allow_present_mode_mailbox", "true");
      (void)WriteSettingText("gpu.vsync", "true");
      (void)WriteSettingText("gpu.xenos.vblank_rate", "60.0");
      (void)WriteSettingText("gpu.xenos.occlusion_query_enable", "true");
      (void)WriteSettingText("gpu.xenos.async_shader_compilation", "true");
    }
    restart_needed_ = true;
    SaveAllSettingsToConfig();
  }

  int aspect_idx = static_cast<int>(wos::hooks::ParseAspectMode(Video().aspect_mode.Get()));
  const std::array aspect_names{"ULTRAWIDE HOR+", "16:9 CLASSIC", "STRETCH FILL"};
  if (const int step =
          DrawNativeRow("##v_aspect", "ASPECT RATIO MODE", aspect_names[aspect_idx], row_cursor,
                        selected_row_, nav_delta_x, nav_confirm, is_focused, scroll_here)) {
    aspect_idx = WrapIndex(aspect_idx, step, 3);
    const wos::hooks::AspectMode next = static_cast<wos::hooks::AspectMode>(aspect_idx);
    (void)Video().aspect_mode.Set(std::string(wos::hooks::AspectModeName(next)));
  }

  bool fmv_fill = Video().fmv_fill.Get();
  if (DrawNativeRow("##v_fmv", "EXPAND 16:9 CUTSCENES", fmv_fill ? "ON" : "OFF", row_cursor,
                    selected_row_, nav_delta_x, nav_confirm, is_focused, scroll_here) != 0) {
    (void)Video().fmv_fill.Set(!fmv_fill);
  }

  DrawNativeSection("RESOLUTION & ANTI-ALIASING");
  int scale_idx = 0;
  {
    const std::string sx_text = ReadSettingText("gpu.resolution_scale_x", "1");
    if (sx_text == "2") {
      scale_idx = 1;
    } else if (sx_text == "3") {
      scale_idx = 2;
    }
  }
  const std::array res_names{"1X (720P) *", "2X (1440P) *", "3X (2160P) *"};
  if (const int step =
          DrawNativeRow("##v_res", "INTERNAL RESOLUTION", res_names[scale_idx], row_cursor,
                        selected_row_, nav_delta_x, nav_confirm, is_focused, scroll_here)) {
    scale_idx = WrapIndex(scale_idx, step, 3);
    const char* vals[] = {"1", "2", "3"};
    (void)WriteSettingText("gpu.resolution_scale_x", vals[scale_idx]);
    (void)WriteSettingText("gpu.resolution_scale_y", vals[scale_idx]);
    restart_needed_ = true;
  }

  bool msaa = ReadSettingText("gpu.xenos.native_2x_msaa", "true") == "true";
  if (DrawNativeRow("##v_msaa", "NATIVE 2X MSAA", msaa ? "ON" : "OFF", row_cursor, selected_row_,
                    nav_delta_x, nav_confirm, is_focused, scroll_here) != 0) {
    (void)WriteSettingText("gpu.xenos.native_2x_msaa", msaa ? "false" : "true");
  }

  int fxaa_idx = 0;
  {
    const std::string fx = ReadSettingText("gpu.xenos.swap_post_effect", "none");
    if (fx == "fxaa") {
      fxaa_idx = 1;
    } else if (fx == "fxaa_extreme") {
      fxaa_idx = 2;
    }
  }
  const std::array fxaa_names{"OFF *", "FXAA *", "FXAA+ *"};
  if (const int step =
          DrawNativeRow("##v_fxaa", "POST-PROCESS AA", fxaa_names[fxaa_idx], row_cursor,
                        selected_row_, nav_delta_x, nav_confirm, is_focused, scroll_here)) {
    fxaa_idx = WrapIndex(fxaa_idx, step, 3);
    const char* vals[] = {"none", "fxaa", "fxaa_extreme"};
    (void)WriteSettingText("gpu.xenos.swap_post_effect", vals[fxaa_idx]);
    restart_needed_ = true;
  }

  int aniso_idx = 0;
  {
    const std::string an = ReadSettingText("gpu.anisotropic_override", "3");
    if (an == "0") {
      aniso_idx = 1;
    } else if (an == "2") {
      aniso_idx = 2;
    } else if (an == "3") {
      aniso_idx = 3;
    } else if (an == "4") {
      aniso_idx = 4;
    } else if (an == "5") {
      aniso_idx = 5;
    }
  }
  const std::array aniso_names{"AUTO", "OFF", "2X", "4X", "8X", "16X"};
  if (const int step =
          DrawNativeRow("##v_aniso", "ANISOTROPIC FILTERING", aniso_names[aniso_idx], row_cursor,
                        selected_row_, nav_delta_x, nav_confirm, is_focused, scroll_here)) {
    aniso_idx = WrapIndex(aniso_idx, step, 6);
    const char* vals[] = {"-1", "0", "2", "3", "4", "5"};
    (void)WriteSettingText("gpu.anisotropic_override", vals[aniso_idx]);
  }

  DrawNativeSection("FRAME PACING & COLOR");
  bool vsync = ReadSettingText("gpu.vsync", "false") == "true";
  if (DrawNativeRow("##v_vsync", "VSYNC", vsync ? "ON" : "OFF", row_cursor, selected_row_,
                    nav_delta_x, nav_confirm, is_focused, scroll_here) != 0) {
    (void)WriteSettingText("gpu.vsync", vsync ? "false" : "true");
  }

  bool mailbox = ReadSettingText("gpu.vulkan.allow_present_mode_mailbox", "false") == "true";
  if (DrawNativeRow("##v_mailbox", "MAILBOX PRESENT *", mailbox ? "ON" : "OFF", row_cursor,
                    selected_row_, nav_delta_x, nav_confirm, is_focused, scroll_here) != 0) {
    (void)WriteSettingText("gpu.vulkan.allow_present_mode_mailbox", mailbox ? "false" : "true");
    restart_needed_ = true;
  }

  bool async_shaders = ReadSettingText("gpu.xenos.async_shader_compilation", "true") == "true";
  if (DrawNativeRow("##v_async", "ASYNC SHADER COMPILE", async_shaders ? "ON" : "OFF", row_cursor,
                    selected_row_, nav_delta_x, nav_confirm, is_focused, scroll_here) != 0) {
    (void)WriteSettingText("gpu.xenos.async_shader_compilation", async_shaders ? "false" : "true");
  }

  bool occl = ReadSettingText("gpu.xenos.occlusion_query_enable", "true") == "true";
  if (DrawNativeRow("##v_occl", "OCCLUSION QUERIES", occl ? "ON" : "OFF", row_cursor, selected_row_,
                    nav_delta_x, nav_confirm, is_focused, scroll_here) != 0) {
    (void)WriteSettingText("gpu.xenos.occlusion_query_enable", occl ? "false" : "true");
  }

  bool page_state = ReadSettingText("gpu.xenos.clear_memory_page_state", "true") == "true";
  if (DrawNativeRow("##v_page", "REFRESH GPU PAGES", page_state ? "ON" : "OFF", row_cursor,
                    selected_row_, nav_delta_x, nav_confirm, is_focused, scroll_here) != 0) {
    (void)WriteSettingText("gpu.xenos.clear_memory_page_state", page_state ? "false" : "true");
  }

  int fps_idx = 0;
  {
    const std::string fl = ReadSettingText("gpu.frame_limit", "0");
    char* end = nullptr;
    const double parsed = std::strtod(fl.c_str(), &end);
    if (end != fl.c_str()) {
      switch (static_cast<int>(std::lround(parsed))) {
        case 30: fps_idx = 1; break;
        case 45: fps_idx = 2; break;
        case 60: fps_idx = 3; break;
        case 90: fps_idx = 4; break;
        case 120: fps_idx = 5; break;
        default: break;
      }
    }
  }
  const std::array fps_names{"MAX", "30 FPS", "45 FPS", "60 FPS", "90 FPS", "120 FPS"};
  if (const int step = DrawNativeRow("##v_fps", "FPS LIMIT", fps_names[fps_idx], row_cursor,
                                     selected_row_, nav_delta_x, nav_confirm, is_focused,
                                     scroll_here)) {
    fps_idx = WrapIndex(fps_idx, step, 6);
    const char* vals[] = {"0", "30", "45", "60", "90", "120"};
    (void)WriteSettingText("gpu.frame_limit", vals[fps_idx]);
  }

  if (const auto guest_gamma = wos::hooks::ReadGuestGamma()) {
    char gbuf[24];
    std::snprintf(gbuf, sizeof(gbuf), "%.2f", *guest_gamma);
    if (const int step = DrawNativeRow("##v_gamma", "IN-GAME GAMMA", gbuf, row_cursor,
                                       selected_row_, nav_delta_x, nav_confirm, is_focused,
                                       scroll_here)) {
      const float next_g = std::clamp(*guest_gamma + static_cast<float>(step) * 0.05f, 0.0f, 1.0f);
      (void)wos::hooks::WriteGuestGamma(next_g);
    }
  }

  bool unorm16 = ReadSettingText("gpu.xenos.gamma_render_target_as_unorm16", "true") == "true";
  if (DrawNativeRow("##v_unorm16", "16-BIT GAMMA TARGET", unorm16 ? "ON" : "OFF", row_cursor,
                    selected_row_, nav_delta_x, nav_confirm, is_focused, scroll_here) != 0) {
    (void)WriteSettingText("gpu.xenos.gamma_render_target_as_unorm16", unorm16 ? "false" : "true");
  }

  bool dither = ReadSettingText("gpu.xenos.present_dither", "false") == "true";
  if (DrawNativeRow("##v_dither", "SWAPCHAIN DITHERING", dither ? "ON" : "OFF", row_cursor,
                    selected_row_, nav_delta_x, nav_confirm, is_focused, scroll_here) != 0) {
    (void)WriteSettingText("gpu.xenos.present_dither", dither ? "false" : "true");
  }

  if (restart_needed_) {
    ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.28f, 1.0f),
                       "* SAVE CONFIG AND RELAUNCH TO APPLY RESOLUTION / FXAA / MAILBOX.");
  }

  if (DrawNativeRow("##v_save", "SAVE VIDEO SETTINGS", "APPLY", row_cursor, selected_row_,
                    nav_delta_x, nav_confirm, is_focused, scroll_here, true) != 0) {
    SaveAllSettingsToConfig();
  }
}

void TouchOverlay::DrawGameTab(int& row_cursor, int nav_delta_x, bool nav_confirm, bool is_focused) {
  const bool scroll_here = false;
  DrawNativeSection("LIVE IN-GAME OPTIONS");
  ImGui::TextWrapped("Reads and writes Spider-Man: Web of Shadows memory directly.");

  if (const auto vib = wos::hooks::ReadGuestVibration()) {
    if (DrawNativeRow("##g_vib", "CONTROLLER VIBRATION", *vib ? "ON" : "OFF", row_cursor,
                      selected_row_, nav_delta_x, nav_confirm, is_focused, scroll_here) != 0) {
      (void)wos::hooks::WriteGuestVibration(!*vib);
    }
  } else {
    ImGui::TextDisabled("VIBRATION: INITIALIZING...");
  }

  if (const auto easy_swing = wos::hooks::ReadGuestEasySwinging()) {
    if (DrawNativeRow("##g_swing", "EASY WEB SWINGING", *easy_swing ? "ON" : "OFF", row_cursor,
                      selected_row_, nav_delta_x, nav_confirm, is_focused, scroll_here) != 0) {
      (void)wos::hooks::WriteGuestEasySwinging(!*easy_swing);
    }
  } else {
    ImGui::TextDisabled("EASY WEB SWINGING: AVAILABLE ONCE PROFILE LOADS.");
  }

  if (const auto guest_gamma = wos::hooks::ReadGuestGamma()) {
    char gbuf[24];
    std::snprintf(gbuf, sizeof(gbuf), "%.2f", *guest_gamma);
    if (const int step = DrawNativeRow("##g_gamma", "IN-GAME BRIGHTNESS", gbuf, row_cursor,
                                       selected_row_, nav_delta_x, nav_confirm, is_focused,
                                       scroll_here)) {
      const float next_g = std::clamp(*guest_gamma + static_cast<float>(step) * 0.05f, 0.0f, 1.0f);
      (void)wos::hooks::WriteGuestGamma(next_g);
    }
  }

  DrawNativeSection("DISPLAY SYNC");
  const wos::hooks::AspectMode aspect = wos::hooks::ParseAspectMode(Video().aspect_mode.Get());
  ImGui::Text("VIEWPORT ASPECT: %s", wos::hooks::AspectModeName(aspect));
  const auto snap = wos::hooks::CurrentGuestSnapshot();
  ImGui::Text("3D PROJECTION PATCH: %s", snap.memory_ready ? "ACTIVE (.RDATA)" : "WAITING");
}

void TouchOverlay::DrawTouchTab(int& row_cursor, int nav_delta_x, bool nav_confirm,
                                bool is_focused) {
  TouchSettings& settings = Settings();
  const bool scroll_here = false;
  DrawNativeSection("TOUCH & CAMERA CONTROLS");

  bool enabled = settings.enabled.Get();
  if (DrawNativeRow("##t_en", "ON-SCREEN TOUCH CONTROLS", enabled ? "ON" : "OFF", row_cursor,
                    selected_row_, nav_delta_x, nav_confirm, is_focused, scroll_here) != 0) {
    (void)settings.enabled.Set(!enabled);
  }

  bool auto_hide = settings.auto_hide.Get();
  if (DrawNativeRow("##t_hide", "AUTO-HIDE IN MENUS & CUTSCENES", auto_hide ? "ON" : "OFF",
                    row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                    scroll_here) != 0) {
    (void)settings.auto_hide.Set(!auto_hide);
  }

  bool auto_sprint = settings.auto_sprint.Get();
  if (DrawNativeRow("##t_sprint", "LEFT STICK EDGE AUTO-SPRINT", auto_sprint ? "ON" : "OFF",
                    row_cursor, selected_row_, nav_delta_x, nav_confirm, is_focused,
                    scroll_here) != 0) {
    (void)settings.auto_sprint.Set(!auto_sprint);
  }

  bool labels = settings.labels.Get();
  if (DrawNativeRow("##t_labels", "SPIDER-MAN ACTION ICONS", labels ? "ON" : "OFF", row_cursor,
                    selected_row_, nav_delta_x, nav_confirm, is_focused, scroll_here) != 0) {
    (void)settings.labels.Set(!labels);
  }

  {
    const float opacity = static_cast<float>(settings.opacity.Get());
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%.0f%%", opacity * 100.0f);
    if (const int step = DrawNativeRow("##t_op", "BUTTON OPACITY", buf, row_cursor, selected_row_,
                                       nav_delta_x, nav_confirm, is_focused, scroll_here)) {
      (void)settings.opacity.Set(std::clamp(opacity + static_cast<float>(step) * 0.05f, 0.15f, 1.0f));
    }
  }

  {
    const float scale = static_cast<float>(settings.scale.Get());
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%.2fX", scale);
    if (const int step = DrawNativeRow("##t_sc", "GLOBAL CONTROL SIZE", buf, row_cursor,
                                       selected_row_, nav_delta_x, nav_confirm, is_focused,
                                       scroll_here)) {
      (void)settings.scale.Set(std::clamp(scale + static_cast<float>(step) * 0.05f, 0.55f, 2.0f));
    }
  }

  {
    const float dz = static_cast<float>(settings.deadzone.Get());
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%.2f", dz);
    if (const int step = DrawNativeRow("##t_dz", "LEFT STICK DEADZONE", buf, row_cursor,
                                       selected_row_, nav_delta_x, nav_confirm, is_focused,
                                       scroll_here)) {
      (void)settings.deadzone.Set(std::clamp(dz + static_cast<float>(step) * 0.02f, 0.05f, 0.40f));
    }
  }

  {
    const float sens = static_cast<float>(settings.camera_sensitivity.Get());
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%.2fX", sens);
    if (const int step = DrawNativeRow("##t_cam", "TOUCH CAMERA SENSITIVITY", buf, row_cursor,
                                       selected_row_, nav_delta_x, nav_confirm, is_focused,
                                       scroll_here)) {
      (void)settings.camera_sensitivity.Set(
          std::clamp(sens + static_cast<float>(step) * 0.10f, 0.40f, 2.50f));
    }
  }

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
                                       selected_row_, nav_delta_x, nav_confirm, is_focused,
                                       scroll_here)) {
      sel_idx = WrapIndex(sel_idx, step, static_cast<int>(layout.controls.size()));
      selected_ = layout.controls[static_cast<size_t>(sel_idx)].id;
    }
    if (const Control* c = layout.Find(selected_)) {
      char rbuf[24];
      std::snprintf(rbuf, sizeof(rbuf), "%.3f", c->radius);
      if (const int step = DrawNativeRow("##t_rad", "SELECTED BUTTON SIZE", rbuf, row_cursor,
                                         selected_row_, nav_delta_x, nav_confirm, is_focused,
                                         scroll_here)) {
        controls_.ScaleControl(
            selected_, std::clamp(c->radius + static_cast<float>(step) * 0.005f, 0.02f, 0.30f));
      }
      if (DrawNativeRow("##t_vis", "SHOW SELECTED BUTTON", c->visible ? "ON" : "OFF", row_cursor,
                        selected_row_, nav_delta_x, nav_confirm, is_focused, scroll_here) != 0) {
        Layout edited = controls_.GetLayout();
        if (Control* target = edited.Find(selected_)) {
          target->visible = !c->visible;
        }
        controls_.SetLayout(edited);
      }
    }
  }

  if (DrawNativeRow("##t_edit", "REPOSITION CONTROLS ON SCREEN", "OPEN", row_cursor, selected_row_,
                    nav_delta_x, nav_confirm, is_focused, scroll_here, true) != 0) {
    (void)settings.enabled.Set(true);
    (void)settings.edit_mode.Set(true);
  }
  if (DrawNativeRow("##t_reset", "RESET DEFAULT TOUCH LAYOUT", "RESET", row_cursor, selected_row_,
                    nav_delta_x, nav_confirm, is_focused, scroll_here, true) != 0) {
    (void)settings.layout.Set(std::string{});
    applied_layout_.clear();
    layout_initialized_ = true;
    Layout reset = DefaultLayout();
    reset.opacity = static_cast<float>(settings.opacity.Get());
    reset.scale = static_cast<float>(settings.scale.Get());
    reset.labels = settings.labels.Get();
    controls_.SetLayout(reset);
  }
  if (DrawNativeRow("##t_save", "SAVE CONTROLS CONFIG", "SAVE", row_cursor, selected_row_,
                    nav_delta_x, nav_confirm, is_focused, scroll_here, true) != 0) {
    Layout current = controls_.GetLayout();
    current.opacity = static_cast<float>(settings.opacity.Get());
    current.scale = static_cast<float>(settings.scale.Get());
    current.labels = settings.labels.Get();
    if (auto stored = settings.layout.Set(LayoutToJson(current)); !stored) {
      REXLOG_WARN("touch: could not store layout: {}", stored.error().message);
    }
    SaveAllSettingsToConfig();
  }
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
