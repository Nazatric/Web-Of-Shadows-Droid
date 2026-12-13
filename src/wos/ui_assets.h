// The authentic Web of Shadows UI skin for the port's own Options menu.
//
// Everything drawn here comes out of the player's own copy of the game: the textures and the
// bitmap font are decoded from game/packs/GAME.XEPACK by wos/asset_pack and registered with ImGui
// as user textures. No Android view, no system font, no shipped artwork.
//
// See docs/RE_PACK_FORMAT.md for the container and TEX/FONT layouts.

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <imgui.h>

struct ImDrawList;

namespace wos::pack {
struct Atlas;
}  // namespace wos::pack

namespace wos::ui {

/** Which edge of `pos` a text run is anchored to. */
enum class TextAlign : uint8_t {
  kLeft = 0,
  kCenter = 1,
  kRight = 2,
};

/** One decoded game texture, registered with ImGui as a user texture. */
struct SkinTexture {
  ImTextureRef ref;
  int width = 0;
  int height = 0;

  bool valid() const { return width > 0 && height > 0; }
};

/**
 * The decoded UI resources plus the drawing helpers the menu is built from.
 *
 * A single instance exists per process (`Global()`), created on the UI thread when the menu first
 * opens. The ImGui textures are released in `ResetGlobal()`, which the touch overlay calls from its
 * destructor while the ImGui context is still alive.
 */
class Skin {
 public:
  Skin() = default;
  ~Skin();
  Skin(const Skin&) = delete;
  Skin& operator=(const Skin&) = delete;

  /**
   * Decodes the pack and registers the textures on the first call.
   *
   * True once the skin can draw; a failure is logged once, is not retried, and leaves the caller
   * drawing its plain fallback styling.
   */
  bool Ensure(const std::string& game_root, const std::string& cache_dir);

  bool ready() const { return atlas_ != nullptr; }
  /** True when the bitmap font decoded, so text can be drawn from it. */
  bool has_font() const;

  /**
   * Device pixels per ImGui coordinate, i.e. the ratio ImGui scales its vertex positions by.
   *
   * The overlay draws in a logical coordinate space (`DisplaySize = window / display density`), so
   * one ImGui unit is three device pixels on a phone. Glyph quads are snapped to whole device
   * pixels with this, which is what keeps a 42-pixel atlas glyph a 42-pixel atlas glyph instead of
   * a resampled 46.5-pixel blur.
   */
  void SetPixelRatio(float ratio);
  float PixelRatio() const { return pixel_ratio_; }
  /**
   * The largest text size that is still drawn 1:1 from the atlas, in ImGui units.
   *
   * Anything bigger upscales the glyph bitmaps, so the menu caps its type scale here instead of
   * magnifying a 720p-era font over a 1440p panel.
   */
  float CrispSize() const;

  /** The texture, or an invalid one when the pack lacks it. */
  const SkinTexture& Texture(std::string_view name) const;

  // --- Bitmap font -------------------------------------------------------------------------
  // `size` is the distance from the text row's top to the baseline, i.e. roughly the cap height in
  // pixels. The row the font reserves is a little taller: use LineHeight().

  float LineHeight(float size) const;
  float TextWidth(std::string_view text, float size) const;
  void Text(ImDrawList& dl, ImVec2 pos, std::string_view text, float size, ImU32 color) const;
  /** Draws `text` with its left/centre/right edge on pos.x and its row top on pos.y. */
  void TextAligned(ImDrawList& dl, ImVec2 pos, std::string_view text, float size, ImU32 color,
                   TextAlign align) const;

  // --- Textures ----------------------------------------------------------------------------

  /** Stretches the whole texture over the rect. */
  void Image(ImDrawList& dl, std::string_view name, ImVec2 p0, ImVec2 p1, ImU32 tint) const;
  /** Draws one sub-rectangle of the texture (sprite sheets: buttons, arrows, sticks). */
  void ImageUv(ImDrawList& dl, std::string_view name, ImVec2 p0, ImVec2 p1, ImVec2 uv0, ImVec2 uv1,
               ImU32 tint) const;
  /** Repeats the texture across the rect at `tile` pixels tall, clipped to the rect. */
  void ImageTiled(ImDrawList& dl, std::string_view name, ImVec2 p0, ImVec2 p1, float tile,
                  ImU32 tint) const;

 private:
  void Release();

  std::shared_ptr<const pack::Atlas> atlas_;
  std::vector<ImTextureData*> textures_;
  std::unordered_map<std::string, SkinTexture> registered_;
  SkinTexture empty_;
  bool failed_ = false;
  float pixel_ratio_ = 1.0f;
};

/** The process-wide skin. */
Skin& Global();

/** Releases the ImGui textures; call while the ImGui context still exists. */
void ResetGlobal();

// --- Named resources of the shipped pack ----------------------------------------------------

inline constexpr std::string_view kHivePattern = "ui_hud_pattern_hive";  // chain-mail banner fill
inline constexpr std::string_view kWebBackdrop = "spiderbg";             // radial web art
inline constexpr std::string_view kTitleWordmark = "ui_shell_legal_title_en";
inline constexpr std::string_view kTitleArt = "ui_shell_loading_murals";
inline constexpr std::string_view kPanelBlack = "ui_shell_panel_black_opa";
inline constexpr std::string_view kFillWhite = "ui_shell_white_opa";
inline constexpr std::string_view kSolidRed = "ui_shell_red";
inline constexpr std::string_view kSolidWhite = "ui_shell_white";
inline constexpr std::string_view kButtonFace = "ui_buttons_flat_1";    // X Y / A B
inline constexpr std::string_view kButtonStick = "ui_buttons_flat_2";   // LS RS / D-pad, arrows
inline constexpr std::string_view kButtonTrigger = "ui_buttons_flat_3"; // LT RT
inline constexpr std::string_view kButtonBumper = "ui_buttons_flat_4";  // LB RB

}  // namespace wos::ui
