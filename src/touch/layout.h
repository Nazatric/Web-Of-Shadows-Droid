// Touch control layout for Web of Shadows Android gameplay controls.
//
// Coordinates are normalized: x and y in [0, 1] of the window, radii in fractions of min(width,
// height). ControlState turns them into pixels for hit testing and the overlay draws them using
// the high-DPI wos_touch_atlas.png sprites.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wos::touch {

// The bits of rex::hid::PadButton, repeated so this header stays free of SDK types and compiles in
// the unit test with only the standard library.
inline constexpr uint16_t kDPadUp = 0x0001;
inline constexpr uint16_t kDPadDown = 0x0002;
inline constexpr uint16_t kDPadLeft = 0x0004;
inline constexpr uint16_t kDPadRight = 0x0008;
inline constexpr uint16_t kStart = 0x0010;
inline constexpr uint16_t kBack = 0x0020;
inline constexpr uint16_t kLeftThumb = 0x0040;
inline constexpr uint16_t kRightThumb = 0x0080;
inline constexpr uint16_t kLeftShoulder = 0x0100;
inline constexpr uint16_t kRightShoulder = 0x0200;
inline constexpr uint16_t kA = 0x1000;
inline constexpr uint16_t kB = 0x2000;
inline constexpr uint16_t kX = 0x4000;
inline constexpr uint16_t kY = 0x8000;

enum class ControlKind : uint8_t {
  kButton,       /**< Digital: pressed or not. */
  kLeftTrigger,  /**< Analog button, reports 255 on the left trigger while held. */
  kRightTrigger, /**< Analog button, reports 255 on the right trigger while held. */
  kLeftStick,    /**< Floating/fixed movement stick. */
  kRightStick,   /**< Legacy only; stripped on load (camera is native swipe). */
  kCount,
};

enum class StickMode : uint8_t {
  kAuto = 0,   /**< Invisible until touched; appears right under the thumb. */
  kFaint = 1,  /**< Always visible faintly in the left zone. */
  kFixed = 2,  /**< Always visible at its layout anchor position. */
};

enum class GameplayContext : uint8_t {
  kDefault = 0,
  kAirborne,
  kCombat,
  kWall,
  kWallCombat,
  kInteraction,
  kAllies,
  kQte,
  kStory,
  kCount,
};

/** A rectangle of the window, as fractions; empty unless x1 > x0 and y1 > y0. */
struct Zone {
  float x0 = 0.0f;
  float y0 = 0.0f;
  float x1 = 0.0f;
  float y1 = 0.0f;

  bool Empty() const { return x1 <= x0 || y1 <= y0; }
  bool Contains(float x, float y) const { return x >= x0 && x < x1 && y >= y0 && y < y1; }
};

struct Control {
  std::string id;        /**< Stable name, key in layout JSON. */
  std::string label;     /**< Human name (editor / diagnostics only; no button captions). */
  ControlKind kind = ControlKind::kButton;
  uint16_t button = 0;   /**< PadButton bits, for kButton. */
  float x = 0.5f;        /**< Center, fraction of window width. */
  float y = 0.5f;        /**< Center, fraction of window height. */
  float radius = 0.06f;  /**< Fraction of min(width, height). */
  float opacity = 1.0f;  /**< Per-button opacity multiplier [0.1, 1.0]. */
  bool visible = true;
  std::string sprite;    /**< Default icon sprite name in wos_touch_atlas. */
  bool floating = false; /**< Sticks: appears where the finger lands inside zone. */
  Zone zone;             /**< Touch zone for floating sticks. */

  bool IsStick() const { return kind == ControlKind::kLeftStick || kind == ControlKind::kRightStick; }
};

inline constexpr int kCurrentLayoutVersion = 7;

struct HudWidgetLayout {
  float x = 0.5f;      /**< Normalized center X [0.05, 0.95]. */
  float y = 0.5f;      /**< Normalized center Y [0.05, 0.95]. */
  float scale = 1.0f;  /**< Scale multiplier [0.60, 1.50]. */
};

struct Layout {
  int version = kCurrentLayoutVersion;
  std::vector<Control> controls;
  float opacity = 0.85f;  /**< Global opacity [0.05, 1.0]. */
  float scale = 1.0f;     /**< Global radius multiplier [0.5, 2.0]. */
  bool labels = false;    /**< No text captions under gameplay buttons by default. */
  bool left_handed = false;
  // Customizable in-game HUD widget positions/scales (new mobile-friendly defaults):
  HudWidgetLayout hud_minimap{0.090f, 0.165f, 0.90f};   /**< Top-Left (clear of left thumb). */
  HudWidgetLayout hud_health{0.795f, 0.870f, 1.00f};    /**< Native Xbox 360 bottom-right (keeps portrait + health on-screen). */
  HudWidgetLayout hud_boss_bar{0.500f, 0.085f, 1.00f};  /**< Top-Center (clear of Health & FPS). */
  HudWidgetLayout hud_fps{0.580f, 0.085f, 0.92f};       /**< Clears < Tab, PAUSE MENU, Back & Banner. */

  const Control* Find(std::string_view id) const;
  Control* Find(std::string_view id);
};

/** Official Web of Shadows v7 tight curved thumb-arc layout (clears Combo, Meter & Portrait). */
Layout DefaultLayout();

/** Mirrors all interactive control centers and floating stick zones horizontally (x -> 1 - x). */
void MirrorLayout(Layout& layout);

/** Snaps a normalized coordinate to the nearest grid increment when step > 0. */
float SnapCoord(float value, float step = 0.02f);

/** Parses StickMode string ("auto", "faint", "fixed"). */
StickMode ParseStickMode(std::string_view text);
const char* StickModeName(StickMode mode);
const char* GameplayContextName(GameplayContext ctx);

/** Compact JSON, one control per line. */
std::string LayoutToJson(const Layout& layout);

/**
 * Parses the JSON LayoutToJson writes. Migrates v0..v6 cleanly to v7 while preserving global
 * opacity/scale and removing any legacy right stick.
 */
std::optional<Layout> LayoutFromJson(std::string_view text);

}  // namespace wos::touch
