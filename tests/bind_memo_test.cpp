// Deterministic regression tests for single-way texture-bind memo invalidation and Vulkan
// barrier baseline stage-mask preservation (guarding against the main.136 pitch-black flicker).

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "gpu/native/renderer/src/gpu/bind_memo_logic.h"

namespace {

struct FakeTex {
  uint32_t id = 0;
};

void TestAbaAndCopyInvalidation() {
  using Memo = eot::gpu::memo::SingleBindMemo<FakeTex *>;
  Memo m;
  FakeTex tex_a{1};
  FakeTex tex_b{2};

  // Draw A stores cleanly.
  m.mask = 0x1;
  m.generation = 10;
  m.frame = 5;
  m.sampler_policy = 1;
  m.vs_hash = 0xAAA;
  m.has_cube = false;
  m.textures[0] = &tex_a;
  m.indices[0] = 42;
  m.FinalizeStore(/*memo_can_store=*/true, /*copied_while_binding=*/false);
  assert(m.MatchesHeader(0x1, 10, 5, 1, false, false, 0xAAA, false));

  // Draw B triggers copied_while_binding -> MUST invalidate memo unconditionally so a subsequent
  // Draw A can never reuse stale descriptor slots.
  m.FinalizeStore(/*memo_can_store=*/true, /*copied_while_binding=*/true);
  assert(!m.valid);
  assert(!m.MatchesHeader(0x1, 10, 5, 1, false, false, 0xAAA, false));

  // Re-store Draw A, then Draw B hits !memo_can_store -> MUST invalidate.
  m.FinalizeStore(true, false);
  assert(m.valid);
  m.FinalizeStore(false, false);
  assert(!m.valid);
  assert(!m.MatchesHeader(0x1, 10, 5, 1, false, false, 0xAAA, false));
}

void TestHeaderMismatchGuards() {
  using Memo = eot::gpu::memo::SingleBindMemo<FakeTex *>;
  Memo m;
  m.mask = 0x3;
  m.generation = 7;
  m.frame = 99;
  m.sampler_policy = 4;
  m.is_bloom_ps = false;
  m.refresh_copies = false;
  m.vs_hash = 0x1234;
  m.has_cube = true;
  m.FinalizeStore(true, false);

  assert(m.MatchesHeader(0x3, 7, 99, 4, false, false, 0x1234, false));
  assert(!m.MatchesHeader(0x1, 7, 99, 4, false, false, 0x1234, false));   // mask
  assert(!m.MatchesHeader(0x3, 8, 99, 4, false, false, 0x1234, false));   // generation
  assert(!m.MatchesHeader(0x3, 7, 100, 4, false, false, 0x1234, false));  // frame
  assert(!m.MatchesHeader(0x3, 7, 99, 1, false, false, 0x1234, false));   // sampler policy
  assert(!m.MatchesHeader(0x3, 7, 99, 4, true, false, 0x1234, false));    // bloom flag
  assert(!m.MatchesHeader(0x3, 7, 99, 4, false, true, 0x1234, false));    // refresh copies
  assert(!m.MatchesHeader(0x3, 7, 99, 4, false, false, 0x5678, false));   // cube VS hash
  assert(!m.MatchesHeader(0x3, 7, 99, 4, false, false, 0x1234, true));    // diagnostics active

  m.Invalidate();
  assert(!m.valid);
}

void TestBarrierBaselineStageMask() {
  constexpr uint32_t kTopOfPipe = 0x1u;
  constexpr uint32_t kColorOut = 0x400u;
  constexpr uint32_t kTransfer = 0x1000u;
  assert(eot::gpu::memo::MergeBarrierSrcStage(kTopOfPipe, 0u) == kTopOfPipe);
  assert(eot::gpu::memo::MergeBarrierSrcStage(kTopOfPipe, kColorOut) == (kTopOfPipe | kColorOut));
  assert(eot::gpu::memo::MergeBarrierSrcStage(kTopOfPipe, kTransfer | kColorOut) ==
         (kTopOfPipe | kTransfer | kColorOut));
}

void TestCopyAndSwapConstsSanitize() {
  alignas(16) uint8_t src[19 * 4] = {};
  alignas(16) uint8_t raw_out[19 * 4] = {};
  alignas(16) uint8_t swap_out[19 * 4] = {};
  uint32_t expected[19] = {};
  for (uint32_t i = 0; i < 19; ++i) {
    uint32_t host_val = (i == 0 || i == 3 || i == 7 || i == 17) ? 0xBEBEBEBEu : (0x3F800000u + i * 0x01020304u);
    uint32_t be_val = __builtin_bswap32(host_val);
    std::memcpy(src + i * 4, &be_val, 4);
    expected[i] = (host_val == 0xBEBEBEBEu) ? 0u : host_val;
  }
  const uint32_t fixed = eot::gpu::memo::CopyAndSwapConstsSanitize(raw_out, swap_out, src, 19);
  assert(fixed == 4u);
  assert(std::memcmp(raw_out, src, sizeof(src)) == 0);
  for (uint32_t i = 0; i < 19; ++i) {
    uint32_t got = 0;
    std::memcpy(&got, swap_out + i * 4, 4);
    assert(got == expected[i]);
  }
}

void TestDescriptorIndicesFull320Bytes() {
  using Memo = eot::gpu::memo::SingleBindMemo<FakeTex *>;
  struct FakeShared {
    uint32_t tex2d[16];
    uint32_t tex3d[16];
    uint32_t cube[16];
    uint32_t tex1d[16];
    uint32_t samplers[16];
  };
  static_assert(sizeof(FakeShared) == 80u * sizeof(uint32_t));

  FakeShared src{};
  for (uint32_t i = 0; i < 16; ++i) {
    src.tex2d[i] = 100u + i;
    src.tex3d[i] = 200u + i;
    src.cube[i] = 300u + i;
    src.tex1d[i] = 400u + i;
    src.samplers[i] = 500u + i;
  }

  Memo m;
  eot::gpu::memo::CopyDescriptorIndices(m.indices, src.tex2d);
  FakeShared dst{};
  eot::gpu::memo::CopyDescriptorIndices(dst.tex2d, m.indices);

  // Guard against commit 9566d24's 64-byte truncation that zeroed 3D/Cube/1D/Sampler arrays.
  for (uint32_t i = 0; i < 16; ++i) {
    assert(dst.tex2d[i] == 100u + i);
    assert(dst.tex3d[i] == 200u + i);
    assert(dst.cube[i] == 300u + i);
    assert(dst.tex1d[i] == 400u + i);
    assert(dst.samplers[i] == 500u + i);
  }
}

void TestDepthAspectReadbackBpp() {
  assert(eot::gpu::memo::DepthAspectReadbackBpp(/*is_rgba16f=*/false) == 4u);
  assert(eot::gpu::memo::DepthAspectReadbackBpp(/*is_rgba16f=*/true) == 8u);
}

void TestMultiBindMemoInvalidateAll() {
  eot::gpu::memo::MultiBindMemo<FakeTex *, 4> mm;
  FakeTex a{1}, b{2};
  uint32_t desc_a[80] = {};
  uint32_t desc_b[80] = {};
  for (uint32_t i = 0; i < 80; ++i) {
    desc_a[i] = 1000u + i;
    desc_b[i] = 2000u + i;
  }

  // Store A into way 0, B into way 1.
  auto &wa = mm.PickVictim(10);
  wa.mask = 0x1; wa.frame = 10; wa.generation = 1; wa.textures[0] = &a;
  eot::gpu::memo::CopyDescriptorIndices(wa.indices, desc_a);
  mm.FinalizeStore(mm.mru, true, false);
  const size_t way_a = mm.mru;

  auto &wb = mm.PickVictim(10);
  wb.mask = 0x2; wb.frame = 10; wb.generation = 1; wb.textures[1] = &b;
  eot::gpu::memo::CopyDescriptorIndices(wb.indices, desc_b);
  mm.FinalizeStore(mm.mru, true, false);
  const size_t way_b = mm.mru;
  assert(way_a != way_b);

  // Both A and B stay live across alternating draws, with full 320-byte descriptors intact.
  assert(mm.ways[way_a].MatchesHeader(0x1, 1, 10, 0, false, false, 0, false));
  assert(mm.ways[way_b].MatchesHeader(0x2, 1, 10, 0, false, false, 0, false));
  assert(mm.ways[way_a].indices[79] == 1079u);
  assert(mm.ways[way_b].indices[79] == 2079u);

  // copied_while_binding MUST invalidate ALL 4 ways (not just MRU).
  mm.FinalizeStore(way_b, true, true);
  for (size_t i = 0; i < 4; ++i)
    assert(!mm.ways[i].valid);

  // Re-store A & B, then !memo_can_store MUST invalidate ALL 4 ways.
  auto &wa2 = mm.PickVictim(10);
  wa2.mask = 0x1; wa2.frame = 10; wa2.generation = 1;
  mm.FinalizeStore(mm.mru, true, false);
  auto &wb2 = mm.PickVictim(10);
  wb2.mask = 0x2; wb2.frame = 10; wb2.generation = 1;
  mm.FinalizeStore(mm.mru, true, false);
  mm.FinalizeStore(mm.mru, false, false);
  for (size_t i = 0; i < 4; ++i)
    assert(!mm.ways[i].valid);
}

void TestSetAssociativeBindMemo() {
  eot::gpu::memo::SetAssociativeBindMemo<FakeTex *, 8, 4> sam;
  FakeTex tex[24];
  for (uint32_t i = 0; i < 24; ++i) {
    tex[i].id = i + 1;
    const uint32_t mask = 0x3u | ((i & 3u) << 2);
    const uint32_t first_va = 0x100000u + i * 0x100u;
    auto &set = sam.SetFor(mask, first_va);
    auto &w = set.PickVictim(7);
    w.mask = mask;
    w.frame = 7;
    w.generation = 1;
    w.textures[0] = &tex[i];
    w.tex_va[0] = first_va;
    w.has_small_resolve = (i % 3 == 0);
    w.resolve_seq = 42;
    w.indices[79] = 5000u + i;
    set.FinalizeStore(set.mru, true, false);
  }

  // Verify resolve_seq gating field is stored and preserved, and InvalidateAll clears all 8 sets.
  bool found_small = false;
  for (size_t s = 0; s < 8; ++s) {
    for (size_t w = 0; w < 4; ++w) {
      if (sam.sets[s].ways[w].valid && sam.sets[s].ways[w].has_small_resolve) {
        assert(sam.sets[s].ways[w].resolve_seq == 42);
        found_small = true;
      }
    }
  }
  assert(found_small);

  sam.InvalidateAll();
  for (size_t s = 0; s < 8; ++s)
    for (size_t w = 0; w < 4; ++w)
      assert(!sam.sets[s].ways[w].valid);
}

}  // namespace

int main() {
  TestAbaAndCopyInvalidation();
  TestHeaderMismatchGuards();
  TestBarrierBaselineStageMask();
  TestCopyAndSwapConstsSanitize();
  TestDescriptorIndicesFull320Bytes();
  TestDepthAspectReadbackBpp();
  TestMultiBindMemoInvalidateAll();
  TestSetAssociativeBindMemo();
  std::puts("bind_memo_test: all checks passed");
  return 0;
}
