// gpu/textures.cpp
// Copyright Rien Gupta <rgupta9@scu.edu>
// BSD 3-Clause

#include "gpu/textures.h"
#include "gpu/render_thread.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cstdio>
#include <format>
#include <string>
#include <dirent.h>
#include <sys/stat.h>
#include <xxhash.h>

#include <rex/graphics/pipeline/texture/conversion.h>
#include <rex/graphics/pipeline/texture/info.h>
#include <rex/graphics/pipeline/texture/util.h>
#include <rex/graphics/xenos.h>
#include <functional>

#include "core/logging.h"
#include "core/memory_helpers.h"
#include "gpu/d3d.h"
#include "core/profiling.h"
#include "gpu/device.h"
#include "gpu/gpu_timing.h"

#include "gpu/settings.h"
#include "gpu/surfaces.h"
#include "gpu/format.h"
#include "gpu/bc_decode.h"
#include "gpu/touch_prompt_sheets.h"
#include "wos/tex_mods.h"
#include "wos/tpf_loader.h"

extern "C" const char *prospero_state_root();

extern "C" bool wos_debug_cube_faces();

namespace eot::gpu {

namespace {

namespace xe = rex::graphics::xenos;
namespace tu = rex::graphics::texture_util;
namespace tc = rex::graphics::texture_conversion;
using rex::graphics::FormatInfo;
using rex::graphics::TextureInfo;

struct UnlockTable {
  std::mutex mutex;
  std::unordered_map<u32, u64> seq;
  std::atomic<u64> global{0};
};

UnlockTable &unlocks() {
  static UnlockTable t;
  return t;
}

std::unordered_map<u32, TextureInfo> &infos() {
  static std::unordered_map<u32, TextureInfo> m;
  return m;
}

// WoS port: one storage, two numbers. The game's resolve-target headers carry the
// texture's guest virtual address (0xBCAF1000 in the A0-BF view, 0xFD820000 in the
// E0 view, which sits 0x1000 above its physical page), while the headers it samples
// through carry the physical one (0x1CAF1000, 0x1D821000). Fetch constants are kept
// physical so a resolve and the reads of what it wrote meet on one texture (and a
// header flipping between the two forms is not "changed", throwing away its contents).
u32 PhysicalGpuAddress(u32 a) {
  if (a < 0x20000000u)
    return a;
  return (a & 0x1FFFFFFFu) + (a >= 0xE0000000u ? 0x1000u : 0u);
}

void NormalizeFetchAddresses(u32 fetch[6]) {
  if (const u32 base = fetch[1] & 0xFFFFF000u)
    fetch[1] = PhysicalGpuAddress(base) | (fetch[1] & 0xFFFu);
  if (const u32 mip = fetch[5] & 0xFFFFF000u)
    fetch[5] = PhysicalGpuAddress(mip) | (fetch[5] & 0xFFFu);
}

// WoS port: bumped whenever a texture first becomes a resolve destination; a slot
// sampling resolve memory re-checks for an owner only when this moved.
std::atomic<u64> g_owner_epoch{1};

bool ReadFetch(u32 header_va, u32 out[6]) {
  auto *p = mem::at<be_u32>(header_va + obj::kTextureFetch);
  if (!p)
    return false;
  bool any = false;
  for (u32 i = 0; i < 6; ++i) {
    out[i] = p[i];
    any |= out[i] != 0;
  }
  return any;
}

u32 InfoWidth(const TextureInfo &info) { return info.width_minus_1 + 1; }
u32 InfoHeight(const TextureInfo &info) { return info.height_minus_1 + 1; }
u32 InfoDepth(const TextureInfo &info) { return info.depth_or_array_size_minus_1 + 1; }

bool SynthesizesMips(const TextureInfo &info, const TextureFormatMapping &m) {
  if (info.dimension != xe::DataDimension::k2DOrStacked || InfoDepth(info) > 1 ||
      info.mip_min_level != 0 || info.mip_max_level != 0)
    return false;
  const u32 w = InfoWidth(info), h = InfoHeight(info);
  if (w < 128 || h < 128 || (w & (w - 1)) || (h & (h - 1)))
    return false;
  return m.format == plume::RenderFormat::R8_UNORM || m.format == plume::RenderFormat::R8G8_UNORM ||
         m.format == plume::RenderFormat::R8G8B8A8_UNORM;
}

inline u32 TiledRowOffset(u32 y, u32 width, u32 log2_bpp) {
  const u32 macro = ((y / 32) * (width / 32)) << (log2_bpp + 7);
  const u32 micro = ((y & 6) << 2) << log2_bpp;
  return macro + ((micro & ~0xFu) << 1) + (micro & 0xF) + ((y & 8) << (3 + log2_bpp)) + ((y & 1) << 4);
}

inline u32 TiledColumnOffset(u32 x, u32 y, u32 log2_bpp, u32 base_offset) {
  const u32 macro = (x / 32) << (log2_bpp + 7);
  const u32 micro = (x & 7) << log2_bpp;
  const u32 offset = base_offset + (macro + ((micro & ~0xFu) << 1) + (micro & 0xF));
  return ((offset & ~0x1FFu) << 3) + ((offset & 0x1C0) << 2) + (offset & 0x3F) + ((y & 16) << 7) +
         (((((y & 8) >> 2) + (x >> 3)) & 3) << 6);
}

template <u32 kBpb, xe::Endian kEndian> inline void CopySwapBlockFixed(u8 *out, const u8 *in) {
  if constexpr (kEndian == xe::Endian::k8in16) {
    for (u32 i = 0; i < kBpb; i += 2) {
      u16 v;
      std::memcpy(&v, in + i, 2);
      v = static_cast<u16>((v >> 8) | (v << 8));
      std::memcpy(out + i, &v, 2);
    }
  } else if constexpr (kEndian == xe::Endian::k8in32) {
    for (u32 i = 0; i < kBpb; i += 4) {
      u32 v;
      std::memcpy(&v, in + i, 4);
      v = __builtin_bswap32(v);
      std::memcpy(out + i, &v, 4);
    }
  } else if constexpr (kEndian == xe::Endian::k16in32) {
    for (u32 i = 0; i < kBpb; i += 4) {
      u32 v;
      std::memcpy(&v, in + i, 4);
      v = (v >> 16) | (v << 16);
      std::memcpy(out + i, &v, 4);
    }
  } else {
    std::memcpy(out, in, kBpb);
  }
}

template <u32 kBpb, xe::Endian kEndian>
void UntileFixed(u8 *out, const u8 *in, const tc::UntileInfo &ui) {
  constexpr u32 kLog2Bpp = (kBpb / 4) + ((kBpb / 2) >> (kBpb / 4));
  const u64 out_pitch = u64(ui.output_pitch) * kBpb;
  for (u32 y = 0; y < ui.height; ++y) {
    const u32 gy = ui.offset_y + y;
    const u32 row = TiledRowOffset(gy, ui.input_pitch, kLog2Bpp);
    u8 *dst = out + y * out_pitch;
    for (u32 x = 0; x < ui.width; ++x, dst += kBpb) {
      const u32 block = TiledColumnOffset(ui.offset_x + x, gy, kLog2Bpp, row) >> kLog2Bpp;
      CopySwapBlockFixed<kBpb, kEndian>(dst, in + u64(block) * kBpb);
    }
  }
}

template <u32 kBpb> bool UntileForBpb(u8 *out, const u8 *in, const tc::UntileInfo &ui, xe::Endian endian) {
  switch (endian) {
  case xe::Endian::k8in16:
    if constexpr (kBpb % 2 == 0) {
      UntileFixed<kBpb, xe::Endian::k8in16>(out, in, ui);
      return true;
    }
    return false;
  case xe::Endian::k8in32:
    if constexpr (kBpb % 4 == 0) {
      UntileFixed<kBpb, xe::Endian::k8in32>(out, in, ui);
      return true;
    }
    return false;
  case xe::Endian::k16in32:
    if constexpr (kBpb % 4 == 0) {
      UntileFixed<kBpb, xe::Endian::k16in32>(out, in, ui);
      return true;
    }
    return false;
  default:
    UntileFixed<kBpb, xe::Endian::kNone>(out, in, ui);
    return true;
  }
}

bool UntileFast(u8 *out, const u8 *in, const tc::UntileInfo &ui, u32 bpb, xe::Endian endian) {
  switch (bpb) {
  case 1: return UntileForBpb<1>(out, in, ui, endian);
  case 2: return UntileForBpb<2>(out, in, ui, endian);
  case 4: return UntileForBpb<4>(out, in, ui, endian);
  case 8: return UntileForBpb<8>(out, in, ui, endian);
  case 16: return UntileForBpb<16>(out, in, ui, endian);
  default: return false;
  }
}

void UntileLevel(u8 *out, const u8 *in, const tc::UntileInfo &ui, u32 bpb, xe::Endian endian) {
  static u8 verdict[17][4] = {};
  const u32 e = static_cast<u32>(endian) & 3;
  u8 &state = verdict[std::min(bpb, 16u)][e];
  if (state != 2 && UntileFast(out, in, ui, bpb, endian)) {
    if (state == 1)
      return;
    const u64 pitch = u64(ui.output_pitch) * bpb;
    std::vector<u8> reference(pitch * ui.height + 64 * bpb, 0);
    tc::UntileInfo sdk = ui;
    sdk.copy_callback = [endian](void *o, const void *i, size_t n) { tc::CopySwapBlock(endian, o, i, n); };
    tc::Untile(reference.data(), in, &sdk);
    bool same = true;
    for (u32 y = 0; y < ui.height && same; ++y)
      same = std::memcmp(out + y * pitch, reference.data() + y * pitch, u64(ui.width) * bpb) == 0;
    state = same ? 1 : 2;
    if (same) {
      EOT_DEBUG("[textures] fast untile checked against the SDK's for {}-byte blocks, byte order {}", bpb, e);
    } else {
      EOT_ERROR("[textures] fast untile differs from the SDK's for {}-byte blocks, byte order {}; "
                "using the SDK's",
                bpb, e);
      std::memcpy(out, reference.data(), pitch * ui.height);
    }
    return;
  }
  tc::UntileInfo sdk = ui;
  sdk.copy_callback = [endian](void *o, const void *i, size_t n) { tc::CopySwapBlock(endian, o, i, n); };
  tc::Untile(out, in, &sdk);
}

void SynthesizeMipChain(VideoState &s, HostTexture &host, plume::RenderFormat format,
                        std::vector<u8> &level0, u32 w, u32 h, u64 pitch, u32 bpb) {
  std::vector<u8> prev = std::move(level0), cur;
  for (u32 level = 1; level < host.mipLevels; ++level) {
    const u32 lw = std::max(1u, w >> 1), lh = std::max(1u, h >> 1);
    const u64 lpitch = (u64(lw) * bpb + kTextureRowPitchAlignment - 1) /
                       kTextureRowPitchAlignment * kTextureRowPitchAlignment;
    const u64 bytes = (lpitch * lh + kTexturePlacementAlignment - 1) /
                      kTexturePlacementAlignment * kTexturePlacementAlignment;
    cur.assign(bytes, 0);
    for (u32 y = 0; y < lh; ++y) {
      const u8 *r0 = prev.data() + u64(std::min(2 * y, h - 1)) * pitch;
      const u8 *r1 = prev.data() + u64(std::min(2 * y + 1, h - 1)) * pitch;
      u8 *dst = cur.data() + y * lpitch;
      for (u32 x = 0; x < lw; ++x) {
        const u64 x0 = u64(std::min(2 * x, w - 1)) * bpb, x1 = u64(std::min(2 * x + 1, w - 1)) * bpb;
        for (u32 c = 0; c < bpb; ++c)
          dst[x * bpb + c] = static_cast<u8>(
              (u32(r0[x0 + c]) + r0[x1 + c] + r1[x0 + c] + r1[x1 + c] + 2) >> 2);
      }
    }
    UploadAlloc staging;
    if (!UploadAllocate(bytes, kTexturePlacementAlignment, &staging))
      return;
    std::memcpy(staging.cpu, cur.data(), bytes);
    GpuTimingMark(s, s.command_list, kGpuCatUpload);
    s.command_list->copyTextureRegion(
        plume::RenderTextureCopyLocation::Subresource(host.texture.get(), level, 0),
        plume::RenderTextureCopyLocation::PlacedFootprint(
            staging.buffer, format, lw, lh, 1, static_cast<u32>(lpitch / bpb), staging.offset),
        0, 0, 0);
    prev.swap(cur);
    w = lw;
    h = lh;
    pitch = lpitch;
  }
  host.needsClear = false;
}

bool CreateHostImage(VideoState &s, GuestTexture &t, const TextureInfo &info) {
  HostTexture &host = t.host;
  const TextureFormatMapping m = MapTextureFormat(info.format);
  if (!m.supported) {
    if (!t.uploadFailed) {
      t.uploadFailed = true;
      EOT_WARN("[textures] {:#x}: unsupported guest format {} ({}x{}), sampling null", t.va,
               static_cast<u32>(info.format), InfoWidth(info), InfoHeight(info));
    }
    return false;
  }
  const bool depth = info.format == xe::TextureFormat::k_24_8 ||
                     info.format == xe::TextureFormat::k_24_8_FLOAT;

  plume::RenderTextureDesc desc;
  desc.width = InfoWidth(info);
  desc.height = InfoHeight(info);
  const auto &caps = s.device->getCapabilities();
  const bool hw_bc = caps.bcCompression;
  const bool host_block_compressed =
      m.blockCompressed &&
      (hw_bc || bc::IsHardwareCompressedTarget(bc::TranscodeTargetFormat(m.format, caps)));
  if (host_block_compressed) {
    desc.width = (desc.width + 3) & ~3u;
    desc.height = (desc.height + 3) & ~3u;
  }
  desc.depth = 1;
  desc.arraySize = 1;
  desc.committed = false;
  switch (info.dimension) {
  case xe::DataDimension::k3D:
    desc.dimension = plume::RenderTextureDimension::TEXTURE_3D;
    desc.depth = InfoDepth(info);
    host.viewDimension = plume::RenderTextureViewDimension::TEXTURE_3D;
    break;
  case xe::DataDimension::kCube:
    desc.dimension = plume::RenderTextureDimension::TEXTURE_2D;
    desc.arraySize = 6;
    desc.flags = plume::RenderTextureFlag::CUBE;
    host.viewDimension = plume::RenderTextureViewDimension::TEXTURE_CUBE;
    break;
  case xe::DataDimension::k1D:
  case xe::DataDimension::k2DOrStacked:
  default:
    desc.dimension = plume::RenderTextureDimension::TEXTURE_2D;
    host.viewDimension = plume::RenderTextureViewDimension::TEXTURE_2D;
    if (info.is_stacked && InfoDepth(info) > 1)
      desc.arraySize = InfoDepth(info);
    break;
  }
  u32 max_levels = 1;
  for (u32 w = desc.width, h = desc.height; (w > 1 || h > 1) && max_levels < 14; ++max_levels) {
    w = std::max(1u, w >> 1);
    h = std::max(1u, h >> 1);
  }
  t.synthMips = !depth && SynthesizesMips(info, m);
  desc.mipLevels = t.synthMips ? max_levels : std::min(info.mip_max_level + 1u, max_levels);
  if (t.synthMips)
    EOT_DEBUG("[textures] {:#x}: {}x{} fmt {} ships one level; the host carries {}", t.va,
              desc.width, desc.height, static_cast<u32>(info.format), desc.mipLevels);

  if (depth) {
    desc.format = plume::RenderFormat::D32_FLOAT_S8_UINT;
    desc.flags = desc.flags | plume::RenderTextureFlag::DEPTH_TARGET;
    host.isDepth = true;
  } else {
    desc.format = t.gammaSigned && m.srgbFormat != plume::RenderFormat::UNKNOWN ? m.srgbFormat : m.format;
    if (m.blockCompressed && !hw_bc && bc::IsBcFormat(desc.format))
      desc.format = bc::TranscodeTargetFormat(desc.format, caps);
    if (!m.blockCompressed && desc.dimension != plume::RenderTextureDimension::TEXTURE_3D)
      desc.flags = desc.flags | plume::RenderTextureFlag::RENDER_TARGET;
    host.isDepth = false;
  }
  host.format = desc.format;
  host.width = desc.width;
  host.height = desc.height;
  host.depth = desc.depth;
  host.mipLevels = desc.mipLevels;
  host.arraySize = desc.arraySize;
  host.renderable = (desc.flags & plume::RenderTextureFlag::RENDER_TARGET) ||
                    (desc.flags & plume::RenderTextureFlag::DEPTH_TARGET);
  CreateOrRecycleHostTexture(s, host, desc, "guest-texture");
  if (!host.texture) {
    t.uploadFailed = true;
    return false;
  }
  return true;
}

// WoS port: CPU-written textures. Bink writes each video frame straight into its
// planes' memory (no Lock/Unlock the renderer sees), so the first upload - whatever the
// memory held, noise - stayed on screen. A sparse hash of the base level (256 dwords
// spread over it, the first and last pages included) is taken at upload and compared
// once a frame when the texture is sampled; a change re-uploads it.
bool ContentHashEligible(const GuestTexture &t) {
  if (t.resolveOwned || t.host.isDepth || !t.baseAddress || t.width < 16 || t.height < 16)
    return false;
  const TextureFormatMapping m = MapTextureFormat(t.format);
  // WoS port (fix43): block-compressed too. Web of Shadows streams the city's DXT textures in
  // without an Unlock: a texture first uploaded before its data arrived stayed black (the
  // mid-distance buildings drawn as black silhouettes, fix41/42 frames) - EoT only watched
  // uncompressed ones (Bink video). 256 sampled words, once a frame per texture used.
  return m.supported;
}

u64 ContentHash(const GuestTexture &t, const TextureInfo &info) {
  const u32 bytes = std::max<u32>(info.memory.base_size, 4u) & ~3u;
  if (!mem::gpu_readable(t.baseAddress, bytes))
    return 0;
  const u8 *p = mem::gpu<const u8>(t.baseAddress);
  if (!p)
    return 0;
  constexpr u32 kSamples = 256;
  const u32 words = bytes / 4;
  u64 h = 0xcbf29ce484222325ull ^ bytes;
  for (u32 i = 0; i < kSamples; ++i) {
    const u32 w = static_cast<u32>((static_cast<u64>(i) * (words - 1)) / (kSamples - 1));
    u32 v;
    std::memcpy(&v, p + 4 * w, 4);
    h = (h ^ v) * 0x100000001b3ull;
  }
  // WoS port (fix45): the mips too - the city's atlases (1024x2048 DXT, 11 levels) drew black
  // at medium distance: mips uploaded before they were filled were never refreshed when only
  // the base level was watched
  const u32 mip_bytes = info.memory.mip_size & ~3u;
  if (info.memory.mip_address && mip_bytes >= 4 && mem::gpu_readable(info.memory.mip_address, mip_bytes))
    if (const u8 *m = mem::gpu<const u8>(info.memory.mip_address)) {
      const u32 mwords = mip_bytes / 4;
      constexpr u32 kMipSamples = 128;
      for (u32 i = 0; i < kMipSamples; ++i) {
        const u32 w = static_cast<u32>((static_cast<u64>(i) * (mwords - 1)) / (kMipSamples - 1));
        u32 v;
        std::memcpy(&v, m + 4 * w, 4);
        h = (h ^ v) * 0x100000001b3ull;
      }
    }
  return h | 1;  // never 0: 0 means "no hash"
}


// WoS port (fix39): texture mods, as the emulated-GPU builds had them (rexglue patch 0008):
// <state root>/mods/textures/<fingerprint>.bin replaces the texture whose guest data -
// the base level plus the mips when they follow it in the same allocation, tiled and
// big-endian as the console keeps them - hashes (XXH3-64) to <fingerprint>, when the file
// is exactly that size (the PlayStation button prompts). The guest memory is left alone:
// the uploader reads the replacement's bytes instead.
struct TextureMods {
  std::once_flag scanned;
  std::string dir;
  std::unordered_map<u64, std::shared_ptr<const std::vector<u8>>> loaded;
  std::unordered_map<u64, u32> sizes_by_hash;
  std::vector<u32> sizes;
  std::mutex lock;
  u32 near_misses = 0, hits = 0;
};
TextureMods &texture_mods() {
  static TextureMods m;
  std::call_once(m.scanned, [] {
    m.dir = std::string(prospero_state_root()) + "/mods/textures";
    if (DIR *d = opendir(m.dir.c_str())) {
      while (dirent *e = readdir(d)) {
        unsigned long long hash = 0;
        char tail[8] = {};
        if (std::sscanf(e->d_name, "%16llx%7s", &hash, tail) != 2 || std::string(tail) != ".bin")
          continue;
        struct stat st;
        if (stat((m.dir + "/" + e->d_name).c_str(), &st) != 0 || st.st_size <= 0)
          continue;
        m.sizes_by_hash[hash] = static_cast<u32>(st.st_size);
        if (std::find(m.sizes.begin(), m.sizes.end(), u32(st.st_size)) == m.sizes.end())
          m.sizes.push_back(static_cast<u32>(st.st_size));
      }
      closedir(d);
    }
    EOT_INFO("[texmods] {} replacement(s) in {}", m.sizes_by_hash.size(), m.dir);
  });
  return m;
}
std::atomic<int> g_touch_prompt_mode{0};  // 0=Xbox 360, 1=Touch Gameplay, 2=Touch Menus
std::atomic<bool> g_prompt_evict_pending{false};
std::atomic<uint64_t> g_seen_mod_gen{0};
std::atomic<bool> g_mod_evict_pending{false};
std::mutex g_prompt_tex_lock;
std::unordered_set<u32> g_prompt_tex_vas;
std::unordered_set<u32> g_prompt_base_addrs;

void EnsureModHashRegistered() {
  static std::once_flag once;
  std::call_once(once, [] {
    wos::mods::SetHashFunction([](const uint8_t *p, size_t n) noexcept -> uint64_t {
      return XXH3_64bits(p, n);
    });
    const auto mods = wos::mods::ListMods();
    for (const auto &m : mods) {
      const uint32_t eligible = m.texture_count >= m.skipped_count
                                    ? m.texture_count - m.skipped_count
                                    : 0;
      EOT_INFO("[texmods] mod '{}' enabled={} matched={}/{} textures skipped_model={} "
               "(mesh_files={}, models_applied={})",
               m.id, m.enabled ? 1 : 0, m.matched_count, eligible, m.skipped_count,
               m.model_override_count, m.model_applied_count);
    }
    for (uint32_t mh : {0x8c78caa6u, 0xd18daa59u}) {
      if (auto mdl = wos::mods::FindActiveModel(mh)) {
        EOT_INFO("[modelmod] active mesh {:#010x} '{}' pack={} subs={} parts={} pad={} unmapped_bones={}",
                 mdl->mesh_hash, mdl->name, mdl->pack_name, mdl->total_submeshes,
                 mdl->parts.size(), mdl->detected_pad, mdl->unmapped_bones);
      }
    }
    if (wos::mods::tpf::GetSummary().loaded_mods > 0 ||
        wos::mods::tpf::HasActiveOverrides()) {
      const auto ts = wos::mods::tpf::GetSummary();
      EOT_INFO("[tpf] summary: loaded {} .tpf mods, {} active overrides, {} applied",
               ts.loaded_mods, ts.active_overrides, ts.applied);
    }
    // Sync seen_mod_gen AFTER SetHashFunction finishes rebuilding with real XXH3-64 so boot does
    // not immediately trigger a redundant full-cache eviction loop.
    g_seen_mod_gen.store(wos::mods::Generation(), std::memory_order_release);
  });
}

std::shared_ptr<const wos::mods::PcTextureReplacement> PcTextureModFor(
    u32 base, u32 mip_address, u32 base_size, u32 mips_size) {
  if (!base || !base_size)
    return nullptr;
  EnsureModHashRegistered();
  const u32 total_size =
      (mip_address && mip_address == base + base_size) ? (base_size + mips_size) : base_size;
  if (!wos::mods::MightMatchSize(base_size, total_size))
    return nullptr;
  if (!mem::gpu_readable(base, base_size))
    return nullptr;
  const u8 *data = mem::gpu<u8>(base);
  if (!data)
    return nullptr;
  const u64 base_hash = XXH3_64bits(data, base_size);
  u64 full_hash = base_hash;
  if (total_size > base_size && mem::gpu_readable(base, total_size)) {
    full_hash = XXH3_64bits(data, total_size);
  }
  return wos::mods::FindPcReplacement(base_hash, base_size, full_hash, total_size);
}

bool UploadPcModTexture(VideoState &s, GuestTexture &t, const TextureInfo &info,
                        const wos::mods::PcTextureReplacement &pc) {
  if (!pc.Valid())
    return false;
  plume::RenderFormat bc_fmt = plume::RenderFormat::UNKNOWN;
  switch (pc.format) {
    case wos::mods::PcTexFormat::kDxt1:
      bc_fmt = plume::RenderFormat::BC1_UNORM;
      break;
    case wos::mods::PcTexFormat::kDxt3:
      bc_fmt = plume::RenderFormat::BC2_UNORM;
      break;
    case wos::mods::PcTexFormat::kDxt5:
      bc_fmt = plume::RenderFormat::BC3_UNORM;
      break;
    default:
      return false;
  }
  const auto &caps = s.device->getCapabilities();
  const bool use_hw_bc = caps.bcCompression;
  const plume::RenderFormat target_fmt =
      use_hw_bc ? bc_fmt : bc::TranscodeTargetFormat(bc_fmt, caps);
  const bool transcode_to_hw = !use_hw_bc && bc::IsHardwareCompressedTarget(target_fmt);
  const bool decode_to_uncompressed = !use_hw_bc && !transcode_to_hw;

  HostTexture &host = t.host;
  if (!host.texture || host.isDepth || host.renderable || host.width != pc.width ||
      host.height != pc.height || host.mipLevels != pc.mip_count || host.format != target_fmt ||
      host.arraySize != 1 || host.depth != 1) {
    if (host.texture) {
      ParkHostTexture(s, host);
    }
    plume::RenderTextureDesc desc{};
    desc.dimension = plume::RenderTextureDimension::TEXTURE_2D;
    desc.width = pc.width;
    desc.height = pc.height;
    desc.depth = 1;
    desc.arraySize = 1;
    desc.mipLevels = pc.mip_count;
    desc.format = target_fmt;
    host.format = desc.format;
    host.width = desc.width;
    host.height = desc.height;
    host.depth = desc.depth;
    host.mipLevels = desc.mipLevels;
    host.arraySize = desc.arraySize;
    host.isDepth = false;
    host.renderable = false;
    CreateOrRecycleHostTexture(s, host, desc, "pc-texmod");
    if (!host.texture) {
      t.uploadFailed = true;
      return false;
    }
  }

  TransitionLocked(s, host, plume::RenderTextureLayout::COPY_DEST);
  const u32 bpb = pc.BytesPerBlock();
  const u32 out_bpb = transcode_to_hw ? bc::TranscodedBytesPerBlock(target_fmt) : bpb;
  const u32 out_bpp = decode_to_uncompressed ? bc::UncompressedBytesPerPixel(bc_fmt) : out_bpb;
  size_t src_off = 0;
  std::vector<u8> bc_linear;
  for (u32 level = 0; level < pc.mip_count; ++level) {
    const u32 w = std::max(1u, pc.width >> level);
    const u32 h = std::max(1u, pc.height >> level);
    const u32 bw = std::max(1u, (w + 3u) / 4u);
    const u32 bh = std::max(1u, (h + 3u) / 4u);
    const u64 src_pitch = u64(bw) * bpb;
    const u64 src_size = src_pitch * bh;
    if (src_off + src_size > pc.pixels.size())
      break;
    const u64 host_pitch = (src_pitch + kTextureRowPitchAlignment - 1) /
                           kTextureRowPitchAlignment * kTextureRowPitchAlignment;
    const u64 out_pitch =
        transcode_to_hw
            ? (u64(bw) * out_bpb + kTextureRowPitchAlignment - 1) / kTextureRowPitchAlignment *
                  kTextureRowPitchAlignment
            : (decode_to_uncompressed
                   ? (u64(w) * out_bpp + kTextureRowPitchAlignment - 1) /
                         kTextureRowPitchAlignment * kTextureRowPitchAlignment
                   : host_pitch);
    const u64 out_bytes =
        (out_pitch * (decode_to_uncompressed ? h : bh) + kTexturePlacementAlignment - 1) /
        kTexturePlacementAlignment * kTexturePlacementAlignment;

    UploadAlloc staging;
    if (!UploadAllocate(out_bytes, kTexturePlacementAlignment, &staging))
      return false;

    const u8 *src = pc.pixels.data() + src_off;
    if (use_hw_bc) {
      for (u32 y = 0; y < bh; ++y) {
        std::memcpy(staging.cpu + y * host_pitch, src + y * src_pitch, src_pitch);
      }
    } else {
      bc_linear.resize(host_pitch * bh);
      for (u32 y = 0; y < bh; ++y) {
        std::memcpy(bc_linear.data() + y * host_pitch, src + y * src_pitch, src_pitch);
      }
      if (transcode_to_hw) {
        bc::TranscodeLinearSlice(bc_fmt, target_fmt, bc_linear.data(), host_pitch, bw, bh,
                                 staging.cpu, out_pitch);
      } else {
        bc::DecodeLinearSlice(bc_fmt, bc_linear.data(), host_pitch, w, h, bw, bh, staging.cpu,
                              out_pitch);
      }
    }

    const u32 row_width_texels =
        transcode_to_hw
            ? static_cast<u32>(out_pitch / out_bpb) * 4u
            : (decode_to_uncompressed ? static_cast<u32>(out_pitch / out_bpp)
                                      : static_cast<u32>(host_pitch / bpb) * 4u);
    const u32 copy_w = use_hw_bc || transcode_to_hw ? std::max(4u, (w + 3u) & ~3u) : w;
    const u32 copy_h = use_hw_bc || transcode_to_hw ? std::max(4u, (h + 3u) & ~3u) : h;
    GpuTimingMark(s, s.command_list, kGpuCatUpload);
    s.command_list->copyTextureRegion(
        plume::RenderTextureCopyLocation::Subresource(host.texture.get(), level, 0),
        plume::RenderTextureCopyLocation::PlacedFootprint(staging.buffer, target_fmt, copy_w,
                                                          copy_h, 1, row_width_texels,
                                                          staging.offset),
        0, 0, 0);
    src_off += static_cast<size_t>(src_size);
  }

  t.uploaded = true;
  host.needsClear = false;
  static std::atomic<u32> pc_mod_logs{0};
  if (pc_mod_logs.fetch_add(1, std::memory_order_relaxed) < 64) {
    EOT_INFO("[texmods] PC mod '{}' replaced '{}' ({}x{} -> {}x{} mips={} fmt={})",
             pc.mod_id, pc.name, InfoWidth(info), InfoHeight(info), pc.width, pc.height,
             pc.mip_count, static_cast<u32>(target_fmt));
  }
  return true;
}

// Drop-in TexMod `.tpf` replacements. The hash key is computed from the same untiled,
// endian-swapped, tightly packed linear mip0 bytes a PC texture surface would contain.
bool ComputeTexModCrcForGuest(const TextureInfo &info, const tu::TextureGuestLayout &layout,
                              const FormatInfo *fi, u32 width, u32 height, u32 bpb,
                              uint32_t &out_crc) {
  if (!fi || !fi->block_width || !fi->block_height || !bpb || !info.memory.base_address ||
      layout.base.row_pitch_bytes == 0 || layout.base.level_data_extent_bytes == 0)
    return false;
  if (!mem::gpu_readable(info.memory.base_address, layout.base.level_data_extent_bytes))
    return false;
  const u8 *src_base = mem::gpu<u8>(info.memory.base_address);
  if (!src_base) return false;
  const u32 bw = (width + fi->block_width - 1) / fi->block_width;
  const u32 bh = (height + fi->block_height - 1) / fi->block_height;
  if (!bw || !bh) return false;
  const u64 row_bytes = u64(bw) * bpb;
  const u64 total = row_bytes * bh;
  if (total == 0 || total > (128ull << 20)) return false;
  std::vector<u8> linear(static_cast<size_t>(total));
  const u32 guest_pitch_blocks = layout.base.row_pitch_bytes / bpb;
  if (guest_pitch_blocks == 0) return false;
  if (info.is_tiled) {
    tc::UntileInfo ui{};
    ui.width = bw;
    ui.height = bh;
    ui.input_pitch = guest_pitch_blocks;
    ui.output_pitch = bw;
    ui.input_format_info = fi;
    ui.output_format_info = fi;
    UntileLevel(linear.data(), src_base, ui, bpb, info.endianness);
  } else {
    for (u32 y = 0; y < bh; ++y) {
      const u8 *row = src_base + u64(y) * layout.base.row_pitch_bytes;
      tc::CopySwapBlock(info.endianness, linear.data() + u64(y) * row_bytes, row, row_bytes);
    }
  }
  out_crc = wos::mods::tpf::Crc32TexMod(linear.data(), linear.size());
  return out_crc != 0;
}

struct RgbaLevel {
  u32 width = 0;
  u32 height = 0;
  std::vector<u8> pixels;
};

std::vector<u8> ResizeRgba(const std::vector<u8> &src, u32 sw, u32 sh, u32 dw, u32 dh) {
  std::vector<u8> out(static_cast<size_t>(dw) * dh * 4u, 0);
  if (sw == dw && sh == dh) {
    out = src;
    return out;
  }
  if (dw <= sw && dh <= sh) {
    for (u32 dy = 0; dy < dh; ++dy) {
      const u32 sy0 = static_cast<u32>(u64(dy) * sh / dh);
      const u32 sy1 = std::max(sy0 + 1u, static_cast<u32>(u64(dy + 1) * sh / dh));
      for (u32 dx = 0; dx < dw; ++dx) {
        const u32 sx0 = static_cast<u32>(u64(dx) * sw / dw);
        const u32 sx1 = std::max(sx0 + 1u, static_cast<u32>(u64(dx + 1) * sw / dw));
        u64 sum[4] = {0, 0, 0, 0};
        u64 count = 0;
        for (u32 sy = sy0; sy < std::min(sy1, sh); ++sy) {
          for (u32 sx = sx0; sx < std::min(sx1, sw); ++sx) {
            const u8 *p = src.data() + (static_cast<size_t>(sy) * sw + sx) * 4u;
            sum[0] += p[0];
            sum[1] += p[1];
            sum[2] += p[2];
            sum[3] += p[3];
            ++count;
          }
        }
        u8 *d = out.data() + (static_cast<size_t>(dy) * dw + dx) * 4u;
        if (count) {
          for (int c = 0; c < 4; ++c)
            d[c] = static_cast<u8>((sum[c] + count / 2) / count);
        }
      }
    }
    return out;
  }
  for (u32 dy = 0; dy < dh; ++dy) {
    const f32 fy = std::clamp(((static_cast<f32>(dy) + 0.5f) * sh / dh) - 0.5f, 0.0f,
                              static_cast<f32>(sh - 1u));
    const u32 y0 = static_cast<u32>(fy);
    const u32 y1 = std::min(y0 + 1u, sh - 1u);
    const f32 wy = fy - static_cast<f32>(y0);
    for (u32 dx = 0; dx < dw; ++dx) {
      const f32 fx = std::clamp(((static_cast<f32>(dx) + 0.5f) * sw / dw) - 0.5f, 0.0f,
                                static_cast<f32>(sw - 1u));
      const u32 x0 = static_cast<u32>(fx);
      const u32 x1 = std::min(x0 + 1u, sw - 1u);
      const f32 wx = fx - static_cast<f32>(x0);
      const u8 *p00 = src.data() + (static_cast<size_t>(y0) * sw + x0) * 4u;
      const u8 *p10 = src.data() + (static_cast<size_t>(y0) * sw + x1) * 4u;
      const u8 *p01 = src.data() + (static_cast<size_t>(y1) * sw + x0) * 4u;
      const u8 *p11 = src.data() + (static_cast<size_t>(y1) * sw + x1) * 4u;
      u8 *d = out.data() + (static_cast<size_t>(dy) * dw + dx) * 4u;
      for (int c = 0; c < 4; ++c) {
        const f32 top = p00[c] + (p10[c] - p00[c]) * wx;
        const f32 bot = p01[c] + (p11[c] - p01[c]) * wx;
        d[c] = static_cast<u8>(std::clamp(top + (bot - top) * wy + 0.5f, 0.0f, 255.0f));
      }
    }
  }
  return out;
}

std::vector<RgbaLevel> BuildTpfMipChain(const wos::mods::tpf::DecodedImage &image, u32 target_w,
                                        u32 target_h) {
  std::vector<RgbaLevel> levels;
  levels.push_back({target_w, target_h,
                    ResizeRgba(image.rgba8, image.width, image.height, target_w, target_h)});
  while (levels.size() < 14) {
    const RgbaLevel &prev = levels.back();
    if (prev.width == 1 && prev.height == 1) break;
    RgbaLevel next;
    next.width = std::max(1u, prev.width >> 1);
    next.height = std::max(1u, prev.height >> 1);
    next.pixels.assign(static_cast<size_t>(next.width) * next.height * 4u, 0);
    for (u32 y = 0; y < next.height; ++y) {
      const u32 sy0 = std::min(2u * y, prev.height - 1u);
      const u32 sy1 = std::min(2u * y + 1u, prev.height - 1u);
      for (u32 x = 0; x < next.width; ++x) {
        const u32 sx0 = std::min(2u * x, prev.width - 1u);
        const u32 sx1 = std::min(2u * x + 1u, prev.width - 1u);
        const u8 *p00 = prev.pixels.data() + (static_cast<size_t>(sy0) * prev.width + sx0) * 4u;
        const u8 *p10 = prev.pixels.data() + (static_cast<size_t>(sy0) * prev.width + sx1) * 4u;
        const u8 *p01 = prev.pixels.data() + (static_cast<size_t>(sy1) * prev.width + sx0) * 4u;
        const u8 *p11 = prev.pixels.data() + (static_cast<size_t>(sy1) * prev.width + sx1) * 4u;
        u8 *d = next.pixels.data() + (static_cast<size_t>(y) * next.width + x) * 4u;
        for (int c = 0; c < 4; ++c)
          d[c] = static_cast<u8>((p00[c] + p10[c] + p01[c] + p11[c] + 2u) >> 2);
      }
    }
    levels.push_back(std::move(next));
  }
  return levels;
}

bool UploadTpfModTexture(VideoState &s, GuestTexture &t, const TextureInfo &info,
                         const wos::mods::tpf::OverrideTexture &ov) {
  if (!ov.Valid() || !ov.image || !ov.image->Valid()) return false;
  HostTexture &host = t.host;
  if (!host.texture || host.isDepth || host.renderable) return false;
  const u32 target_w = host.width ? host.width : InfoWidth(info);
  const u32 target_h = host.height ? host.height : InfoHeight(info);
  if (!target_w || !target_h || target_w > 8192 || target_h > 8192) return false;
  std::vector<RgbaLevel> levels = BuildTpfMipChain(*ov.image, target_w, target_h);
  if (levels.empty()) return false;
  const plume::RenderFormat target_fmt =
      t.gammaSigned ? plume::RenderFormat::R8G8B8A8_UNORM_SRGB
                    : plume::RenderFormat::R8G8B8A8_UNORM;
  bool touched = false;
  auto restore_original = [&]() {
    if (host.texture) ParkHostTexture(s, host);
    host = HostTexture{};
    CreateHostImage(s, t, info);
    t.uploadFailed = false;
  };
  if (!host.texture || host.isDepth || host.renderable || host.width != target_w ||
      host.height != target_h || host.mipLevels != levels.size() || host.format != target_fmt ||
      host.arraySize != 1 || host.depth != 1) {
    if (host.texture) ParkHostTexture(s, host);
    plume::RenderTextureDesc desc{};
    desc.dimension = plume::RenderTextureDimension::TEXTURE_2D;
    desc.width = target_w;
    desc.height = target_h;
    desc.depth = 1;
    desc.arraySize = 1;
    desc.mipLevels = static_cast<u32>(levels.size());
    desc.format = target_fmt;
    host.format = desc.format;
    host.width = desc.width;
    host.height = desc.height;
    host.depth = desc.depth;
    host.mipLevels = desc.mipLevels;
    host.arraySize = desc.arraySize;
    host.viewDimension = plume::RenderTextureViewDimension::TEXTURE_2D;
    host.isDepth = false;
    host.renderable = false;
    CreateOrRecycleHostTexture(s, host, desc, "tpf-texmod");
    if (!host.texture) {
      t.uploadFailed = true;
      return false;
    }
    touched = true;
  }
  TransitionLocked(s, host, plume::RenderTextureLayout::COPY_DEST);
  for (u32 level = 0; level < levels.size(); ++level) {
    const RgbaLevel &lv = levels[level];
    const u64 row_bytes = u64(lv.width) * 4u;
    const u64 out_pitch = (row_bytes + kTextureRowPitchAlignment - 1) /
                          kTextureRowPitchAlignment * kTextureRowPitchAlignment;
    const u64 out_bytes = (out_pitch * lv.height + kTexturePlacementAlignment - 1) /
                          kTexturePlacementAlignment * kTexturePlacementAlignment;
    UploadAlloc staging;
    if (!UploadAllocate(out_bytes, kTexturePlacementAlignment, &staging)) {
      if (touched) restore_original();
      return false;
    }
    std::memset(staging.cpu, 0, out_bytes);
    for (u32 y = 0; y < lv.height; ++y) {
      std::memcpy(staging.cpu + y * out_pitch,
                  lv.pixels.data() + static_cast<size_t>(y) * row_bytes, row_bytes);
    }
    GpuTimingMark(s, s.command_list, kGpuCatUpload);
    s.command_list->copyTextureRegion(
        plume::RenderTextureCopyLocation::Subresource(host.texture.get(), level, 0),
        plume::RenderTextureCopyLocation::PlacedFootprint(
            staging.buffer, target_fmt, lv.width, lv.height, 1,
            static_cast<u32>(out_pitch / 4u), staging.offset),
        0, 0, 0);
  }
  t.uploaded = true;
  host.needsClear = false;
  t.storeSwapRB = false;
  wos::mods::tpf::MarkApplied();
  static std::atomic<u32> tpf_logs{0};
  if (tpf_logs.fetch_add(1, std::memory_order_relaxed) < 64) {
    EOT_INFO("[tpf] applied {:08x} '{}' from '{}' ({}x{} {} -> {}x{} mips={} {})",
             ov.hash, ov.name, ov.mod_id, ov.source_width, ov.source_height, ov.format,
             target_w, target_h, levels.size(),
             target_fmt == plume::RenderFormat::R8G8B8A8_UNORM_SRGB ? "sRGB" : "linear");
  }
  return true;
}

// The replacement for a texture about to be uploaded, or null. *bytes = its size.
std::shared_ptr<const std::vector<u8>> TextureModFor(u32 tex_va, u32 base, u32 mip_address,
                                                     u32 base_size, u32 mips_size,
                                                     const TextureInfo &info, u32 *bytes) {
  if (!base || !base_size)
    return nullptr;
  u32 size = base_size;
  if (mip_address && mip_address == base + base_size)
    size += mips_size;
  const bool check_prompt_size = (size == 98304u || size == 81920u);
  TextureMods &m = texture_mods();
  const bool check_disk_size =
      (!m.sizes.empty() && std::find(m.sizes.begin(), m.sizes.end(), size) != m.sizes.end()) ||
      wos::mods::MightMatchSize(size, size);
  if (!check_prompt_size && !check_disk_size)
    return nullptr;
  if (!mem::gpu_readable(base, size))
    return nullptr;
  const u8 *data = mem::gpu<u8>(base);
  if (!data)
    return nullptr;
  const u64 hash = XXH3_64bits(data, size);
  if (check_prompt_size && IsPromptSheetHash(hash)) {
    {
      std::lock_guard lock(g_prompt_tex_lock);
      g_prompt_tex_vas.insert(tex_va);
      g_prompt_base_addrs.insert(base);
    }
    const int prompt_mode = g_touch_prompt_mode.load(std::memory_order_acquire);
    static std::atomic<u32> prompt_logs{0};
    if (prompt_mode > 0) {
      if (const TouchPromptSheet *sheet = FindTouchPromptSheet(hash, size, prompt_mode)) {
        if (prompt_logs.fetch_add(1, std::memory_order_relaxed) < 24) {
          EOT_INFO("[texmods] prompt sheet {:016x} ({}x{} va={:#x} base={:#x} size={}) -> {}",
                   hash, InfoWidth(info), InfoHeight(info), tex_va, base, size,
                   prompt_mode == 2 ? "Touch Menu"
                   : (prompt_mode == 3 ? "Touch Symbiote" : "Touch Gameplay"));
        }
        auto buf = std::make_shared<std::vector<u8>>(sheet->data, sheet->data + sheet->size);
        *bytes = sheet->size;
        return buf;
      }
    }
    if (prompt_logs.fetch_add(1, std::memory_order_relaxed) < 24) {
      EOT_INFO("[texmods] prompt sheet {:016x} ({}x{} va={:#x} base={:#x} size={}) -> Xbox 360",
               hash, InfoWidth(info), InfoHeight(info), tex_va, base, size);
    }
    // Controller mode: fall through to disk mods (if any) or return null for original Xbox 360.
  }
  if (!check_disk_size) {
    if (auto raw = wos::mods::FindRawReplacement(hash, size)) {
      if (m.hits < 64) {
        ++m.hits;
        EOT_INFO("[texmods] replaced {:016x} from WOB/mods ({}x{} fmt {}, {} bytes at {:#x})",
                 hash, InfoWidth(info), InfoHeight(info), static_cast<u32>(info.format), size,
                 base);
      }
      *bytes = size;
      return raw;
    }
    return nullptr;
  }
  std::lock_guard lock(m.lock);
  auto it = m.sizes_by_hash.find(hash);
  if (it == m.sizes_by_hash.end() || it->second != size) {
    if (m.near_misses < 48) {
      ++m.near_misses;
      EOT_INFO("[texmods] {:016x}: {}x{} fmt {} {} at {:#x} ({} bytes, mips {:#x}) - the size of a "
               "replacement, no file for this fingerprint",
               hash, InfoWidth(info), InfoHeight(info), static_cast<u32>(info.format),
               info.is_tiled ? "tiled" : "linear", base, size, mip_address);
    }
    return nullptr;
  }
  auto &slot = m.loaded[hash];
  if (!slot) {
    const std::string path = std::format("{}/{:016x}.bin", m.dir, hash);
    auto buf = std::make_shared<std::vector<u8>>(size);
    FILE *f = std::fopen(path.c_str(), "rb");
    const size_t got = f ? std::fread(buf->data(), 1, size, f) : 0;
    if (f)
      std::fclose(f);
    if (got != size) {
      EOT_WARN("[texmods] {}: read {} of {} bytes; not used", path, got, size);
      m.sizes_by_hash.erase(hash);
      return nullptr;
    }
    slot = std::move(buf);
  }
  if (m.hits < 64) {
    ++m.hits;
    EOT_INFO("[texmods] replaced {:016x} ({}x{} fmt {}, {} bytes at {:#x})", hash, InfoWidth(info),
             InfoHeight(info), static_cast<u32>(info.format), size, base);
  }
  *bytes = size;
  return slot;
}

extern "C" bool wos_texture_slice_check();  // (fix83) wos_recomp.toml

// WoS port (fix83): XXH3 of slice k (of 32) of the base level and of the mip block
static u64 SliceHash(const GuestTexture &t, const TextureInfo &info, u32 k) {
  u64 h = 0x9E3779B97F4A7C15ull * (k + 1);
  auto part = [&](u32 address, u32 size) {
    size &= ~3u;
    if (!address || size < 128 || !mem::gpu_readable(address, size))
      return;
    const u8 *p = mem::gpu<const u8>(address);
    if (!p)
      return;
    const u32 a = static_cast<u32>((u64(size) * k / 32) & ~3ull);
    const u32 b = static_cast<u32>((u64(size) * (k + 1) / 32) & ~3ull);
    if (b > a)
      h ^= XXH3_64bits_withSeed(p + a, b - a, h);
  };
  part(t.baseAddress, std::max<u32>(info.memory.base_size, 4u));
  part(info.memory.mip_address, info.memory.mip_size);
  return h;
}

void UploadFromGuest(VideoState &s, GuestTexture &t, const TextureInfo &info) {
  FlushPendingResolveCopies(s);
  if (ContentHashEligible(t)) {
    t.contentHash = ContentHash(t, info);
    t.contentCheckFrame = s.guest_frames;
    static const bool slices = wos_texture_slice_check();
    t.slicesValid = slices;
    if (slices)
      for (u32 k = 0; k < 32; ++k)
        t.sliceHash[k] = SliceHash(t, info, k);
  }
  t.storeSwapRB = false;
  TextureReleaseBorrower(s, t);
  FlushAliasDependents(s, t);
  t.aliasPending = false;
  t.contentSerial++;
  EOT_CPU_ZONE("texture upload");
  HostTexture &host = t.host;
  if (!host.texture || host.isDepth)
    return;
  PerfScope perf_scope(s.perf.upload_ms);
  s.perf.uploads++;
  if (t.uploaded) {
    s.perf.uploads_refresh++;
  } else if (UploadSeenBefore((u64(info.memory.base_address) << 32) ^ (u64(t.fetch[1]) << 16) ^ t.fetch[2] ^
                              (u64(info.memory.mip_address) << 7))) {
    s.perf.uploads_again++;
    f64 age_ms = 0;
    if (TakeTextureResidentAge(t.va, age_ms))
      s.perf.uploads_again_reloaded++;
  } else {
    s.perf.uploads_new++;
    f64 age_ms = 0;
    const u32 bucket = !TakeTextureResidentAge(t.va, age_ms) ? 4
                       : age_ms < 50.0                       ? 0
                       : age_ms < 250.0                      ? 1
                       : age_ms < 1000.0                     ? 2
                                                             : 3;
    s.perf.upload_lead[bucket]++;
    if (bucket == 4)
      NoteUnannouncedUpload(InfoWidth(info), InfoHeight(info), static_cast<u32>(info.format), info.is_tiled);
  }
  const TextureFormatMapping m = MapTextureFormat(info.format);
  if (m.convert) {
    if (!t.uploadFailed) {
      t.uploadFailed = true;
      EOT_WARN("[textures] {:#x}: guest format {} needs a texel conversion the uploader "
               "lacks yet; sampling whatever is there",
               t.va, static_cast<u32>(info.format));
    }
    return;
  }
  xe::TextureFetch fetch;
  std::memcpy(&fetch, t.fetch, sizeof(fetch));
  const FormatInfo *fi = info.GetFormatInfo();
  const u32 bpb = fi->GetBytesPerBlock();
  const u32 slices = host.arraySize > 1 ? host.arraySize : host.depth;
  const bool is_3d = info.dimension == xe::DataDimension::k3D;
  const bool has_base = info.memory.base_address != 0;
  const u32 width = InfoWidth(info), height = InfoHeight(info), depth = InfoDepth(info);
  const bool use_hw_bc = s.device->getCapabilities().bcCompression;
  const bool decode_bc = m.blockCompressed && !use_hw_bc && bc::IsBcFormat(m.format);
  const bool transcode_to_hw = decode_bc && bc::IsHardwareCompressedTarget(host.format);
  const bool decode_to_uncompressed = decode_bc && !transcode_to_hw;
  const bool host_block_compressed = m.blockCompressed && !decode_to_uncompressed;
  // WoS port (fix35): GetGuestTextureLayout's mip arrays hold 14 levels (see GetGuestTexture)
  if (std::max({width, height, depth}) > 8192 || info.mip_max_level > 13)
    return;
  const tu::TextureGuestLayout layout = tu::GetGuestTextureLayout(
      info.dimension, fetch.pitch, width, height, is_3d ? depth : slices, info.is_tiled,
      info.format, info.has_packed_mips, has_base, info.mip_max_level);

  if (!is_3d && slices == 1 && has_base && !t.resolveOwned) {
    if (auto pc_mod = PcTextureModFor(info.memory.base_address, info.memory.mip_address,
                                      layout.base.level_data_extent_bytes,
                                      layout.mips_total_extent_bytes)) {
      if (UploadPcModTexture(s, t, info, *pc_mod))
        return;
    }
  }

  // Drop-in .tpf (TexMod) replacements are additive and sit after the existing PC-mod path so
  // unmodified behavior and existing .wosmod priority stay untouched.
  if (!is_3d && slices == 1 && has_base && !t.resolveOwned && !host.renderable &&
      info.mip_min_level == 0 && wos::mods::tpf::HasActiveOverrides()) {
    uint32_t tpf_crc = 0;
    if (ComputeTexModCrcForGuest(info, layout, fi, width, height, bpb, tpf_crc)) {
      if (auto tpf_mod = wos::mods::tpf::FindOverride(tpf_crc)) {
        if (UploadTpfModTexture(s, t, info, *tpf_mod))
          return;
        if (!host.texture)
          return;
      }
    }
  }

  u32 mod_bytes = 0;
  std::shared_ptr<const std::vector<u8>> mod;
  if (!is_3d && slices == 1 && has_base && !t.resolveOwned)
    mod = TextureModFor(t.va, info.memory.base_address, info.memory.mip_address,
                        layout.base.level_data_extent_bytes, layout.mips_total_extent_bytes, info,
                        &mod_bytes);

  TransitionLocked(s, host, plume::RenderTextureLayout::COPY_DEST);
  for (u32 level = info.mip_min_level; level <= info.mip_max_level && level < host.mipLevels;
       ++level) {
    u32 address = 0;
    const tu::TextureGuestLayout::Level *lvl = nullptr;
    u32 x_blocks = 0, y_blocks = 0, z_blocks = 0;
    const bool packed = layout.packed_level != UINT32_MAX && level >= layout.packed_level;
    if (level == 0 && has_base) {
      address = info.memory.base_address;
      lvl = &layout.base;
    } else if (!info.memory.mip_address && layout.packed_level == 0 && has_base) {
      address = info.memory.base_address;
      lvl = &layout.base;
    } else {
      if (!info.memory.mip_address)
        continue;
      const u32 stored = packed ? layout.packed_level : level;
      address = info.memory.mip_address + layout.mip_offsets_bytes[stored];
      lvl = &layout.mips[stored];
    }
    if (packed) {
      tu::GetPackedMipOffset(width, height, is_3d ? depth : 1, info.format, level, x_blocks,
                             y_blocks, z_blocks);
    }
    u32 w = 0, h = 0;
    info.GetMipSize(level, &w, &h);
    if (!address || !w || !h || !lvl->row_pitch_bytes)
      continue;
    if (host_block_compressed) {
      w = std::max(4u, (w + 3) & ~3u);
      h = std::max(4u, (h + 3) & ~3u);
    }
    if (w > std::max(1u, host.width >> level) || h > std::max(1u, host.height >> level)) {
      w = std::max(1u, host.width >> level);
      h = std::max(1u, host.height >> level);
    }
    if (!mem::gpu_readable(address, lvl->level_data_extent_bytes)) {  // WoS port: physical
      u32 n;
      if (DiagShouldLog(0x5EB0 ^ t.va, &n))
        EOT_WARN("[textures] {:#x}: level {} at {:#x} ({} bytes) is not mapped guest memory; "
                 "skipping the upload (x{})",
                 t.va, level, address, lvl->level_data_extent_bytes, n + 1);
      continue;
    }
    const u8 *src_base = mem::gpu<u8>(address);
    // WoS port (fix45): levels uploaded from memory that is still all zero (black)
    if (src_base && lvl->level_data_extent_bytes >= 64) {
      static u32 zero_logged = 0;
      if (zero_logged < 60) {
        const u32 words = lvl->level_data_extent_bytes / 4;
        bool all_zero = true;
        for (u32 i = 0; i < 32 && all_zero; ++i) {
          u32 v;
          std::memcpy(&v, src_base + 4 * ((u64(i) * (words - 1)) / 31), 4);
          all_zero = v == 0;
        }
        if (all_zero) {
          ++zero_logged;
          EOT_WARN("[zero-level] {:#x} {}x{} fmt {} level {} at {:#x} ({} bytes{}): uploading zeros",
                   t.va, width, height, static_cast<u32>(info.format), level, address,
                   lvl->level_data_extent_bytes, packed ? ", packed tail" : "");
        }
      }
    }
    if (mod && address >= info.memory.base_address &&
        u64(address - info.memory.base_address) + lvl->level_data_extent_bytes <= mod_bytes)
      src_base = mod->data() + (address - info.memory.base_address);  // fix39: texture mod
    if (!src_base)
      continue;
    const u32 bw = (w + fi->block_width - 1) / fi->block_width;
    const u32 bh = (h + fi->block_height - 1) / fi->block_height;
    const u32 guest_pitch_blocks = lvl->row_pitch_bytes / bpb;
    const u64 host_pitch = (u64(bw) * bpb + kTextureRowPitchAlignment - 1) /
                           kTextureRowPitchAlignment * kTextureRowPitchAlignment;
    const u64 host_slice_bytes = (host_pitch * bh + kTexturePlacementAlignment - 1) /
                                 kTexturePlacementAlignment * kTexturePlacementAlignment;
    const u64 guest_slice_bytes =
        is_3d ? u64(lvl->z_layer_stride_block_rows) * lvl->row_pitch_bytes
              : lvl->array_layer_stride_bytes;
    const u32 out_bpb = transcode_to_hw ? bc::TranscodedBytesPerBlock(host.format) : bpb;
    const u32 out_bpp = decode_to_uncompressed ? bc::UncompressedBytesPerPixel(m.format) : out_bpb;
    const u64 out_pitch =
        transcode_to_hw
            ? (u64(bw) * out_bpb + kTextureRowPitchAlignment - 1) / kTextureRowPitchAlignment *
                  kTextureRowPitchAlignment
            : (decode_to_uncompressed
                   ? (u64(w) * out_bpp + kTextureRowPitchAlignment - 1) /
                         kTextureRowPitchAlignment * kTextureRowPitchAlignment
                   : host_pitch);
    const u64 out_slice_bytes =
        transcode_to_hw
            ? (out_pitch * bh + kTexturePlacementAlignment - 1) / kTexturePlacementAlignment *
                  kTexturePlacementAlignment
            : (decode_to_uncompressed
                   ? (out_pitch * h + kTexturePlacementAlignment - 1) /
                         kTexturePlacementAlignment * kTexturePlacementAlignment
                   : host_slice_bytes);
    // WoS port: bounded packed-mip-tail upload audit (cube faces / packed textures). Proves
    // which guest offset, block origin and host pitch each packed level uses on device.
    if (packed) {
      static u32 packed_logged = 0;
      if (packed_logged < 48) {
        ++packed_logged;
        EOT_INFO("[packed] {:#x} {}x{} fmt {} level {} stored {} at {:#x} blocks {}/{}/{} "
                 "guest_pitch {} extent {} host_fmt {} host {}x{} host_slice {} out_pitch {} "
                 "out_bpb {} slices {} tiled {}",
                 t.va, width, height, static_cast<u32>(info.format), level,
                 packed ? layout.packed_level : level, address, x_blocks, y_blocks, z_blocks,
                 lvl->row_pitch_bytes, lvl->level_data_extent_bytes,
                 static_cast<u32>(host.format), host.width, host.height, out_slice_bytes,
                 out_pitch, out_bpb, slices, info.is_tiled);
      }
    }
    UploadAlloc staging;
    if (!UploadAllocate(out_slice_bytes * slices, kTexturePlacementAlignment, &staging))
      return;
    std::vector<u8> scratch;
    if (t.synthMips && level == 0 && slices == 1 && host.mipLevels > 1)
      scratch.assign(out_slice_bytes, 0);
    std::vector<u8> bc_linear;
    if (decode_bc)
      bc_linear.resize(host_pitch * bh);
    for (u32 slice = 0; slice < slices; ++slice) {
      u8 *dst = decode_bc ? bc_linear.data()
                          : (scratch.empty() ? staging.cpu + slice * host_slice_bytes : scratch.data());
      const u8 *src = src_base + slice * guest_slice_bytes +
                      (is_3d ? u64(z_blocks) * lvl->row_pitch_bytes * lvl->z_layer_stride_block_rows
                             : 0);
      if (info.is_tiled && is_3d) {
        u32 bpb_log2 = 0;
        while ((1u << bpb_log2) < bpb)
          ++bpb_log2;
        for (u32 y = 0; y < bh; ++y) {
          u8 *dst_row = dst + y * host_pitch;
          for (u32 x = 0; x < bw; ++x) {
            const i32 off = tu::GetTiledOffset3D(
                static_cast<i32>(x + x_blocks), static_cast<i32>(y + y_blocks),
                static_cast<i32>(slice + z_blocks), guest_pitch_blocks,
                lvl->z_layer_stride_block_rows, bpb_log2);
            tc::CopySwapBlock(info.endianness, dst_row + x * bpb, src_base + off, bpb);
          }
        }
      } else if (info.is_tiled) {
        tc::UntileInfo ui{};
        ui.offset_x = x_blocks;
        ui.offset_y = y_blocks;
        ui.width = bw;
        ui.height = bh;
        ui.input_pitch = guest_pitch_blocks;
        ui.output_pitch = static_cast<u32>(host_pitch / bpb);
        ui.input_format_info = fi;
        ui.output_format_info = fi;
        UntileLevel(dst, src, ui, bpb, info.endianness);
      } else {
        const u8 *row = src + u64(y_blocks) * lvl->row_pitch_bytes + u64(x_blocks) * bpb;
        for (u32 y = 0; y < bh; ++y) {
          tc::CopySwapBlock(info.endianness, dst + y * host_pitch, row + y * lvl->row_pitch_bytes,
                            u64(bw) * bpb);
        }
      }
      // WoS port (fix72): diagnostic - wos_debug_cube_faces paints every face of every
      // block-compressed cube map one solid colour (+X red, -X cyan, +Y green, -Y magenta,
      // +Z blue, -Z yellow): which way the facade glass looks up its reflection
      {
        static const bool faces = wos_debug_cube_faces();
        if (faces && info.dimension == xe::DataDimension::kCube && slices == 6 && slice < 6 &&
            m.blockCompressed && (bpb == 8 || bpb == 16)) {
          static const u16 kColor[6] = {0xF800, 0x07FF, 0x07E0, 0xF81F, 0x001F, 0xFFE0};
          u8 block[16] = {};
          u8 *c = block;
          if (bpb == 16) {  // BC2/BC3: alpha half opaque
            block[0] = 0xFF;
            block[1] = 0xFF;
            if (static_cast<u32>(info.format) == 19)  // DXT2/3: explicit alpha nibbles
              std::memset(block, 0xFF, 8);
            c = block + 8;
          }
          c[0] = static_cast<u8>(kColor[slice] & 0xFF);
          c[1] = static_cast<u8>(kColor[slice] >> 8);
          c[2] = c[0];
          c[3] = c[1];
          for (u32 y = 0; y < bh; ++y)
            for (u32 x = 0; x < bw; ++x)
              std::memcpy(dst + y * host_pitch + x * bpb, block, bpb);
        }
      }
      if (transcode_to_hw) {
        u8 *out_dst = scratch.empty() ? staging.cpu + slice * out_slice_bytes : scratch.data();
        bc::TranscodeLinearSlice(m.format, host.format, bc_linear.data(), host_pitch, bw, bh,
                                 out_dst, out_pitch);
      } else if (decode_to_uncompressed) {
        u8 *out_dst = scratch.empty() ? staging.cpu + slice * out_slice_bytes : scratch.data();
        bc::DecodeLinearSlice(m.format, bc_linear.data(), host_pitch, w, h, bw, bh, out_dst,
                              out_pitch);
      }
      if (!scratch.empty())
        std::memcpy(staging.cpu, scratch.data(), out_slice_bytes);
      const u32 row_width_texels =
          transcode_to_hw
              ? static_cast<u32>(out_pitch / out_bpb) * 4u
              : (decode_to_uncompressed
                     ? static_cast<u32>(out_pitch / out_bpp)
                     : static_cast<u32>(host_pitch / bpb) * fi->block_width);
      const plume::RenderFormat copy_fmt = decode_bc ? host.format : m.format;
      GpuTimingMark(s, s.command_list, kGpuCatUpload);
      s.command_list->copyTextureRegion(
          plume::RenderTextureCopyLocation::Subresource(host.texture.get(), level,
                                                        host.arraySize > 1 ? slice : 0),
          plume::RenderTextureCopyLocation::PlacedFootprint(
              staging.buffer, copy_fmt, w, h, 1, row_width_texels,
              staging.offset + slice * out_slice_bytes),
          0, 0, is_3d ? slice : 0);
    }
    s.perf.upload_blocks += u64(bw) * bh * slices;
    if (!scratch.empty()) {
      PerfScope synth_scope(s.perf.upload_synth_ms);
      SynthesizeMipChain(s, host, decode_bc ? host.format : m.format, scratch, w, h, out_pitch,
                         out_bpp);
    }
  }
  t.uploaded = true;
  if (info.mip_min_level == 0 && info.mip_max_level + 1 >= host.mipLevels)
    host.needsClear = false;
}

}

constexpr f64 kTextureIdleSeconds = 30.0;
constexpr f64 kUploadedTextureIdleSeconds = 300.0;
constexpr size_t kTextureCap = 4096;

static bool ReadyToRetire(VideoState &s, const std::shared_ptr<GuestTexture> &slot) {
  if (slot.use_count() > 1)
    SurfacesReleaseMirror(s, *slot);
  if (slot.use_count() > 1 || (!slot->borrower && slot->aliasDependents.empty()))
    return true;
  BeginCommandList(s);
  return s.command_list_open;
}

// WoS port (fix34): textures replaced or evicted stay alive for a few frames. Raw pointers
// to them outlive the map's reference within a frame - the deferred SHADER_READ transitions
// (&texture->host), draw_bound_textures, the slot cache - and the fix32 run died in
// VulkanCommandList::barriers on one (fault.log RIP elf 0x36df7c2) while its 2,000+ texture
// uploads a frame recreated textures constantly.
namespace {
constexpr u32 kGraveFrames = 4;
std::vector<std::shared_ptr<GuestTexture>> g_texture_grave[kGraveFrames];
u32 g_grave_index = 0;
u64 g_grave_total = 0;
}
void BuryGuestTexture(const std::shared_ptr<GuestTexture> &t) {
  if (t) {
    g_texture_grave[g_grave_index].push_back(t);
    ++g_grave_total;
  }
}

void EvictStaleGuestTextures(VideoState &s) {
  EOT_CPU_ZONE("evict guest textures");
  // the oldest frame's graveyard goes now; this frame's evictions join the newest
  g_grave_index = (g_grave_index + 1) % kGraveFrames;
  g_texture_grave[g_grave_index].clear();
  bool evicted = false;
  if (g_prompt_evict_pending.exchange(false, std::memory_order_acq_rel)) {
    std::unordered_set<u32> prompt_vas;
    std::unordered_set<u32> prompt_bases;
    {
      std::lock_guard lock(g_prompt_tex_lock);
      prompt_vas = g_prompt_tex_vas;
      prompt_bases = g_prompt_base_addrs;
    }
    std::unordered_set<const GuestTexture *> prompt_ptrs;
    for (const auto &kv : s.textures) {
      if (!kv.second || kv.second->resolveOwned)
        continue;
      if (prompt_vas.count(kv.first) || prompt_bases.count(kv.second->baseAddress))
        prompt_ptrs.insert(kv.second.get());
    }
    u32 prompt_evicted = 0;
    bool retry_needed = false;
    bool prompt_gen_bumped = false;
    // Flush any deferred SHADER_READ barriers before clearing/parking prompt HostTextures so no
    // entry in s.pending_transitions can ever reference a freshly emptied HostTexture.
    auto flush_pending_transitions = [&]() {
      if (s.pending_transition_count > 0 && s.command_list_open) {
        const u32 n = s.pending_transition_count;
        s.pending_transition_count = 0;
        TransitionManyLocked(s, s.pending_transitions, n);
      } else {
        s.pending_transition_count = 0;
      }
    };
    auto clear_bound_ptr = [&](const GuestTexture *dead) {
      for (GuestTexture *&b : s.draw_bound_textures) {
        if (b == dead)
          b = nullptr;
      }
    };
    for (auto it = s.textures.begin(); it != s.textures.end();) {
      const bool match = it->second && !it->second->resolveOwned &&
                         (prompt_vas.count(it->first) ||
                          prompt_bases.count(it->second->baseAddress) ||
                          prompt_ptrs.count(it->second.get()));
      if (!match) {
        ++it;
        continue;
      }
      // Defer prompt-sheet retirement while any in-flight command buffer may still sample or
      // barrier the texture on async mobile GPUs (observed SIGSEGV on Mali-G720 right after
      // prompt evict cleared 4 in-use textures with retry=0).
      if (it->second->lastUseFrame + kNumFrames > s.guest_frames || !ReadyToRetire(s, it->second)) {
        retry_needed = true;
        ++it;
        continue;
      }
      flush_pending_transitions();
      clear_bound_ptr(it->second.get());
      if (it->second.use_count() == 1) {
        TextureReleaseBorrower(s, *it->second);
        FlushAliasDependents(s, *it->second);
        ParkHostTexture(s, it->second->host);
      }
      BuryGuestTexture(it->second);
      infos().erase(it->first);
      it = s.textures.erase(it);
      s.perf.textures_evicted++;
      prompt_evicted++;
      evicted = true;
      if (!prompt_gen_bumped) {
        s.texture_generation.fetch_add(1, std::memory_order_relaxed);
        prompt_gen_bumped = true;
      }
    }
    if (retry_needed)
      g_prompt_evict_pending.store(true, std::memory_order_release);
    static std::atomic<u32> evict_logs{0};
    if ((prompt_evicted > 0 || retry_needed) && evict_logs.fetch_add(1, std::memory_order_relaxed) < 24) {
      const int pm = g_touch_prompt_mode.load(std::memory_order_acquire);
      EOT_INFO("[texmods] prompt evict: {} texture(s) cleared (retry={}, target={})",
               prompt_evicted, retry_needed ? 1 : 0,
               pm == 2 ? "Touch Menu"
               : (pm == 3 ? "Touch Symbiote" : (pm == 1 ? "Touch Gameplay" : "Xbox 360")));
    }
  }
  // Live texture mod toggle: when the user enables/disables a mod in the MODS Options tab,
  // evict non-renderable textures safely (respecting in-flight frames on async mobile GPUs) so
  // the next draw immediately uploads either the modded or original Xbox 360 texture.
  {
    EnsureModHashRegistered();
    const uint64_t cur_mod_gen = wos::mods::Generation();
    if (cur_mod_gen != g_seen_mod_gen.load(std::memory_order_acquire)) {
      g_seen_mod_gen.store(cur_mod_gen, std::memory_order_release);
      g_mod_evict_pending.store(true, std::memory_order_release);
    }
    if (g_mod_evict_pending.exchange(false, std::memory_order_acq_rel)) {
      bool retry_needed = false;
      u32 mod_evicted = 0;
      auto flush_pending_transitions = [&]() {
        if (s.pending_transition_count > 0 && s.command_list_open) {
          const u32 n = s.pending_transition_count;
          s.pending_transition_count = 0;
          TransitionManyLocked(s, s.pending_transitions, n);
        } else {
          s.pending_transition_count = 0;
        }
      };
      auto clear_bound_ptr = [&](const GuestTexture *dead) {
        for (GuestTexture *&b : s.draw_bound_textures) {
          if (b == dead)
            b = nullptr;
        }
      };
      for (auto it = s.textures.begin(); it != s.textures.end();) {
        if (!it->second || it->second->resolveOwned || it->second->host.renderable ||
            it->second->host.isDepth) {
          ++it;
          continue;
        }
        if (it->second->lastUseFrame + kNumFrames > s.guest_frames ||
            !ReadyToRetire(s, it->second)) {
          retry_needed = true;
          ++it;
          continue;
        }
        flush_pending_transitions();
        clear_bound_ptr(it->second.get());
        if (it->second.use_count() == 1) {
          TextureReleaseBorrower(s, *it->second);
          FlushAliasDependents(s, *it->second);
          ParkHostTexture(s, it->second->host);
        }
        BuryGuestTexture(it->second);
        infos().erase(it->first);
        it = s.textures.erase(it);
        s.perf.textures_evicted++;
        mod_evicted++;
        evicted = true;
      }
      if (mod_evicted > 0) {
        s.texture_generation.fetch_add(1, std::memory_order_relaxed);
      }
      static u32 s_mod_evict_retries = 0;
      if (retry_needed && ++s_mod_evict_retries <= 16u) {
        g_mod_evict_pending.store(true, std::memory_order_release);
      } else {
        s_mod_evict_retries = 0;
      }
      if (mod_evicted > 0 || s_mod_evict_retries == 1u) {
        EOT_INFO("[texmods] mod toggle evict: {} texture(s) cleared (retry={}, gen={})",
                 mod_evicted, retry_needed ? 1 : 0, cur_mod_gen);
        if (wos::mods::tpf::GetSummary().loaded_mods > 0) {
          const auto ts = wos::mods::tpf::GetSummary();
          EOT_INFO("[tpf] summary: loaded {} .tpf mods, {} active overrides, {} applied",
                   ts.loaded_mods, ts.active_overrides, ts.applied);
        }
      }
    }
  }
  {
    static std::vector<u32> released;
    released.clear();
    TakeReleasedTextures(released);
    for (u32 va : released) {
      const auto it = s.textures.find(va);
      if (it == s.textures.end() || !it->second || it->second->resolveOwned || !ReadyToRetire(s, it->second))
        continue;
      if (it->second.use_count() == 1) {
        TextureReleaseBorrower(s, *it->second);
        FlushAliasDependents(s, *it->second);
        ParkHostTexture(s, it->second->host);
      }
      BuryGuestTexture(it->second);
      infos().erase(it->first);
      s.textures.erase(it);
      s.perf.textures_evicted++;
      s.perf.textures_released++;
      evicted = true;
    }
  }
  u64 oldest_kept_frame = 0;
  if (s.textures.size() > kTextureCap) {
    std::vector<u64> frames;
    frames.reserve(s.textures.size());
    for (const auto &kv : s.textures)
      frames.push_back(kv.second ? kv.second->lastUseFrame : 0);
    std::nth_element(frames.begin(), frames.end() - kTextureCap, frames.end());
    oldest_kept_frame = frames[frames.size() - kTextureCap];
  }
  for (auto it = s.textures.begin(); it != s.textures.end();) {
    const std::shared_ptr<GuestTexture> &slot = it->second;
    if (!slot) {
      infos().erase(it->first);
      it = s.textures.erase(it);
      s.perf.textures_evicted++;
      evicted = true;
      continue;
    }
    const f64 idle_seconds = slot->resolveOwned ? kTextureIdleSeconds : kUploadedTextureIdleSeconds;
    if ((FrameAgeSeconds(s, slot->lastUseFrame) < idle_seconds && slot->lastUseFrame >= oldest_kept_frame) ||
        !ReadyToRetire(s, slot)) {
      ++it;
      continue;
    }
    if (slot.use_count() == 1) {
      TextureReleaseBorrower(s, *slot);
      FlushAliasDependents(s, *slot);
      ParkHostTexture(s, slot->host);
    }
    BuryGuestTexture(slot);
    infos().erase(it->first);
    it = s.textures.erase(it);
    s.perf.textures_evicted++;
    evicted = true;
  }
  if (evicted)
    s.texture_generation.fetch_add(1, std::memory_order_relaxed);
  // Non-bindless split heaps have a small fixed capacity (e.g. 192 non-cube + 64 cube on
  // Mali). Keep headroom by retiring least-recently-used idle uploaded textures before the
  // descriptor arrays fill, so live draws and UI atlases can always bind.
  if (!s.device->getCapabilities().descriptorIndexing && s.cube_descriptor_set) {
    const u32 pending = static_cast<u32>(s.descriptor_graveyard[0].size() +
                                         s.descriptor_graveyard[1].size());
    if (s.descriptor_free_list.size() < 40 && pending < 48)
      ReclaimGuestTexturesForDescriptorPressure(s, false, 48);
    if (s.cube_descriptor_free_list.size() < 12 && pending < 48)
      ReclaimGuestTexturesForDescriptorPressure(s, true, 12);
  }
}

u32 ReclaimGuestTexturesForDescriptorPressure(VideoState &s, bool cube_heap, u32 want) {
  if (want == 0 || !s.cube_descriptor_set)
    return 0;
  struct Candidate {
    u64 last_use;
    u32 va;
  };
  std::vector<Candidate> candidates;
  candidates.reserve(s.textures.size());
  const auto &free_list = cube_heap ? s.cube_descriptor_free_list : s.descriptor_free_list;
  const u64 min_age = free_list.empty() ? 1u : kNumFrames;
  for (const auto &kv : s.textures) {
    const auto &slot = kv.second;
    if (!slot || !slot->host.texture || slot->resolveOwned || slot->host.isDepth)
      continue;
    const bool is_cube =
        slot->host.viewDimension == plume::RenderTextureViewDimension::TEXTURE_CUBE;
    if (is_cube != cube_heap)
      continue;
    if (slot->host.descriptorIndex == kInvalidDescriptorIndex &&
        slot->host.stencilDescriptorIndex == kInvalidDescriptorIndex &&
        slot->host.swizzledSrvs.empty())
      continue;
    if (slot->lastUseFrame + min_age > s.guest_frames)
      continue;
    bool bound = false;
    for (GuestTexture *b : s.draw_bound_textures)
      bound = bound || (b == slot.get());
    if (bound)
      continue;
    if (!ReadyToRetire(s, slot))
      continue;
    candidates.push_back({slot->lastUseFrame, kv.first});
  }
  std::sort(candidates.begin(), candidates.end(),
            [](const Candidate &a, const Candidate &b) {
              if (a.last_use != b.last_use)
                return a.last_use < b.last_use;
              return a.va < b.va;
            });
  u32 reclaimed = 0;
  for (const Candidate &c : candidates) {
    if (reclaimed >= want)
      break;
    auto it = s.textures.find(c.va);
    if (it == s.textures.end() || !it->second || it->second->resolveOwned ||
        it->second->lastUseFrame + min_age > s.guest_frames)
      continue;
    auto slot = it->second;
    if (slot.use_count() != 1 || !ReadyToRetire(s, slot))
      continue;
    if (s.pending_transition_count > 0 && s.command_list_open) {
      const u32 n = s.pending_transition_count;
      s.pending_transition_count = 0;
      TransitionManyLocked(s, s.pending_transitions, n);
    } else {
      s.pending_transition_count = 0;
    }
    for (GuestTexture *&b : s.draw_bound_textures) {
      if (b == slot.get())
        b = nullptr;
    }
    TextureReleaseBorrower(s, *slot);
    FlushAliasDependents(s, *slot);
    ParkHostTexture(s, slot->host);
    BuryGuestTexture(slot);
    infos().erase(it->first);
    s.textures.erase(it);
    s.perf.textures_evicted++;
    reclaimed++;
  }
  if (reclaimed > 0) {
    s.texture_generation.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<u32> pressure_logs{0};
    if (pressure_logs.fetch_add(1, std::memory_order_relaxed) < 32) {
      EOT_INFO("[gpu] descriptor pressure evict: reclaimed {} {} texture(s) (free {} / {}, "
               "active {}/{})",
               reclaimed, cube_heap ? "cube" : "non-cube",
               cube_heap ? s.cube_descriptor_free_list.size() : s.descriptor_free_list.size(),
               cube_heap ? s.cube_texture_count : s.bindless_texture_count,
               cube_heap ? s.cube_descriptor_active : s.descriptor_active,
               cube_heap ? s.cube_texture_count : s.bindless_texture_count);
    }
  }
  return reclaimed;
}

void PreloadAnnouncedTextures(VideoState &s, f64 budget_ms) {
  if (!s.command_list_open || budget_ms <= 0.0)
    return;
  const u64 start = PerfNow();
  const f64 ms_per_tick = PerfMsPerTick();
  u32 header = 0;
  while (static_cast<f64>(PerfNow() - start) * ms_per_tick < budget_ms && TakeAnnouncedHeader(header)) {
    if (s.textures.count(header))
      continue;
    GuestTexture *t = GetGuestTexture(s, header);
    if (!t || t->resolveOwned || !t->host.texture || t->host.isDepth)
      continue;
    const u32 before = s.perf.uploads;
    PrepareTextureForSampling(s, *t);
    s.perf.uploads_preloaded += s.perf.uploads - before;
  }
}

void NotifyResourceUnlocked(u32 resource_va) {
  auto &u = unlocks();
  {
    std::lock_guard lock(u.mutex);
    const u64 next = u.global.load(std::memory_order_relaxed) + 1;
    u.seq[resource_va] = next;
    u.global.store(next, std::memory_order_release);
  }
  auto &s = state();
  if (RenderThreadActive()) {
    RenderThreadUnlock(resource_va);
    return;
  }
  std::unique_lock lock(s.mutex, std::try_to_lock);
  if (lock.owns_lock()) {
    NotifyResourceUnlockedLocked(s, resource_va);
  } else {
    s.texture_generation.fetch_add(1, std::memory_order_relaxed);
  }
}

void NotifyResourceUnlockedLocked(VideoState &s, u32 resource_va) {
  const auto texture = s.textures.find(resource_va);
  if (texture != s.textures.end() && texture->second)
    texture->second->bindingGeneration++;
}

u64 ResourceUnlockSeq(u32 resource_va) {
  auto &u = unlocks();
  struct Cached {
    u32 va = 0;
    u64 seq = 0;
    u64 global = ~0ull;
  };
  static thread_local Cached cache[256];
  const u64 global = u.global.load(std::memory_order_acquire);
  Cached &c = cache[((resource_va >> 5) ^ (resource_va >> 13)) & 255];
  if (c.va == resource_va && c.global == global)
    return c.seq;
  u64 seq = 0;
  {
    std::lock_guard lock(u.mutex);
    auto it = u.seq.find(resource_va);
    seq = it == u.seq.end() ? 0 : it->second;
  }
  c = {resource_va, seq, global};
  return seq;
}

namespace {
bool LooksLikeTextureFetch(const u32 *fetch) {
  xe::TextureFetch f;
  std::memcpy(&f, fetch, sizeof(f));
  const auto *fi = FormatInfo::Get(static_cast<u32>(f.format));
  return fi && fi->block_width && fi->GetBytesPerBlock() && fi->block_height &&
         fi->bits_per_pixel &&
         static_cast<u32>(f.dimension) <= static_cast<u32>(xe::DataDimension::kCube);
}
}  // namespace

static bool InResolveMemory(const VideoState &s, const GuestTexture &t);

GuestTexture *GetGuestTexture(VideoState &s, u32 header_va, bool create_host_image,
                              const u32 *fallback_fetch) {
  if (!header_va)
    return nullptr;
  u32 fetch[6];
  const bool have = ReadFetch(header_va, fetch);
  if (have)
    NormalizeFetchAddresses(fetch);
  u32 fallback_norm[6];
  if (fallback_fetch) {
    std::memcpy(fallback_norm, fallback_fetch, sizeof(fallback_norm));
    NormalizeFetchAddresses(fallback_norm);
    fallback_fetch = fallback_norm;
  }
  // The draw's fetch constant is what the GPU samples: it wins whenever it is a texture's.
  // (A header on the stack is gone or stale by replay - and stale stack bytes can still
  // look like a texture: the sixth native run's 0x701ffa60 kept changing size.)
  if (fallback_fetch && LooksLikeTextureFetch(fallback_fetch) &&
      (!have || std::memcmp(fetch, fallback_fetch, sizeof(fetch)) != 0)) {
    std::memcpy(fetch, fallback_fetch, sizeof(fetch));
    u32 n;
    if (DiagShouldLog(0x5E20 ^ header_va, &n))
      EOT_DEBUG("[textures] {:#x}: header gone; using the draw's fetch constant", header_va);
  } else if (!have) {
    return nullptr;
  }
  struct TexL1 {
    u32 va = 0;
    u64 gen = ~0ull;
    GuestTexture *ptr = nullptr;
  };
  static TexL1 l1[64];
  const u64 tex_gen = s.texture_generation.load(std::memory_order_relaxed);
  TexL1 &l1_ent = l1[(header_va >> 4) & 63u];
  std::shared_ptr<GuestTexture> *slot_ptr = nullptr;
  GuestTexture *l1_hit = (l1_ent.va == header_va && l1_ent.gen == tex_gen) ? l1_ent.ptr : nullptr;
  if (!l1_hit) {
    slot_ptr = &s.textures[header_va];
  }
  auto same_storage = [](const u32 *a, const u32 *b) {
    auto fmt = [](u32 d1) {
      const u32 f = d1 & 0x3F;
      return (d1 & ~0x3Fu) | (f == 50 ? 6u : f);
    };
    return (a[0] & ~0x7FFFCu) == (b[0] & ~0x7FFFCu) && fmt(a[1]) == fmt(b[1]) &&
           a[2] == b[2] && (a[5] & 0xFFFFFE00u) == (b[5] & 0xFFFFFE00u);
    // (WoS port: dword 5's low bits are sampler state - border colour, tri clamp,
    // aniso bias - not storage; only dimension, packed mips and the mip address count)
  };
  // WoS port: the texture whose storage this is, as a resolve destination: a real
  // (non-provisional) one first, then the most recently resolved.
  auto find_owner = [&](const GuestTexture *self) -> std::shared_ptr<GuestTexture> {
    std::shared_ptr<GuestTexture> best;
    for (auto &[other_va, other] : s.textures) {
      if (!other || other.get() == self || other_va == header_va ||
          !(other->resolveOwned || other->host.isDepth) || !same_storage(other->fetch, fetch))
        continue;
      if (!best || (best->resolveProvisional && !other->resolveProvisional) ||
          (best->resolveProvisional == other->resolveProvisional &&
           other->lastResolvedFrame > best->lastResolvedFrame))
        best = other;
    }
    return best;
  };
  if (l1_hit && same_storage(l1_hit->fetch, fetch)) {
    if (std::memcmp(l1_hit->fetch, fetch, sizeof(fetch)) != 0)
      std::memcpy(l1_hit->fetch, fetch, sizeof(fetch));
    const u64 epoch = g_owner_epoch.load(std::memory_order_relaxed);
    if (!((!l1_hit->resolveOwned || l1_hit->resolveProvisional) && !l1_hit->host.isDepth &&
          l1_hit->ownerScanEpoch != epoch && InResolveMemory(s, *l1_hit)) &&
        (!create_host_image || l1_hit->host.texture)) {
      return l1_hit;
    }
    slot_ptr = &s.textures[header_va];
  }
  if (!slot_ptr)
    slot_ptr = &s.textures[header_va];
  auto &slot = *slot_ptr;
  if (slot && same_storage(slot->fetch, fetch)) {
    if (std::memcmp(slot->fetch, fetch, sizeof(fetch)) != 0)
      std::memcpy(slot->fetch, fetch, sizeof(fetch));
    // WoS port: a header first seen before anything was resolved into its storage got a
    // texture of its own (uploaded from guest memory, or taken over and cleared); once a
    // resolve destination with the same storage exists, this header reads that instead.
    const u64 epoch = g_owner_epoch.load(std::memory_order_relaxed);
    if ((!slot->resolveOwned || slot->resolveProvisional) && !slot->host.isDepth &&
        slot->ownerScanEpoch != epoch && InResolveMemory(s, *slot)) {
      slot->ownerScanEpoch = epoch;
      if (std::shared_ptr<GuestTexture> owner = find_owner(slot.get());
          owner && !owner->resolveProvisional) {
        u32 n;
        if (DiagShouldLog(0x5EC0 ^ header_va, &n) && n < 4)
          EOT_INFO("[textures] {:#x}: now reads resolve destination {:#x} ({}x{} fmt {} base {:#x})",
                   header_va, owner->va, owner->width, owner->height,
                   static_cast<u32>(owner->format), owner->baseAddress);
        if (slot.use_count() > 1)
          SurfacesReleaseMirror(s, *slot);
        if (slot.use_count() == 1) {
          TextureReleaseBorrower(s, *slot);
          FlushAliasDependents(s, *slot);
          ParkHostTexture(s, slot->host);
        }
        s.texture_generation.fetch_add(1, std::memory_order_relaxed);
        slot = owner;
        l1_ent = {header_va, s.texture_generation.load(std::memory_order_relaxed), slot.get()};
        return slot.get();
      }
    }
    if (create_host_image && !slot->host.texture) {
      const auto info = infos().find(header_va);
      if (info != infos().end() && CreateHostImage(s, *slot, info->second))
        slot->bindingGeneration++;
    }
    l1_ent = {header_va, s.texture_generation.load(std::memory_order_relaxed), slot.get()};
    return slot.get();
  }

  xe::TextureFetch f;
  std::memcpy(&f, fetch, sizeof(f));
  TextureInfo info{};
  // WoS port: TextureInfo::Prepare divides by the format's block size and trusts the
  // dimension (and by its bytes per block, 0 for the 1-bit formats: an all-zero fetch
  // constant is k_1_REVERSE); a fetch constant that is not a texture's (a garbage or stale header -
  // the first native run died in Prepare with SIGFPE on the render thread) is refused
  // here instead.
  {
    // (type is not checked: Web of Shadows samples some textures through fetch constants
    // marked invalid, which the emulated GPU allows - gpu_allow_invalid_fetch_constants)
    const bool valid = LooksLikeTextureFetch(fetch);
    if (!valid) {
      u32 n;
      if (DiagShouldLog(0x5E10 ^ header_va, &n))
        EOT_WARN("[textures] {:#x}: not a texture fetch constant (type {} format {}); skipped",
                 header_va, static_cast<u32>(f.type), static_cast<u32>(f.format));
      // s.textures[header_va] above made an empty slot; every walk of s.textures
      // dereferences its entries (the second native run died in LogPerfLocked's)
      if (!slot)
        s.textures.erase(header_va);
      return nullptr;
    }
  }
  if (!TextureInfo::FromFetchConstant(f, &info)) {
    u32 n;
    if (DiagShouldLog(0x5E00 ^ header_va, &n))
      EOT_WARN("[textures] {:#x}: TextureInfo::Prepare rejected the fetch constant", header_va);
    if (!slot)
      s.textures.erase(header_va);  // WoS port: no empty slot left behind
    return nullptr;
  }
  // WoS port (fix35): a texture larger than 8192 on a side (or 1024 deep) is not one the
  // Xenos samples - a garbage fetch constant (a 1D one has a 24-bit width). rexglue's
  // GetGuestTextureLayout overruns its 14-entry mip arrays for those: the fix34 run died
  // memsetting past the render thread's stack top (backtrace: UploadFromGuest ->
  // GetGuestTextureLayout).
  if (InfoWidth(info) > 8192 || InfoHeight(info) > 8192 || InfoDepth(info) > 1024 ||
      info.mip_max_level > 13 || info.mip_min_level > info.mip_max_level) {
    u32 n;
    if (DiagShouldLog(0x5E30 ^ header_va, &n))
      EOT_WARN("[textures] {:#x}: refusing a {}x{}x{} dim {} fmt {} texture (mips {}..{}) - not "
               "a real texture's fetch constant [{:08x} {:08x} {:08x} {:08x} {:08x} {:08x}]",
               header_va, InfoWidth(info), InfoHeight(info), InfoDepth(info),
               static_cast<u32>(info.dimension), static_cast<u32>(info.format), info.mip_min_level,
               info.mip_max_level, fetch[0], fetch[1], fetch[2], fetch[3], fetch[4], fetch[5]);
    if (!slot)
      s.textures.erase(header_va);
    return nullptr;
  }
  if (slot) {
    u32 n;
    if (DiagShouldLog(0x5EA0 ^ header_va, &n))
      EOT_DEBUG("[textures] {:#x}: header changed ({}x{} fmt {} base {:#x} -> {}x{} fmt {} base "
               "{:#x}), recreating (x{})",
               header_va, slot->width, slot->height, static_cast<u32>(slot->format),
               slot->baseAddress, InfoWidth(info), InfoHeight(info),
               static_cast<u32>(info.format), info.memory.base_address, n + 1);
    if (slot.use_count() > 1)
      SurfacesReleaseMirror(s, *slot);
    if (slot.use_count() == 1) {
      TextureReleaseBorrower(s, *slot);
      FlushAliasDependents(s, *slot);
      ParkHostTexture(s, slot->host);
    }
    s.texture_generation.fetch_add(1, std::memory_order_relaxed);
    BuryGuestTexture(slot);  // WoS port (fix34): raw pointers to it may live this frame
    slot.reset();
    static u64 recreated = 0;
    if (++recreated % 5000 == 1)
      EOT_INFO("[textures] {} textures recreated over their storage so far ({} kept alive "
               "for the frame)", recreated, g_grave_total);
  }
  if (std::shared_ptr<GuestTexture> other = find_owner(nullptr)) {
    u32 n;
    if (DiagShouldLog(0x5EB0 ^ header_va, &n))
      EOT_DEBUG("[textures] {:#x}: aliases {:#x} ({}x{} fmt {} base {:#x})", header_va, other->va,
               other->width, other->height, static_cast<u32>(other->format), other->baseAddress);
    infos()[header_va] = info;
    slot = other;
    return slot.get();
  }
  auto t = std::make_shared<GuestTexture>();
  t->va = header_va;
  std::memcpy(t->fetch, fetch, sizeof(fetch));
  t->format = info.format;
  t->dimension = info.dimension;
  t->width = InfoWidth(info);
  t->height = InfoHeight(info);
  t->depth = InfoDepth(info);
  t->mipLevels = (info.mip_max_level - info.mip_min_level + 1);
  t->tiled = info.is_tiled;
  t->baseAddress = info.memory.base_address;
  t->mipAddress = info.memory.mip_address;
  t->gammaSigned = f.sign_x == xe::TextureSign::kGamma;
  infos()[header_va] = info;
  if (create_host_image)
    CreateHostImage(s, *t, info);
  EOT_DEBUG("[textures] {:#x}: {}x{}x{} mips {}..{} fmt {} {} {} base {:#x} mip {:#x} -> host fmt {}",
            header_va, InfoWidth(info), InfoHeight(info), InfoDepth(info), info.mip_min_level,
            info.mip_max_level, static_cast<u32>(info.format), info.is_tiled ? "tiled" : "linear",
            t->gammaSigned ? "gamma" : "linear-sign", t->baseAddress, t->mipAddress,
            static_cast<u32>(t->host.format));
  slot = std::move(t);
  return slot.get();
}

u32 SamplingSwizzle(const GuestTexture &t, u32 fetch_swizzle) {
  fetch_swizzle &= 0xFFF;
  if (!t.storeSwapRB)
    return fetch_swizzle;
  u32 out = 0;
  for (u32 c = 0; c < 4; ++c) {
    u32 sel = (fetch_swizzle >> (3 * c)) & 7;
    if (sel == 0)
      sel = 2;
    else if (sel == 2)
      sel = 0;
    out |= sel << (3 * c);
  }
  return out;
}

static std::pair<u32, u32> BaseRange(const GuestTexture &t) {
  const auto it = infos().find(t.va);
  if (it == infos().end() || !t.baseAddress)
    return {0, 0};
  return {t.baseAddress, t.baseAddress + std::max<u32>(it->second.memory.base_size, 1)};
}

static bool InResolveMemory(const VideoState &s, const GuestTexture &t) {
  const auto [start, end] = BaseRange(t);
  if (start >= end || s.resolve_ranges.empty())
    return false;
  auto it = s.resolve_ranges.upper_bound(start);
  if (it != s.resolve_ranges.begin() && std::prev(it)->second > start)
    return true;
  return it != s.resolve_ranges.end() && it->first < end;
}

void NoteResolveDestination(VideoState &s, const GuestTexture &t) {
  g_owner_epoch.fetch_add(1, std::memory_order_relaxed);  // WoS port: see GetGuestTexture
  auto [start, end] = BaseRange(t);
  if (start >= end)
    return;
  auto &ranges = s.resolve_ranges;
  auto it = ranges.upper_bound(start);
  if (it != ranges.begin() && std::prev(it)->second >= start)
    --it;
  while (it != ranges.end() && it->first <= end) {
    start = std::min(start, it->first);
    end = std::max(end, it->second);
    it = ranges.erase(it);
  }
  ranges.emplace(start, end);
}

static bool TakeOverAsResolveTarget(VideoState &s, GuestTexture &t) {
  if (t.host.isDepth || !s.command_list_open)
    return false;
  if (t.host.texture && !t.host.renderable) {
    ParkHostTexture(s, t.host);
    t.host = HostTexture{};
    t.bindingGeneration++;
  }
  if (!EnsureResolveMirror(s, t, false) || !t.host.renderable)
    return false;
  for (u32 m = 0; m < t.host.mipLevels; ++m) {
    plume::RenderFramebuffer *fb = GetMipFramebuffer(s, t, m);
    if (!fb)
      continue;
    TransitionLocked(s, t.host, plume::RenderTextureLayout::COLOR_WRITE);
    s.command_list->setFramebuffer(fb);
    s.command_list->clearColor(0, plume::RenderColor(0, 0, 0, 0), nullptr, 0);
  }
  s.bound_framebuffer = nullptr;
  s.bound_pipeline = nullptr;
  s.bound_draw_targets_valid = false;
  t.host.needsClear = false;
  t.resolveOwned = true;
  t.resolveProvisional = true;
  t.uploaded = true;
  s.perf.uploads_skipped++;
  return true;
}

extern "C" bool wos_fix_reused_resolve_memory();  // (fix82) wos_recomp.toml

// WoS port (fix82): a sparse look at a texture's base level - any non-zero word?
static bool GuestBaseHasData(const GuestTexture &t, const TextureInfo &info) {
  const u32 bytes = std::max<u32>(info.memory.base_size, 4u) & ~3u;
  if (!t.baseAddress || !mem::gpu_readable(t.baseAddress, bytes))
    return false;
  const u8 *p = mem::gpu<const u8>(t.baseAddress);
  if (!p)
    return false;
  const u32 words = bytes / 4;
  for (u32 i = 0; i < 64; ++i) {
    u32 v;
    std::memcpy(&v, p + 4 * static_cast<u32>((static_cast<u64>(i) * (words - 1)) / 63), 4);
    if (v)
      return true;
  }
  return false;
}

u32 PrepareTextureForSampling(VideoState &s, GuestTexture &t, u32 swizzle) {
  if (!t.host.texture)
    return kInvalidDescriptorIndex;
  t.lastUseFrame = s.guest_frames;
  swizzle = SamplingSwizzle(t, swizzle);
  const u64 seq = ResourceUnlockSeq(t.va);
  // WoS port (fix82): the black blocks on the roads. Memory the game once resolved into stays
  // "resolve memory" for good (s.resolve_ranges only grows); a texture the game later streams
  // into such memory was taken over as a provisional resolve target - a host image cleared to
  // black that is never uploaded and never content-checked. A provisional texture that no
  // resolve has written: when its guest bytes change after the takeover, it is the game's
  // texture after all - drop the resolve mirror and upload it from guest memory.
  static const bool fix_reuse = wos_fix_reused_resolve_memory();
  if (fix_reuse && t.resolveOwned && t.resolveProvisional && t.contentCheckFrame != s.guest_frames) {
    t.contentCheckFrame = s.guest_frames;
    if (auto it = infos().find(t.va); it != infos().end()) {
      const u64 h = ContentHash(t, it->second);
      if (h && h != t.provisionalHash && GuestBaseHasData(t, it->second)) {
        static u32 logged = 0;
        if (logged++ < 24)
          EOT_INFO("[textures] {:#x} ({}x{} fmt {} base {:#x}): provisional resolve target filled "
                   "by the game - uploading it from guest memory (fix82)",
                   t.va, t.width, t.height, static_cast<u32>(t.format), t.baseAddress);
        ParkHostTexture(s, t.host);
        t.host = HostTexture{};
        t.bindingGeneration++;
        t.resolveOwned = false;
        t.resolveProvisional = false;
        t.uploaded = false;
        t.provisionalHash = 0;
        if (!CreateHostImage(s, t, it->second))
          return kInvalidDescriptorIndex;
        UploadFromGuest(s, t, it->second);
        t.uploadedUnlockSeq = seq;
        t.lastUseFrame = s.guest_frames;
        TransitionLocked(s, t.host, plume::RenderTextureLayout::SHADER_READ);
        return BindTextureSRVSwizzledLocked(s, t.host, swizzle);
      }
    }
  }
  bool stale = !t.uploaded || seq != t.uploadedUnlockSeq;
  // WoS port: bytes changed under an uploaded texture without an Unlock (Bink video)
  if (!stale && t.contentHash && t.contentCheckFrame != s.guest_frames && ContentHashEligible(t)) {
    t.contentCheckFrame = s.guest_frames;
    const auto it = infos().find(t.va);
    // fix83: plus one full slice a frame - a part of the texture rewritten between the sparse
    // hash's sample points (the black blocks on the roads: lightmap regions) is found too
    bool slice_changed = false;
    if (it != infos().end() && t.slicesValid) {
      const u32 k = static_cast<u32>(s.guest_frames & 31);
      slice_changed = SliceHash(t, it->second, k) != t.sliceHash[k];
      if (slice_changed) {
        static u32 logged = 0;
        if (logged++ < 24)
          EOT_INFO("[textures] {:#x} ({}x{} fmt {} base {:#x}): slice {} rewritten under an unchanged "
                   "sparse hash - re-uploading (fix83)",
                   t.va, t.width, t.height, static_cast<u32>(t.format), t.baseAddress, k);
      }
    }
    if (it != infos().end() && (slice_changed || ContentHash(t, it->second) != t.contentHash)) {
      stale = true;
      if (t.contentChanges++ < 3) {
        u32 n;
        if (DiagShouldLog(0x5ED0 ^ t.va, &n) && n == 0)
          EOT_INFO("[textures] {:#x} ({}x{} fmt {} base {:#x}): bytes changed without an Unlock; re-uploading",
                   t.va, t.width, t.height, static_cast<u32>(t.format), t.baseAddress);
      }
    }
  }
  if (stale && t.resolveOwned) {
    u32 n;
    if (seq > t.uploadedUnlockSeq && DiagShouldLog(0x5E80 ^ t.va, &n))
      EOT_DEBUG("[textures] {:#x}: Unlock on a resolve-owned mirror ignored (seq {} -> {})", t.va,
               t.uploadedUnlockSeq, seq);
    t.uploadedUnlockSeq = seq;
  } else if (stale && !t.uploaded && InResolveMemory(s, t) &&
             !(fix_reuse && infos().count(t.va) && GuestBaseHasData(t, infos().find(t.va)->second)) &&
             TakeOverAsResolveTarget(s, t)) {
    // (fix82: not when the game has already put data there - then it is its texture)
    t.uploadedUnlockSeq = seq;
    if (fix_reuse)
      if (auto it = infos().find(t.va); it != infos().end())
        t.provisionalHash = ContentHash(t, it->second);
  } else if (stale) {
    auto it = infos().find(t.va);
    if (it != infos().end()) {
      UploadFromGuest(s, t, it->second);
      t.uploadedUnlockSeq = seq;
    }
  }
  t.lastUseFrame = s.guest_frames;
  TransitionLocked(s, t.host, plume::RenderTextureLayout::SHADER_READ);
  return BindTextureSRVSwizzledLocked(s, t.host, swizzle);
}

bool EnsureResolveMirror(VideoState &s, GuestTexture &t, bool depth_source, float scale,
                         plume::RenderFormat depth_format, float scale_x) {
  const float ky = scale > 0.0f ? scale : RenderScaleFactor();
  const float kx = scale_x > 0.0f ? scale_x : (scale > 0.0f ? scale : RenderScaleFactorX());
  const auto info_it = infos().find(t.va);
  if (info_it == infos().end())
    return false;
  const TextureInfo &info = info_it->second;

  const TextureFormatMapping mapping = MapTextureFormat(t.format);
  const bool texture_is_depth = t.format == xe::TextureFormat::k_24_8 ||
                                t.format == xe::TextureFormat::k_24_8_FLOAT;
  if (!t.host.texture &&
      (t.dimension != xe::DataDimension::k2DOrStacked ||
       (info.is_stacked && InfoDepth(info) > 1) || !mapping.supported ||
       mapping.blockCompressed || depth_source != texture_is_depth)) {
    if (!CreateHostImage(s, t, info))
      return false;
    t.bindingGeneration++;
  }
  // WoS port (fix124): a resolve-owned mirror whose host is missing (a live scale rebuild)
  // or whose size/format no longer matches the scale this resolve runs at must be recreated,
  // not only when the texture is not resolve-owned yet / provisional. Otherwise mirrors made
  // before a live render_scale change stayed at the old dimensions and every resolve missed
  // the hand-off (src_host != dst_host).
  const bool depth_matches = !t.host.texture || (depth_source == t.host.isDepth && t.host.renderable);
  if (depth_matches) {
    const plume::RenderFormat want =
        (depth_source || depth_format == plume::RenderFormat::R11G11B10_FLOAT) &&
                depth_format != plume::RenderFormat::UNKNOWN
            ? depth_format
            : ResolveDestinationFormat(t.format, depth_source);
    if (want == plume::RenderFormat::UNKNOWN)
      return false;
    const u32 want_w = ScaleDimBy(InfoWidth(info), kx), want_h = ScaleDimBy(InfoHeight(info), ky);
    u32 max_levels = 1;
    for (u32 w = want_w, h = want_h; (w > 1 || h > 1) && max_levels < 14; ++max_levels) {
      w = std::max(1u, w >> 1);
      h = std::max(1u, h >> 1);
    }
    // WoS port (fix125): depth images are now handed off to resolve mirrors like colour ones,
    // so their mirror descriptors must match CreateSurfaceImage exactly (single mip, dedicated
    // over 256x256, no transient pool) and every descriptor field the hand-off gate compares is
    // validated here. Without this an old depth mirror kept its transient-pool/committed
    // mismatch forever and every depth resolve stayed a full copy.
    const plume::RenderTextureFlag::Bits want_flag =
        depth_source ? plume::RenderTextureFlag::DEPTH_TARGET : plume::RenderTextureFlag::RENDER_TARGET;
    const bool want_committed = u64(want_w) * want_h >= 256ull * 256ull;
    const u32 want_mips = depth_source ? 1u : std::min(info.mip_max_level + 1u, max_levels);
    const bool host_fits =
        t.host.texture && t.host.renderable && t.host.format == want && t.host.width == want_w &&
        t.host.height == want_h && t.host.depth == 1 && t.host.arraySize == 1 &&
        t.host.mipLevels == want_mips && t.host.sampleCount == 1 &&
        t.host.viewDimension == plume::RenderTextureViewDimension::TEXTURE_2D &&
        t.host.isDepth == depth_source && t.host.desc.dimension == plume::RenderTextureDimension::TEXTURE_2D &&
        t.host.desc.width == want_w && t.host.desc.height == want_h && t.host.desc.depth == 1 &&
        t.host.desc.arraySize == 1 && t.host.desc.mipLevels == want_mips &&
        t.host.desc.format == ImageResourceFormat(want) &&
        t.host.desc.flags == static_cast<plume::RenderTextureFlags>(want_flag) &&
        t.host.desc.multisampling.sampleCount == plume::RenderSampleCount::COUNT_1 &&
        t.host.desc.committed == want_committed && !t.host.transientPool;
    if (!host_fits) {
      if (ky != RenderScaleFactor() && (t.host.width != want_w || t.host.height != want_h))
        EOT_DEBUG("[textures] {:#x}: resolve mirror at x{:.2f}/{:.2f}: {}x{}", t.va, kx, ky, want_w, want_h);
      EOT_DEBUG("[textures] {:#x}: switching mirror to resolve format {} {}x{} (was {} {}x{})",
                t.va, static_cast<u32>(want), want_w, want_h, static_cast<u32>(t.host.format),
                t.host.width, t.host.height);
      TextureReleaseBorrower(s, t);
      FlushAliasDependents(s, t);
      ParkHostTexture(s, t.host);
      t.aliasPending = false;
      t.bindingGeneration++;
      s.mirror_generation++;
      const bool is_depth = depth_source;
      t.host = HostTexture{};
      t.synthMips = false;
      plume::RenderTextureDesc desc;
      desc.dimension = plume::RenderTextureDimension::TEXTURE_2D;
      desc.width = want_w;
      desc.height = want_h;
      desc.depth = 1;
      desc.arraySize = 1;
      desc.mipLevels = want_mips;
      desc.format = ImageResourceFormat(want);
      desc.flags = is_depth ? plume::RenderTextureFlag::DEPTH_TARGET
                            : plume::RenderTextureFlag::RENDER_TARGET;
      desc.multisampling.sampleCount = plume::RenderSampleCount::COUNT_1;
      // WoS port (fix102/fix125): a mirror that a resolve can hand off (colour or depth) must
      // be allocated the same way as the surface image it replaces (CreateSurfaceImage: no
      // pool, dedicated when >= 256x256). The hand-off gate in resolve.cpp compares
      // committed/pool/flags, so any difference fell back to a full copy every frame.
      desc.committed = want_committed;
      t.host.format = want;
      t.host.viewDimension = plume::RenderTextureViewDimension::TEXTURE_2D;
      t.host.width = desc.width;
      t.host.height = desc.height;
      t.host.depth = 1;
      t.host.mipLevels = desc.mipLevels;
      t.host.arraySize = 1;
      t.host.sampleCount = 1;
      t.host.isDepth = is_depth;
      CreateOrRecycleHostTexture(s, t.host, desc, "resolve-mirror", nullptr);
      t.host.renderable = t.host.texture != nullptr;
      t.uploaded = false;
      if (!t.host.texture)
        return false;
    }
  }
  if (!t.host.renderable) {
    u32 n;
    if (DiagShouldLog(0x5F00 ^ t.va, &n))
      EOT_WARN("[textures] {:#x}: resolve into a non-renderable mirror (fmt {})", t.va,
               static_cast<u32>(t.host.format));
    return false;
  }
  if (depth_source != t.host.isDepth) {
    u32 n;
    if (DiagShouldLog(0x5F80 ^ t.va, &n))
      EOT_WARN("[textures] {:#x}: {} resolve into a {} mirror", t.va,
               depth_source ? "depth" : "colour", t.host.isDepth ? "depth" : "colour");
    return false;
  }
  t.mirrorScaleX = kx;
  t.mirrorScaleY = ky;
  t.mirrorBaseScaleX = RenderScaleFactorX();
  t.mirrorBaseScaleY = RenderScaleFactor();
  return true;
}

// WoS port (fix124): a live render_scale change leaves every existing resolve-owned mirror at
// the old resolution. Guest surfaces rebuild on their next lookup, but a resolve-owned
// GuestTexture kept its old host forever (EnsureResolveMirror skipped reallocation once
// resolveOwned was set), so src_host and the mirror could never match and the copy path /
// hand-off regret stayed on. Recreate those mirrors now at the new scale; root integer scale
// factors follow RenderScaleFactor linearly, while 1x small targets and 1024 depth shadow tiles
// keep their own rules. EnsureResolveMirror's host_fits check is the final guarantee: even if
// this prediction were off, the next resolve rebuilds it to the exact passed surf scale.
u32 RebuildResolveMirrorsForLiveScale(VideoState &s) {
  const float new_bx = RenderScaleFactorX();
  const float new_by = RenderScaleFactor();
  u32 rebuilt = 0;
  for (auto &[va, ptr] : s.textures) {
    GuestTexture *t = ptr.get();
    if (!t || !t->resolveOwned || !t->host.texture)
      continue;
    auto info_it = infos().find(va);
    if (info_it == infos().end())
      continue;
    const TextureInfo &info = info_it->second;
    const bool was_depth = t->host.isDepth;
    const plume::RenderFormat old_fmt = t->host.format;
    float kx = new_bx, ky = new_by;
    if (was_depth && t->width == 1024 && t->height == 1024) {
      kx = ky = ShadowMapTargetScale();
    } else if (t->width <= 256 || t->height <= 256) {
      kx = ky = 1.0f;
    } else if (t->mirrorScaleX > 0.0f && t->mirrorScaleY > 0.0f &&
               t->mirrorBaseScaleX > 0.0f && t->mirrorBaseScaleY > 0.0f) {
      kx = std::max(1.0f, t->mirrorScaleX * (new_bx / t->mirrorBaseScaleX));
      ky = std::max(1.0f, t->mirrorScaleY * (new_by / t->mirrorBaseScaleY));
    }
    const plume::RenderFormat want =
        (was_depth || old_fmt == plume::RenderFormat::R11G11B10_FLOAT) &&
                old_fmt != plume::RenderFormat::UNKNOWN
            ? old_fmt
            : ResolveDestinationFormat(t->format, was_depth);
    if (want == plume::RenderFormat::UNKNOWN)
      continue;
    const u32 want_w = ScaleDimBy(InfoWidth(info), kx);
    const u32 want_h = ScaleDimBy(InfoHeight(info), ky);
    if (t->host.format == want && t->host.width == want_w && t->host.height == want_h &&
        t->host.isDepth == was_depth)
      continue;
    SurfacesReleaseMirror(s, *t);
    TextureReleaseBorrower(s, *t);
    FlushAliasDependents(s, *t);
    // WaitAllSubmittedFramesLocked drained every frame slot before calling us; destroy the old
    // image immediately so s.framebuffers entries naming it and oversized VRAM are purged now.
    DestroyHostTexture(s, t->host);
    t->aliasPending = false;
    t->aliasSource.reset();
    t->aliasSourceImage = nullptr;
    t->host = HostTexture{};
    t->bindingGeneration++;
    t->contentSerial++;
    s.mirror_generation++;
    if (!EnsureResolveMirror(s, *t, was_depth, ky,
                             (was_depth || old_fmt == plume::RenderFormat::R11G11B10_FLOAT)
                                 ? old_fmt
                                 : plume::RenderFormat::UNKNOWN,
                             kx) ||
        !t->host.texture)
      continue;
    rebuilt++;
  }
  if (rebuilt)
    s.texture_generation.fetch_add(1, std::memory_order_relaxed);
  return rebuilt;
}

plume::RenderFramebuffer *GetMipFramebuffer(VideoState &s, GuestTexture &t, u32 mip) {
  HostTexture &host = t.host;
  if (!host.texture || mip >= host.mipLevels)
    return nullptr;
  // WoS port (fix34): only a renderable, single-layer 2D image can be a framebuffer here
  // (the view below is TEXTURE_2D, one layer); a compressed or cube/3D/array texture
  // reaching this path crashed in VulkanFramebuffer's constructor (fix29-fix32)
  if (!host.renderable || host.arraySize > 1 || host.depth > 1 ||
      (host.viewDimension != plume::RenderTextureViewDimension::TEXTURE_2D &&
       host.viewDimension != plume::RenderTextureViewDimension::UNKNOWN)) {
    u32 n;
    if (DiagShouldLog(0x5F40 ^ t.va, &n))
      EOT_WARN("[textures] {:#x}: no framebuffer for a {} texture ({}x{}x{} layers {} fmt {})", t.va,
               host.renderable ? "non-2D" : "non-renderable", host.width, host.height, host.depth,
               host.arraySize, static_cast<u32>(host.format));
    return nullptr;
  }
  if (host.mipFramebuffers.size() < host.mipLevels) {
    host.mipFramebuffers.resize(host.mipLevels);
    host.mipViews.resize(host.mipLevels);
  }
  if (host.mipFramebuffers[mip])
    return host.mipFramebuffers[mip].get();
  plume::RenderTextureViewDesc vd;
  vd.format = host.format;
  vd.dimension = plume::RenderTextureViewDimension::TEXTURE_2D;
  vd.mipSlice = mip;
  vd.mipLevels = 1;
  vd.arrayIndex = 0;
  vd.arraySize = 1;
  s.perf.host_views++;
  host.mipViews[mip] = host.texture->createTextureView(vd);
  if (!host.mipViews[mip])
    return nullptr;
  plume::RenderFramebufferDesc fd;
  const plume::RenderTexture *color[1] = {host.texture.get()};
  const plume::RenderTextureView *views[1] = {host.mipViews[mip].get()};
  if (host.isDepth) {
    fd.depthAttachment = host.texture.get();
    fd.depthAttachmentView = host.mipViews[mip].get();
  } else {
    fd.colorAttachments = color;
    fd.colorAttachmentViews = views;
    fd.colorAttachmentsCount = 1;
  }
  host.mipFramebuffers[mip] = s.device->createFramebuffer(fd);
  return host.mipFramebuffers[mip].get();
}

}

