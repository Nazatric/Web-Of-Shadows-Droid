#pragma once

#include <cstdint>
#include <span>
#include <string_view>

namespace wos::touch {

struct Control;

// The Kenney Mobile Controls sprites (third_party/kenney-mobile-controls), packed into one atlas by
// scripts/touch/make_touch_atlas.py, which also writes the table in kenney_sprites.cpp.
namespace sprites {

struct Sprite {
  std::string_view name;
  uint16_t x = 0;  // Pixel rectangle in the atlas, {0, 0} at the top left.
  uint16_t y = 0;
  uint16_t w = 0;
  uint16_t h = 0;
};

extern const uint32_t kAtlasWidth;
extern const uint32_t kAtlasHeight;

std::span<const Sprite> All();

/** The sprite by name (a file name in the asset folder without ".png"), or null. */
const Sprite* Find(std::string_view name);

/** The atlas as a PNG, embedded by the build (kenney_atlas_png.cpp, generated from kenney_atlas.png). */
std::span<const unsigned char> AtlasPng();

/** The shape drawn for a control: the one its layout names, else one by kind and D-pad bit. */
std::string_view ShapeFor(const Control& control);

/** The knob that goes with a joystick pad: "joystick_circle_pad_d" -> "joystick_circle_nub_a". */
std::string_view NubFor(std::string_view pad);

/** The knob's highlight: "joystick_circle_pad_d" -> "joystick_circle_nub_highlight", or empty. */
std::string_view NubHighlightFor(std::string_view pad);

/** The gold pressed-state twin of a shape, "<name>_highlight" when the atlas has it, else empty. */
std::string_view HighlightFor(std::string_view name);

/** The glyph drawn over a shape for a label ("A", "RT", "START", ...), or empty when it has none. */
std::string_view GlyphFor(std::string_view label);

/** The glyph's colour, 0xRRGGBB: the Xbox 360 colours for the face buttons, white otherwise. */
uint32_t GlyphColor(std::string_view label);

}  // namespace sprites

}  // namespace wos::touch
