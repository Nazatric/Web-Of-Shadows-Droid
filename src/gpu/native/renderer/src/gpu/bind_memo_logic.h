// Pure, dependency-free helpers for texture-bind memo safety and Vulkan barrier baseline stage
// masks. Isolated in a standalone header so host unit tests can verify A->B->A draw sequences,
// copied-while-binding invalidation, and barrier stage conservatism deterministically.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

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

// Conservative pipeline barrier source stage mask: always keeps `baseline` (e.g.
// VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT) OR'd with all real stages from prior layouts so mobile
// tilers never receive a zero stage mask.
inline uint32_t MergeBarrierSrcStage(uint32_t baseline, uint32_t stage_bits) noexcept {
  return baseline | stage_bits;
}

// Fuses raw constant-file capture, big-endian->little-endian 32-bit byte swap, and 0xBEBEBEBEu
// Xbox 360 stack-fill sanitization into a single pass (ARM64 NEON vectorized: 4 dwords / 16 bytes
// per iteration). Returns the count of sanitized dwords.
inline uint32_t CopyAndSwapConstsSanitize(uint8_t *raw_dst, uint8_t *swapped_dst,
                                          const uint8_t *src, uint32_t dwords) noexcept {
  constexpr uint32_t kStackFill = 0xBEBEBEBEu;
  uint32_t fixed = 0;
  uint32_t i = 0;
#if defined(__aarch64__)
  const uint32x4_t fill_vec = vdupq_n_u32(kStackFill);
  const uint32x4_t zero_vec = vdupq_n_u32(0u);
  for (; i + 4u <= dwords; i += 4u) {
    const uint8x16_t raw = vld1q_u8(src + static_cast<size_t>(i) * 4u);
    vst1q_u8(raw_dst + static_cast<size_t>(i) * 4u, raw);
    const uint32x4_t swapped = vreinterpretq_u32_u8(vrev32q_u8(raw));
    const uint32x4_t is_fill = vceqq_u32(swapped, fill_vec);
    const uint32x4_t clean = vbslq_u32(is_fill, zero_vec, swapped);
    vst1q_u8(swapped_dst + static_cast<size_t>(i) * 4u, vreinterpretq_u8_u32(clean));
    if (vmaxvq_u32(is_fill) != 0u) {
      fixed += (vgetq_lane_u32(is_fill, 0) != 0u) + (vgetq_lane_u32(is_fill, 1) != 0u) +
               (vgetq_lane_u32(is_fill, 2) != 0u) + (vgetq_lane_u32(is_fill, 3) != 0u);
    }
  }
#endif
  for (; i < dwords; ++i) {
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
