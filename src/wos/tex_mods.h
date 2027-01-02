// Texture & suit mod manager for Spider-Man: Web of Shadows (Android ARM64 port).
//
// Supports dropping any of the following into `<app_root>/mods/` (e.g. /storage/emulated/0/WOB/mods):
//   1. PC `.wosmod` ZIP archives (e.g. "Movielike Spider-Man 3 Suits1.3.wosmod") containing
//      optional `mod.wosmeta` JSON and `**/*.wrap.wrap.tex` / `**/*.wrap.tex` textures.
//   2. Extracted mod folders containing `mod.wosmeta` and/or `*.wrap.wrap.tex` / `*.wrap.tex`
//      or raw Xbox 360 `<16-hex-xxh3>.bin` files.
//   3. Standalone raw Xbox 360 `<16-hex-xxh3>.bin` replacements in `mods/textures/`
//      (and legacy `<state_root>/mods/textures/`).
//
// PC `.mesh` overrides are converted from the PC stride-48 D3D declaration into the Xbox 360
// stride-36 suit vertex format and drawn in place of the stock suit submeshes by the native
// renderer. `.wrap.mat` files are detected alongside `.mesh`. Re-unwrapped `.tex` files in a pack
// whose mesh parsed successfully are enabled for the substituted geometry; if a pack's model
// cannot be parsed, its UV-dependent textures are skipped and reported via ModEntry::skipped_count.
//
// Enable/disable state is persisted in `mods/mods_state.txt` and toggles take effect live in-game
// by bumping Generation() so the native Vulkan renderer evicts and re-uploads affected textures.

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace wos::mods {

enum class PcTexFormat : uint8_t {
  kUnknown = 0,
  kDxt1 = 1,  // BC1
  kDxt3 = 2,  // BC2
  kDxt5 = 3,  // BC3
};

struct PcTextureReplacement {
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t mip_count = 1;
  PcTexFormat format = PcTexFormat::kUnknown;
  uint32_t name_hash = 0;
  std::string name;
  std::string mod_id;
  // Raw linear DXT1/DXT3/DXT5 payload (tightly packed mip chain, starting after PC `PHYS` marker).
  std::vector<uint8_t> pixels;

  uint32_t BytesPerBlock() const noexcept { return format == PcTexFormat::kDxt1 ? 8u : 16u; }
  bool Valid() const noexcept {
    return width > 0 && height > 0 && mip_count >= 1 && format != PcTexFormat::kUnknown &&
           !pixels.empty();
  }
};

// One material group of a converted PC model. Vertices are stored in guest (big-endian Xbox 360)
// stride-36 layout matching the stock suit shader/input layout; indices are triangle-list u32.
struct PcModelPart {
  uint32_t material_hash = 0;
  uint32_t target_slot = 0;  // 0 = tex1 (X360 sub0), 2 = tex2 (X360 sub2)
  uint32_t vertex_count = 0;
  uint32_t index_count = 0;
  uint32_t unmapped_bone_count = 0;
  std::vector<uint16_t> bone_palette;  // target X360 palette bone IDs (slots 0..N-1)
  std::vector<uint8_t> vertices;
  std::vector<uint32_t> indices;
};

struct PcModelReplacement {
  std::string name;
  uint32_t mesh_hash = 0;
  std::string mod_id;
  std::string pack_name;
  uint32_t total_submeshes = 0;
  uint32_t unmapped_bones = 0;
  uint32_t detected_pad = 0;
  std::vector<PcModelPart> parts;  // grouped by material hash

  const PcModelPart* PartForMaterial(uint32_t mat_hash) const noexcept {
    for (const auto& p : parts) {
      if (p.material_hash == mat_hash) return &p;
    }
    return nullptr;
  }

  const PcModelPart* PartForSlot(uint32_t slot) const noexcept {
    for (const auto& p : parts) {
      if (p.target_slot == slot) return &p;
    }
    return nullptr;
  }

  bool Valid() const noexcept {
    return !parts.empty() && parts[0].vertex_count > 0 && !parts[0].indices.empty();
  }
};

struct ModEntry {
  std::string id;           // Filename or folder name inside mods/
  std::string name;         // Display name (from mod.wosmeta or derived from id)
  std::string author;       // From mod.wosmeta
  std::string version;      // From mod.wosmeta
  std::string description;  // From mod.wosmeta
  std::string type;         // e.g. "Model", "Texture", "Raw"
  std::string path;         // Full filesystem path
  bool is_archive = false;
  bool enabled = true;
  uint32_t texture_count = 0;         // Total .tex replacements found inside the mod
  uint32_t matched_count = 0;         // Eligible .tex files matched to X360 fingerprints
  uint32_t skipped_count = 0;         // UV-dependent .tex files skipped due to mesh/material overrides
  uint32_t model_override_count = 0;  // .mesh/.mat entries present in the mod
  uint32_t model_applied_count = 0;   // .mesh files converted to runtime model overrides
};

/**
 * Registers the exact XXH3-64 hash function used by the renderer (e.g. `XXH3_64bits`).
 * Must match the hash function used when looking up live guest textures.
 */
using HashFn = uint64_t (*)(const uint8_t* data, size_t size) noexcept;
void SetHashFunction(HashFn fn) noexcept;

/**
 * Configures the mod manager paths and performs the initial scan & index.
 * Safe to call multiple times (e.g. if called lazily from the renderer or port startup).
 */
void Initialize(const std::filesystem::path& mods_root, const std::filesystem::path& game_root,
                const std::filesystem::path& cache_root,
                const std::filesystem::path& legacy_tex_dir = {});

/** Returns true if Initialize() has been called. */
bool IsInitialized() noexcept;

/** Returns the configured mods root folder (e.g. /storage/emulated/0/WOB/mods). */
std::filesystem::path ModsRoot();

/** Rescans mods_root, reloads mods_state.txt, rebuilds active texture lookup tables, bumps Gen. */
void Rescan();

/** Returns a snapshot of all discovered mods for the in-game MODS Options menu. */
std::vector<ModEntry> ListMods();

/**
 * Enables or disables a mod by its `id`, persists `mods/mods_state.txt`, rebuilds the active
 * replacement lookup table, and bumps Generation() so the renderer refreshes live textures.
 */
bool SetModEnabled(const std::string& mod_id, bool enabled);

/** Monotonic generation counter incremented whenever the active replacement set changes. */
uint64_t Generation() noexcept;

/**
 * Lock-free fast check used by TextureModFor() before hashing guest GPU memory.
 * Returns true if any enabled replacement (PC or raw) could match `base_size` or `total_size`.
 */
bool MightMatchSize(uint32_t base_size, uint32_t total_size) noexcept;

/**
 * Looks up an enabled PC linear DXT replacement matching either the X360 base-level XXH3-64
 * fingerprint or the contiguous base+mips XXH3-64 fingerprint.
 */
std::shared_ptr<const PcTextureReplacement> FindPcReplacement(uint64_t base_hash,
                                                              uint32_t base_size,
                                                              uint64_t full_hash,
                                                              uint32_t total_size);

/**
 * Looks up an enabled raw Xbox 360 `<xxh3>.bin` replacement matching `hash` and `expected_size`.
 */
std::shared_ptr<const std::vector<uint8_t>> FindRawReplacement(uint64_t hash,
                                                               uint32_t expected_size);

/**
 * Helper for tests & diagnostics: parses a PC `.wrap.wrap.tex` / `.wrap.tex` binary buffer into
 * a PcTextureReplacement (returns false if invalid or unsupported format).
 */
bool ParsePcWrapTex(const std::vector<uint8_t>& file_bytes, const std::string& entry_name,
                    const std::string& mod_id, PcTextureReplacement& out);

/**
 * Parses a PC `.mesh` (WRAP archive) and converts its submeshes into the Xbox 360 suit vertex
 * layout (stride 36, guest big-endian storage) grouped by material hash.
 */
bool ParsePcWrapMesh(const std::vector<uint8_t>& file_bytes, const std::string& entry_name,
                     const std::string& mod_id, PcModelReplacement& out);

/**
 * Parses a PC `.mat` (WRAP archive) and extracts its TEX hash list (diagnostics/tests).
 */
bool ParsePcWrapMat(const std::vector<uint8_t>& file_bytes, std::vector<uint32_t>& tex_hashes);

/**
 * Maps a PC skeleton bone ID to its merged Xbox 360 palette slot for known suit meshes
 * (`rvb000` 0x8c78caa6 and `rvbigc000` 0xd18daa59). Returns false if the mesh/bone is unmapped.
 */
bool RemapSuitBoneId(uint32_t mesh_hash, uint32_t mat_hash, uint16_t bone_id,
                     uint8_t& out_slot) noexcept;

/**
 * Returns the active converted suit model matching `mesh_hash` (or prefers rvb000 / first valid
 * model when `mesh_hash == 0`). Returns nullptr when no valid model override is enabled.
 */
std::shared_ptr<const PcModelReplacement> FindActiveModel(uint32_t mesh_hash = 0);

/**
 * Computes the exact XXH3-64 fingerprint used to match Xbox 360 guest textures.
 */
uint64_t HashBytesXXH3(const uint8_t* data, size_t size) noexcept;

/** Returns the expected byte size of a single tightly packed linear mip level for DXT1/3/5. */
uint32_t LinearMipSizeBytes(uint32_t width, uint32_t height, uint32_t bpb) noexcept;

/** Returns the expected total byte size of a linear DXT mip chain. */
uint64_t LinearMipChainSizeBytes(uint32_t width, uint32_t height, uint32_t mip_count,
                                 uint32_t bpb) noexcept;

}  // namespace wos::mods
