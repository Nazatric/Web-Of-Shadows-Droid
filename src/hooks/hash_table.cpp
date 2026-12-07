// Strong replacement for the title's hash table lookup at guest address 0x82A1ACF0.
//
// Why: the Web of Shadows executable resolves objects through a chained hash table whose header
// doubles as its RTL_CRITICAL_SECTION. The Windows recompilation this port is based on found that
// the original code, recompiled, crashed on dangling node pointers when a lookup ran against a
// table being torn down, and replaced the function with a guarded equivalent (see
// references/REFERENCE_ANALYSIS.md, "WebOfShadowsRecomp"). This file is that behavior written
// again for the ReXGlue SDK: the same algorithm, read from the guest memory with the SDK's access
// checks instead of structured exception handling.
//
// Behavior, as the game's code and the reference describe it:
//   lookup(table, key):
//     bucket = table[(key % 521 + 7) * 4]        the first 7 words are the critical section
//     enter the critical section at `table`
//     for node in chain(bucket):                  node + 8 is the next pointer
//       if node.key (node + 12) == key:           node + 4 is the reference count, incremented
//         leave; return node
//     leave; return 0
// A null or implausible table returns 0. A node pointer that is not guest memory ends the walk.
//
// Codegen emits `sub_82A1ACF0` as a weak symbol when the function is in the image; a strong
// definition here replaces it for every caller. Built as an OBJECT library (CMakeLists.txt).

#include <cstdint>
#include <optional>

#include <rex/kernel/memory_view.h>
#include <rex/kernel/thread_state.h>
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/types.h>

namespace wos::hooks::hash_table {

// The kernel exports, as the generated code calls them. RtlEnterCriticalSection takes the table
// in r3 and the SDK's export wrapper reads it from there.
extern "C" void __imp__RtlEnterCriticalSection(PPCContext& ctx, rex::u8* base);
extern "C" void __imp__RtlLeaveCriticalSection(PPCContext& ctx, rex::u8* base);

constexpr rex::u32 kBucketCount = 521;
constexpr rex::u32 kHeaderWords = 7;
constexpr rex::u32 kNodeNext = 8;
constexpr rex::u32 kNodeRefs = 4;
constexpr rex::u32 kNodeKey = 12;
constexpr int kMaxChain = 1000;

/** Guest addresses the title's data may live in: the image and the heap, word aligned. */
bool Plausible(rex::u32 address) { return address >= 0x00010000 && address < 0xF0000000 && (address & 3) == 0; }

/** Guest memory of the running thread with the SDK's access checks, in big endian words. */
class GuestWords {
 public:
  GuestWords() : state_(rex::kernel::ThreadState::Get()) {}
  bool available() const { return state_ != nullptr && state_->GetAddressSpace() != nullptr; }
  std::optional<rex::u32> Load(rex::u32 address) const {
    if (!available() || !Plausible(address)) {
      return std::nullopt;
    }
    return rex::kernel::MemoryView(*state_->GetAddressSpace()).TryLoad<rex::u32>(address);
  }
  bool Store(rex::u32 address, rex::u32 value) const {
    if (!available() || !Plausible(address)) {
      return false;
    }
    return rex::kernel::MemoryView(*state_->GetAddressSpace()).TryStore<rex::u32>(address, value);
  }

 private:
  const rex::kernel::ThreadState* state_;
};

struct Guard {
  PPCContext& ctx;
  rex::u8* base;
  rex::u64 table;
  bool entered = false;
  void Enter() {
    ctx.r3.u64 = table;
    __imp__RtlEnterCriticalSection(ctx, base);
    entered = true;
  }
  void Leave() {
    if (!entered) {
      return;
    }
    entered = false;
    ctx.r3.u64 = table;
    __imp__RtlLeaveCriticalSection(ctx, base);
  }
};

}  // namespace wos::hooks::hash_table

extern "C" void sub_82A1ACF0(PPCContext& ctx, rex::u8* base) {
  using namespace wos::hooks::hash_table;
  const rex::u32 table = ctx.r3.u32;
  const rex::u32 key = ctx.r4.u32;
  ctx.r3.u64 = 0;
  if (!Plausible(table)) {
    return;
  }
  const GuestWords memory;
  if (!memory.available()) {
    return;
  }

  const auto bucket = memory.Load(table + ((key % kBucketCount) + kHeaderWords) * 4);
  if (!bucket) {
    return;
  }
  Guard guard{ctx, base, table};
  guard.Enter();
  rex::u32 node = *bucket;
  for (int steps = 0; Plausible(node) && steps < kMaxChain; ++steps) {
    const auto node_key = memory.Load(node + kNodeKey);
    if (!node_key) {
      break;
    }
    if (*node_key == key) {
      if (const auto refs = memory.Load(node + kNodeRefs)) {
        (void)memory.Store(node + kNodeRefs, *refs + 1);
      }
      guard.Leave();
      ctx.r3.u64 = node;
      return;
    }
    const auto next = memory.Load(node + kNodeNext);
    if (!next) {
      break;
    }
    node = *next;
  }
  guard.Leave();
  ctx.r3.u64 = 0;
}
