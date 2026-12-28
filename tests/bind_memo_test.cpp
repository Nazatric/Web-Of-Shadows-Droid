// Deterministic regression tests for single-way texture-bind memo invalidation and Vulkan
// barrier baseline stage-mask preservation (guarding against the main.136 pitch-black flicker).

#include <cassert>
#include <cstdint>
#include <cstdio>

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

}  // namespace

int main() {
  TestAbaAndCopyInvalidation();
  TestHeaderMismatchGuards();
  TestBarrierBaselineStageMask();
  std::puts("bind_memo_test: all checks passed");
  return 0;
}
