// Vector typography for the native menu.
//
// The menu used to draw with the game's own bitmap font: the `i_positec` atlas in GAME.XEPACK is a
// 42-pixel bitmap, so every run was authored for one size and stamped 1:1 — legible on a 720p
// television, visibly blocky on a 1220-pixel-tall phone panel. This module replaces it with the
// bundled Chakra Petch vector face (assets/fonts, SIL Open Font License) rasterised by ImGui's
// dynamic font atlas at the requested size times the overlay's pixel ratio, so a run of menu type
// lands on whole device pixels instead of being magnified from a small bitmap.
//
// The host leaves `ImGuiIO::DisplayFramebufferScale` at 1 while it scales the whole draw list from
// logical units (904x407 here) to the swap chain (2712x1220). ImGui 1.92 derives the font
// rasterisation density from that field, so it is set once at start-up: glyphs are then baked at
// `size * ratio` and the projection shrinks them back by the same ratio, which is exactly 1:1.

#pragma once

#include <imgui.h>

namespace wos::ui {

/** Logical size of the menu's body run; the panel's ratio turns it into the device pixel height. */
inline constexpr float kMenuBodySize = 18.0f;

/** The bundled face, or nullptr when the blob could not be parsed. */
ImFont* MenuFont();

/**
 * Decodes the embedded TrueType face, registers it at `kMenuBodySize`, makes it the default font
 * and sets the rasterisation density the overlay draws with.
 *
 * @param io ImGui IO of the running UI host.
 * @param pixel_ratio Physical pixels per logical unit (the window width over `io.DisplaySize.x`).
 * @return true when the bundled face is in use.
 */
bool LoadMenuFont(ImGuiIO& io, float pixel_ratio);

}  // namespace wos::ui
