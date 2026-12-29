// Pure, dependency-free helpers for texture-bind memo safety and Vulkan barrier baseline stage
// masks. Isolated in a standalone header so host unit tests can verify A->B->A draw sequences,
// copied-while-binding invalidation, and barrier stage conservatism deterministically.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace eot::gpu::memo {

// Strict 1-way texture-bind memo: represents only the immediately preceding draw's exact inputs.
// Any draw that copies/resolves textures while binding, runs with diagnostic overrides, or fails
// memo eligibility clears `valid` unconditionally so no stale descriptor indices can ever survive
// across an A -> B -> A sequence.
template <typename TexturePtr>
struct SingleBindMemo {
  bool valid = false;
  uint32_t mask = 0;
  uint64_t generation = 0;
  uint64_t frame = 0;
  uint32_t sampler_policy = 0;
  bool is_bloom_ps = false;
  bool refresh_copies = false;
  uint64_t vs_hash = 0;
  bool has_cube = false;
  uint32_t tex_va[16] = {};
  uint64_t fc[16][3] = {};
  uint32_t resource_gen[16] = {};
  TexturePtr textures[16] = {};
  uint32_t indices[80] = {};
  uint32_t biased = 0;
  uint32_t sint_hi = 0;
  uint32_t cube0_index = ~0u;
  uint32_t cube0_sampler = 0;

  void Invalidate() noexcept { valid = false; }

  bool MatchesHeader(uint32_t cur_mask, uint64_t cur_gen, uint64_t cur_frame,
                     uint32_t cur_sampler_policy, bool cur_bloom_ps, bool cur_refresh_copies,
                     uint64_t cur_vs_hash, bool diagnostics_active) const noexcept {
    if (!valid || diagnostics_active)
      return false;
    return mask == cur_mask && generation == cur_gen && frame == cur_frame &&
           sampler_policy == cur_sampler_policy && is_bloom_ps == cur_bloom_ps &&
           refresh_copies == cur_refresh_copies && (!has_cube || vs_hash == cur_vs_hash);
  }

  void FinalizeStore(bool memo_can_store, bool copied_while_binding) noexcept {
    if (!memo_can_store || copied_while_binding) {
      valid = false;
      return;
    }
    valid = true;
  }
};

// Compile-time enforced 320-byte copy of all 5 contiguous descriptor arrays inside
// SharedConstants (texture2D[16], texture3D[16], textureCube[16], texture1D[16], sampler[16]).
// Prevents accidental 64-byte truncation (sizeof(sc.texture2DIndices)) that zeroed cube maps and
// samplers on consecutive draw hits in commit 9566d24.
inline void CopyDescriptorIndices(uint32_t (&dst)[80], const uint32_t *src) noexcept {
  std::memcpy(dst, src, sizeof(dst));
}
inline void CopyDescriptorIndices(uint32_t *dst, const uint32_t (&src)[80]) noexcept {
  std::memcpy(dst, src, sizeof(src));
}

// Per Vulkan spec §20.4, copying only VK_IMAGE_ASPECT_DEPTH_BIT from D32_SFLOAT_S8_UINT packs
// tightly as 4-byte float32 texels (not 8-byte depth+stencil blocks). Only RGBA16F uses 8 Bpp.
inline constexpr uint32_t DepthAspectReadbackBpp(bool is_rgba16f) noexcept {
  return is_rgba16f ? 8u : 4u;
}

// Conservative pipeline barrier source stage mask: always keeps `baseline` (e.g.
// VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT) OR'd with all real stages from prior layouts so mobile
// tilers never receive a zero stage mask.
inline uint32_t MergeBarrierSrcStage(uint32_t baseline, uint32_t stage_bits) noexcept {
  return baseline | stage_bits;
}

// Fuses raw constant-file capture, big-endian->little-endian 32-bit byte swap, and 0xBEBEBEBEu
// Xbox 360 stack-fill sanitization into a single pass. Uses the scalar loop because ARM64
// benchmarks proved the explicit NEON vmaxvq_u32 loop was 2.29x slower at 4 KB (275.1 vs 120.1 ns)
// and 6.1x slower at 256 B (16.4 vs 2.7 ns) than Clang-scheduled scalar code.
inline uint32_t CopyAndSwapConstsSanitize(uint8_t *raw_dst, uint8_t *swapped_dst,
                                          const uint8_t *src, uint32_t dwords) noexcept {
  constexpr uint32_t kStackFill = 0xBEBEBEBEu;
  uint32_t fixed = 0;
  for (uint32_t i = 0; i < dwords; ++i) {
    uint32_t raw = 0;
    std::memcpy(&raw, src + static_cast<size_t>(i) * 4u, 4u);
    std::memcpy(raw_dst + static_cast<size_t>(i) * 4u, &raw, 4u);
    uint32_t swapped = __builtin_bswap32(raw);
    if (__builtin_expect(swapped == kStackFill, 0)) {
      swapped = 0u;
      ++fixed;
    }
    std::memcpy(swapped_dst + static_cast<size_t>(i) * 4u, &swapped, 4u);
  }
  return fixed;
}

}  // namespace eot::gpu::memo