namespace eot::gpu {

namespace {

struct DescKey {
  plume::RenderTextureAddressMode u, v, w;
  plume::RenderFilter min, mag;
  plume::RenderMipmapMode mip;
  plume::RenderBorderColor border;
  u32 maxAniso;
  bool anisoEnabled;
  float lodBias;
  float minLod;
  float maxLod;

  bool operator==(const DescKey &o) const noexcept {
    return u == o.u && v == o.v && w == o.w && min == o.min && mag == o.mag && mip == o.mip &&
           border == o.border && maxAniso == o.maxAniso && anisoEnabled == o.anisoEnabled &&
           lodBias == o.lodBias && minLod == o.minLod && maxLod == o.maxLod;
  }
};

struct DescKeyHash {
  size_t operator()(const DescKey &k) const noexcept {
    u64 bits = 0;
    bits |= static_cast<u64>(k.u);
    bits |= static_cast<u64>(k.v) << 4;
    bits |= static_cast<u64>(k.w) << 8;
    bits |= static_cast<u64>(k.min) << 12;
    bits |= static_cast<u64>(k.mag) << 16;
    bits |= static_cast<u64>(k.mip) << 20;
    bits |= static_cast<u64>(k.border) << 24;
    bits |= static_cast<u64>(k.maxAniso) << 28;
    bits |= static_cast<u64>(k.anisoEnabled) << 36;
    u32 lb, mn, mx;
    std::memcpy(&lb, &k.lodBias, 4);
    std::memcpy(&mn, &k.minLod, 4);
    std::memcpy(&mx, &k.maxLod, 4);
    return std::hash<u64>{}(bits ^ (u64(lb) << 13) ^ (u64(mn) << 29) ^ (u64(mx) << 41));
  }
};

struct Cache {
  std::unordered_map<DescKey, std::pair<std::unique_ptr<plume::RenderSampler>, u32>, DescKeyHash>
      map;
};

Cache &cache() {
  static Cache c;
  return c;
}

plume::RenderTextureAddressMode ConvertClamp(xe::ClampMode mode) {
  using A = plume::RenderTextureAddressMode;
  switch (mode) {
  case xe::ClampMode::kRepeat:
    return A::WRAP;
  case xe::ClampMode::kMirroredRepeat:
    return A::MIRROR;
  case xe::ClampMode::kClampToEdge:
  case xe::ClampMode::kClampToHalfway:
    return A::CLAMP;
  case xe::ClampMode::kMirrorClampToEdge:
  case xe::ClampMode::kMirrorClampToHalfway:
  case xe::ClampMode::kMirrorClampToBorder:
    return A::MIRROR_ONCE;
  case xe::ClampMode::kClampToBorder:
    return A::BORDER;
  }
  return A::CLAMP;
}

}

plume::RenderSamplerDesc DecodeSamplerFromFetch(const u32 fc[6], bool mipmapped_upload,
                                                bool synthesized_mips, bool force_linear_hdr) {
  xe::TextureFetch fetch;
  std::memcpy(&fetch, fc, sizeof(fetch));
  const bool base_map = fetch.mip_filter == xe::TextureFilter::kBaseMap && !synthesized_mips;

  plume::RenderSamplerDesc d;
  d.addressU = ConvertClamp(fetch.clamp_x);
  d.addressV = ConvertClamp(fetch.clamp_y);
  d.addressW = ConvertClamp(fetch.clamp_z);
  const bool mag_point = !force_linear_hdr && fetch.mag_filter == xe::TextureFilter::kPoint;
  const bool min_point = !force_linear_hdr && fetch.min_filter == xe::TextureFilter::kPoint;
  const bool mip_point = fetch.mip_filter == xe::TextureFilter::kPoint || base_map;
  d.magFilter = mag_point ? plume::RenderFilter::NEAREST : plume::RenderFilter::LINEAR;
  d.minFilter = min_point ? plume::RenderFilter::NEAREST : plume::RenderFilter::LINEAR;
  d.mipmapMode = mip_point ? plume::RenderMipmapMode::NEAREST : plume::RenderMipmapMode::LINEAR;
  if (base_map) {
    d.maxLOD = 0.0f;
  }
  u32 aniso = 0;
  switch (fetch.aniso_filter) {
  case xe::AnisoFilter::kMax21:
    aniso = 2;
    break;
  case xe::AnisoFilter::kMax41:
    aniso = 4;
    break;
  case xe::AnisoFilter::kMax81:
    aniso = 8;
    break;
  case xe::AnisoFilter::kMax161:
    aniso = 16;
    break;
  default:
    break;
  }
  const i32 forced = Settings::Anisotropy();
  if (forced == 1)
    aniso = 0;
  else if (forced > 1 && !mag_point && !min_point && mipmapped_upload)
    aniso = std::max<u32>(aniso, std::min<u32>(static_cast<u32>(forced), 16u));
  const bool aniso_on = aniso > 1 && !mag_point && !min_point;
  d.anisotropyEnabled = aniso_on;
  d.maxAnisotropy = aniso_on ? aniso : 1u;
  if (aniso_on && !base_map)
    d.mipmapMode = plume::RenderMipmapMode::LINEAR;
  d.borderColor = fetch.border_color == xe::BorderColor::k_ABGR_White
                      ? plume::RenderBorderColor::OPAQUE_WHITE
                      : plume::RenderBorderColor::TRANSPARENT_BLACK;
  d.mipLODBias = static_cast<float>(fetch.lod_bias) / 32.0f;
  d.minLOD = static_cast<float>(fetch.mip_min_level);
  if (d.maxLOD != 0.0f)
    d.maxLOD = synthesized_mips ? 15.0f : static_cast<float>(fetch.mip_max_level);
  return d;
}

u32 ResolveSamplerSlotLocked(const plume::RenderSamplerDesc &desc) {
  auto &s = state();
  if (!s.ready || !s.device || !s.sampler_descriptor_set)
    return kSamplerLinearClamp;

  const DescKey key{desc.addressU,    desc.addressV,      desc.addressW,
                    desc.minFilter,   desc.magFilter,     desc.mipmapMode,
                    desc.borderColor, desc.maxAnisotropy, desc.anisotropyEnabled,
                    desc.mipLODBias,  desc.minLOD,        desc.maxLOD};
  auto &c = cache();
  auto it = c.map.find(key);
  if (it != c.map.end())
    return it->second.second;

  u32 slot = kInvalidDescriptorIndex;
  for (size_t i = kReservedSamplerCount; i < s.sampler_descriptor_used.size(); ++i) {
    if (!s.sampler_descriptor_used[i]) {
      s.sampler_descriptor_used[i] = true;
      slot = static_cast<u32>(i);
      break;
    }
  }
  if (slot == kInvalidDescriptorIndex) {
    u32 n;
    if (DiagShouldLog(0x5A01, &n))
      EOT_WARN("[sampler-cache] bindless sampler heap full, falling back to slot 0");
    return kSamplerLinearClamp;
  }
  auto sampler = s.device->createSampler(desc);
  s.sampler_descriptor_set->setSampler(slot, sampler.get());
  c.map.emplace(key, std::make_pair(std::move(sampler), slot));
  static u32 logged = 0;
  if (logged++ < 48)
    EOT_DEBUG("[sampler] #{} slot {}: min {} mag {} mip {} aniso {}x{} lod bias {:g} lod {:g}..{:g} "
             "address {}/{}/{}",
             logged, slot, static_cast<int>(desc.minFilter), static_cast<int>(desc.magFilter),
             static_cast<int>(desc.mipmapMode), desc.anisotropyEnabled ? 1 : 0,
             desc.maxAnisotropy, desc.mipLODBias, desc.minLOD, desc.maxLOD,
             static_cast<int>(desc.addressU), static_cast<int>(desc.addressV),
             static_cast<int>(desc.addressW));
  return slot;
}

}  // namespace eot::gpu

extern "C" void wos_set_touch_prompt_mode(int mode) {
  const int clamped = (mode >= 0 && mode <= 3) ? mode : 0;
  const int prev = eot::gpu::g_touch_prompt_mode.exchange(clamped, std::memory_order_acq_rel);
  if (prev != clamped) {
    eot::gpu::g_prompt_evict_pending.store(true, std::memory_order_release);
    EOT_INFO("[texmods] switched in-game button prompts -> {}",
             clamped == 2 ? "Touch Menu"
             : (clamped == 3 ? "Touch Symbiote"
                             : (clamped == 1 ? "Touch Gameplay" : "Xbox 360")));
  }
}

extern "C" void wos_set_touch_prompts(bool touch) {
  wos_set_touch_prompt_mode(touch ? 1 : 0);
}
