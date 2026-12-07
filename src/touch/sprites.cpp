#include "touch/sprites.h"

#include <algorithm>
#include <cctype>
#include <cstring>

#include "touch/layout.h"

namespace wos::touch::sprites {

namespace {

constexpr std::string_view kCircle = "button_circle";
constexpr std::string_view kPill = "button_circle_wide";
constexpr std::string_view kStickPad = "joystick_circle_pad_d";
constexpr std::string_view kStickNub = "joystick_circle_nub_a";
constexpr std::string_view kHighlightSuffix = "_highlight";
constexpr std::string_view kNubSuffix = "_nub_a";
constexpr std::string_view kNubHighlightSuffix = "_nub_highlight";

bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) {
    return false;
  }
  return std::equal(a.begin(), a.end(), b.begin(),
                    [](char x, char y) { return std::tolower(static_cast<unsigned char>(x)) ==
                                                std::tolower(static_cast<unsigned char>(y)); });
}

// Finds the entry called head + tail, and returns its name: a view into the atlas table, valid
// for the life of the process, unlike the scratch buffer.
std::string_view FindSuffixed(std::string_view head, std::string_view tail) {
  char full[64];
  if (head.empty() || head.size() + tail.size() >= sizeof full) {
    return {};
  }
  std::memcpy(full, head.data(), head.size());
  std::memcpy(full + head.size(), tail.data(), tail.size());
  const Sprite* sprite = Find(std::string_view(full, head.size() + tail.size()));
  return sprite != nullptr ? sprite->name : std::string_view{};
}

struct Glyph {
  std::string_view label;
  std::string_view sprite;
  uint32_t color;
};

// Native Spider-Man: Web of Shadows action glyphs first (no Xbox gamepad glyphs by default), plus
// contextual menu/cutscene glyphs and legacy A/B/X/Y aliases for user-customized JSON layouts.
constexpr Glyph kGlyphs[] = {
    {"JUMP", "icon_jump", 0xFFFFFF},
    {"ATTACK", "icon_wos_melee", 0xFFFFFF},
    {"STRIKE", "icon_wos_webstrike", 0xFFFFFF},
    {"WEB", "icon_wos_web", 0xFFFFFF},
    {"SWING", "icon_wos_swing", 0xFFFFFF},
    {"SENSE", "icon_wos_sense", 0xFFFFFF},
    {"SPRINT", "icon_skip", 0xFFFFFF},
    {"DODGE", "icon_free_shield", 0xFFFFFF},
    {"SUIT", "icon_wos_suit", 0xFFFFFF},
    {"CAM", "icon_free_camera", 0xFFFFFF},
    {"MAP", "icon_free_map", 0xFFFFFF},
    {"PAUSE", "icon_free_pause", 0xFFFFFF},
    {"SKIP", "icon_free_skip", 0xFFFFFF},
    {"BACK", "icon_free_back", 0xFFFFFF},
    {"CONFIRM", "icon_checkmark", 0xFFFFFF},
    {"START", "icon_game_start", 0xFFFFFF},
    {"MENU", "icon_menu", 0xFFFFFF},
    {"PREV", "icon_prev", 0xFFFFFF},
    {"NEXT", "icon_next", 0xFFFFFF},
    {"VIDEO", "icon_video", 0xFFFFFF},
    {"SETTINGS", "icon_free_settings", 0xFFFFFF},
    {"OPTIONS", "icon_free_settings", 0xFFFFFF},
    {"A", "icon_button_a", 0x6CCB5F},
    {"B", "icon_button_b", 0xEB5345},
    {"X", "icon_button_x", 0x4A8DF0},
    {"Y", "icon_button_y", 0xF2C33C},
    {"RT", "icon_wos_swing", 0xFFFFFF},
    {"LT", "icon_wos_sense", 0xFFFFFF},
    {"LB", "icon_arrow", 0xFFFFFF},
    {"RB", "icon_free_rope", 0xFFFFFF},
    {"FIRE", "icon_fire", 0xFFFFFF},
    {"GRAB", "icon_free_rope", 0xFFFFFF},
};

}  // namespace

std::string_view ShapeFor(const Control& control) {
  if (!control.sprite.empty()) {
    return control.sprite;
  }
  switch (control.kind) {
    case ControlKind::kLeftStick:
    case ControlKind::kRightStick:
      return kStickPad;
    case ControlKind::kLeftTrigger:
    case ControlKind::kRightTrigger:
      return kPill;
    case ControlKind::kButton:
    case ControlKind::kCount:
      break;
  }
  switch (control.button) {
    case kDPadUp:
      return "dpad_element_north";
    case kDPadDown:
      return "dpad_element_south";
    case kDPadLeft:
      return "dpad_element_west";
    case kDPadRight:
      return "dpad_element_east";
    default:
      return kCircle;
  }
}

std::string_view NubFor(std::string_view pad) {
  // "joystick_circle_pad_d" -> "joystick_circle" + "_nub_a"; a pad named otherwise keeps the
  // circle knob, which every pad in the set is drawn to take.
  const size_t pad_at = pad.rfind("_pad_");
  if (pad_at == std::string_view::npos) {
    return kStickNub;
  }
  const std::string_view nub = FindSuffixed(pad.substr(0, pad_at), kNubSuffix);
  return nub.empty() ? kStickNub : nub;
}

std::string_view HighlightFor(std::string_view name) {
  return FindSuffixed(name, kHighlightSuffix);
}

std::string_view NubHighlightFor(std::string_view pad) {
  // The set has one highlight per knob shape, "joystick_circle_nub_highlight", not per knob letter.
  const size_t pad_at = pad.rfind("_pad_");
  if (pad_at == std::string_view::npos) {
    return {};
  }
  return FindSuffixed(pad.substr(0, pad_at), kNubHighlightSuffix);
}

std::string_view GlyphFor(std::string_view label) {
  for (const Glyph& glyph : kGlyphs) {
    if (EqualsIgnoreCase(label, glyph.label)) {
      return glyph.sprite;
    }
  }
  return {};
}

uint32_t GlyphColor(std::string_view label) {
  for (const Glyph& glyph : kGlyphs) {
    if (EqualsIgnoreCase(label, glyph.label)) {
      return glyph.color;
    }
  }
  return 0xFFFFFF;
}

}  // namespace wos::touch::sprites
