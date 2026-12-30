#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// Decodes the authentic Web of Shadows UI assets out of the game's own data:
//
//   game/packs/GAME.XEPACK   (NCH\0 + LZO1X blocks) -> amalga resource stream
//     resource type 25       (PCAP/APKF archive, the "GAME" pack, ~2200 files)
//       <name>.TEX           (footer-style fetch constant + Xenos-tiled DXT data)
//       <name>.FONT          (bitmap font: metric records + atlas UV rects)
//
// Nothing here touches ImGui or the SDK, so the decoding can be exercised on its own; the ImGui
// side lives in wos/ui_assets*. See docs/RE_PACK_FORMAT.md for the byte-level notes.

namespace wos::pack {

struct Texture {
  int width = 0;
  int height = 0;
  std::vector<uint8_t> rgba;  // width * height * 4, straight (non-premultiplied) RGBA8

  bool valid() const {
    return width > 0 && height > 0 &&
           rgba.size() == static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
  }
};

/** One cell of the game's bitmap UI font, in atlas pixels. */
struct Glyph {
  float x = 0.0f;        // ink rectangle inside the atlas
  float y = 0.0f;
  float w = 0.0f;
  float h = 0.0f;
  float y_offset = 0.0f; // distance from the text row's top to the ink's top
  float advance = 0.0f;  // pen advance
};

struct Font {
  std::string atlas;            // the texture holding the glyph bitmaps
  float line_height = 49.0f;    // atlas rows between baselines
  float top = 0.0f;             // atlas y of the text row's top
  float baseline = 42.0f;       // atlas y of the baseline
  std::vector<Glyph> glyphs;    // glyphs[i] is the character U+0020 + i

  /** The cell for `cp`, or null when the font has no such character. */
  const Glyph* Find(char32_t cp) const {
    if (cp < 0x20) {
      return nullptr;
    }
    const size_t index = static_cast<size_t>(cp - 0x20);
    if (index >= glyphs.size() || glyphs[index].w <= 0.0f) {
      return nullptr;
    }
    return &glyphs[index];
  }
};

struct Atlas {
  std::unordered_map<std::string, Texture> textures;
  Font font;
  bool has_font = false;
  // The resources the pack did not contain in a form this decoder understands. They are skipped,
  // not fatal: an older pack or a texture stored in another Xenos format still lets the menu draw.
  std::vector<std::string> missing;

  const Texture* Find(std::string_view name) const;
};

/**
 * Reads `game_root/game/packs/GAME.XEPACK` and decodes the menu textures and the bitmap font.
 *
 * `cache_dir` may be empty. When it names a writable directory the decoded atlas is cached there
 * (a single ~1.2 MB file) keyed by the pack's size and modification time, so only the first launch
 * after a game update pays for the 35 MB decompression. Returns null and fills `error` when the
 * pack or a required asset is missing; callers then fall back to their non-authentic styling.
 */
std::shared_ptr<const Atlas> LoadUiAtlas(const std::string& game_root, const std::string& cache_dir,
                                         std::string* error);

/** The texture names the options menu needs; the loader decodes only these. */
extern const char* const kUiTextureNames[];
extern const size_t kUiTextureNameCount;

/** The bitmap font resource the menu is drawn with. */
extern const char kUiFontName[];

/** Raw texture entry located inside a decompressed XEPACK stream (pointers stay valid with stream). */
struct RawTextureEntry {
  std::string name;
  const uint8_t* header = nullptr;
  size_t header_size = 0;
  const uint8_t* data = nullptr;
  size_t data_size = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t format = 0;
  uint32_t pitch = 0;
  bool tiled = false;
  uint32_t endian = 0;
};

/** Decompresses an NCH\0 + LZO1X .XEPACK archive on disk into `out`. */
bool DecompressXepackFile(const std::string& path, std::vector<uint8_t>& out, std::string* error);

/**
 * Scans a decompressed XEPACK stream for all embedded APKF `TEX` entries.
 * Pointers in `out` reference memory inside `stream`.
 */
bool ScanXepackTextures(const std::vector<uint8_t>& stream, std::vector<RawTextureEntry>& out);

}  // namespace wos::pack
