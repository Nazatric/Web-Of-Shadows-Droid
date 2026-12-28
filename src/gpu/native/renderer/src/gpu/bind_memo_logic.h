// Pure, dependency-free helpers for texture-bind memo safety and Vulkan barrier baseline stage
// masks. Isolated in a standalone header so host unit tests can verify A->B->A draw sequences,
// copied-while-binding invalidation, and barrier stage conservatism deterministically.

#pragma once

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

// Conservative pipeline barrier source stage mask: always keeps `baseline` (e.g.
// VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT) OR'd with all real stages from prior layouts so mobile
// tilers never receive a zero stage mask.
inline uint32_t MergeBarrierSrcStage(uint32_t baseline, uint32_t stage_bits) noexcept {
  return baseline | stage_bits;
}

}  // namespace eot::gpu::memo
