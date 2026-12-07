// Touch control layout for the virtual Xbox 360 pad.
//
// Coordinates are normalized: x and y in [0, 1] of the window, radii in fractions of min(width,
// height). ControlState turns them into pixels for hit testing and the overlay turns them into
// ImGui draw calls. The layout round-trips through JSON (json.h) into the touch.layout setting,
// which is how a player's customizations persist.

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
  kLeftStick,    /**< A thumb stick: the pointer's offset from the center is the axis value. */
  kRightStick,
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
  std::string id;       /**< Stable name, the key the layout JSON uses. */
  std::string label;    /**< Text or glyph drawn on the control. */
  ControlKind kind = ControlKind::kButton;
  uint16_t button = 0;  /**< PadButton bits, for kButton. */
  float x = 0.5f;       /**< Center, fraction of the window width. */
  float y = 0.5f;       /**< Center, fraction of the window height. */
  float radius = 0.05f; /**< Fraction of min(width, height). */
  bool visible = true;
  std::string sprite;   /**< Shape drawn for it, by name in the sprite atlas; empty picks one by kind. */
  bool floating = false; /**< Sticks: the pad appears where the finger lands inside the zone. */
  Zone zone;            /**< Where a floating stick accepts touches; empty: the circle of radius. */

  bool IsStick() const { return kind == ControlKind::kLeftStick || kind == ControlKind::kRightStick; }
};

inline constexpr int kCurrentLayoutVersion = 3;

struct Layout {
  int version = kCurrentLayoutVersion;
  std::vector<Control> controls;
  float opacity = 0.78f;  /**< 0 to 1. */
  float scale = 1.0f;     /**< Multiplies every radius. */
  bool labels = true;     /**< Draw the labels. */

  const Control* Find(std::string_view id) const;
  Control* Find(std::string_view id);
};

/** The layout tuned for a phone held in landscape: sticks low, buttons at the thumbs' reach. */
Layout DefaultLayout();

/** Compact JSON, one control per line. */
std::string LayoutToJson(const Layout& layout);

/**
 * Parses the JSON LayoutToJson writes. Missing controls come from DefaultLayout, ids it does not
 * know are kept as they are written, so a layout saved by another build still loads.
 *
 * @return The layout, or nullopt when the text is not a JSON object.
 */
std::optional<Layout> LayoutFromJson(std::string_view text);

}  // namespace wos::touch
