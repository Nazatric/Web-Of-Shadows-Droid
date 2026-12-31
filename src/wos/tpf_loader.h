// Drop-in TexMod `.tpf` texture mod loader for Spider-Man: Web of Shadows.
//
// `.tpf` archives are XOR-obfuscated ZIP files (repeating little-endian 0x3FA43FA4) whose
// entries use TexMod's fixed 42-byte ZipCrypto password. The archive's `texmod.def` maps a
// texture's TexMod CRC32 to an image filename; entries missing from it fall back to the
// `<name>_0x<8 hex>.<ext>` filename convention. Supported replacement images are DDS
// (DXT1/2/3/4/5 and uncompressed RGB/RGBA/BGRA), PNG, TGA and BMP, decoded to RGBA8.
//
// This module is deliberately standalone (standard library + zlib only): tex_mods.cpp owns
// scanning/toggle persistence and calls Rebuild() for the sorted `.tpf` list, while the native
// renderer queries FindOverride() with the TexMod CRC32 of the untiled linear mip0 bytes.

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace wos::mods::tpf {

struct DecodedImage {
  uint32_t width = 0;
  uint32_t height = 0;
  std::vector<uint8_t> rgba8;  // RGBA, row-major, tightly packed, no channel swap.
  std::string format;          // "DDS", "PNG", "TGA" or "BMP"

  bool Valid() const noexcept {
    return width > 0 && height > 0 &&
           rgba8.size() == static_cast<size_t>(width) * height * 4u;
  }
};

struct OverrideTexture {
  uint32_t hash = 0;  // TexMod CRC32 of the target texture's linear mip0 bytes.
  uint32_t source_width = 0;
  uint32_t source_height = 0;
  std::string mod_id;
  std::string name;
  std::string format;
  std::shared_ptr<const DecodedImage> image;

  bool Valid() const noexcept { return hash != 0 && image && image->Valid(); }
};

struct ModInfo {
  std::string id;
  std::string name;
  std::string path;
  bool enabled = true;
  uint32_t texture_count = 0;  // unique TexMod hashes referenced by the archive
  uint32_t matched_count = 0;  // unique hashes that decoded to a valid RGBA8 image
  uint32_t skipped_count = 0;  // unique hashes whose entry failed to decode
};

struct Summary {
  uint32_t loaded_mods = 0;
  uint32_t active_overrides = 0;
  uint32_t applied = 0;
};

struct ParsedArchive {
  std::vector<std::shared_ptr<OverrideTexture>> textures;  // unique hashes, load order
  std::vector<std::string> warnings;
  uint32_t unique_texture_count = 0;
};

// TexMod CRC32: reflected polynomial 0xEDB88320, initial value 0xFFFFFFFF, NO final XOR.
uint32_t Crc32TexMod(const uint8_t* data, size_t size) noexcept;
uint32_t Crc32TexModUpdate(uint32_t crc, const uint8_t* data, size_t size) noexcept;
uint32_t Crc32TexModRows(const uint8_t* data, size_t row_bytes, uint32_t rows,
                         size_t row_pitch) noexcept;

// Decodes a replacement image (DDS/PNG/TGA/BMP) into RGBA8. On failure returns false, sets
// `error`, and leaves `out` untouched (caller falls back to the original game texture).
bool DecodeImageBytes(const uint8_t* data, size_t size, const std::string& filename,
                      DecodedImage& out, std::string* error = nullptr);
bool DecodeImageBytes(const std::vector<uint8_t>& bytes, const std::string& filename,
                      DecodedImage& out, std::string* error = nullptr);

// Parses a `.tpf` buffer/file. An invalid archive returns false with `error`; individual
// corrupt/unsupported entries add a warning and are skipped (the hash is left unmapped).
// With `decode_images == false` the archive structure and hashes are parsed without inflating
// or decoding images (used for disabled mods).
bool ParseTpfBytes(const std::vector<uint8_t>& file_bytes, const std::string& mod_id,
                   bool decode_images, ParsedArchive& out, std::string* error = nullptr);
bool ParseTpfFile(const std::filesystem::path& path, const std::string& mod_id,
                  bool decode_images, ParsedArchive& out, std::string* error = nullptr);

// Rebuilds the process-wide active override table from the given `.tpf` filenames, in load
// order (later entries replace earlier ones for the same TexMod hash). Mods are enabled unless
// `enabled_overrides` maps their id to false. Outputs one ModInfo per input id, in order.
void Rebuild(const std::filesystem::path& mods_root,
             const std::vector<std::string>& ordered_tpf_ids,
             const std::unordered_map<std::string, bool>& enabled_overrides,
             std::vector<ModInfo>& out_mods);

// Clears the process-wide override table (used when no `.tpf` files are present).
void Clear();

bool HasActiveOverrides() noexcept;
std::shared_ptr<const OverrideTexture> FindOverride(uint32_t hash);
Summary GetSummary();
void MarkApplied() noexcept;

}  // namespace wos::mods::tpf
