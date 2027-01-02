// Runtime handler for indirect calls that miss the compiled function dispatch table.
//
// Two defensive layers prevent a hard process abort (InvalidFunctionTrap -> REXCPU_FATAL):
// 1. Null and sentinel pointers (< 0x10000, unaligned, or >= 0xF0000000) route to SafeNullFunc,
//    which zeroes r3 and returns safely while logging once per address.
// 2. Plausible unindexed guest code addresses route to InterpretUnresolvedFunction, which looks up
//    the guest bytes via ThreadState/MemoryView and runs our clean-room scalar PowerPC interpreter
//    while logging the missing entry so it can be added to [entrypoint.functions] in wos_manifest.toml.

#include <cstring>
#include <mutex>
#include <unordered_set>

#include <rex/kernel/memory_view.h>
#include <rex/kernel/thread_state.h>
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/kernel_hook.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/types.h>

#include "hooks/hooks.h"
#include "hooks/game_state.h"
#include "hooks/language_hooks.h"
#include "hooks/ppc_interpreter.h"

namespace wos::hooks {

namespace {

std::mutex g_seen_mutex;
std::unordered_set<rex::u32> g_seen_null;
std::unordered_set<rex::u32> g_seen_code;
std::unordered_set<rex::u32> g_seen_fault;
thread_local bool t_interpreting_resolve = false;

bool IsPlausibleCodeAddress(rex::u32 guest_address) noexcept {
  return guest_address >= 0x82000000u && guest_address < 0x90000000u && (guest_address & 3u) == 0u;
}

void CopyFromContext(const PPCContext& src, ppc_interp::GuestState& dst) noexcept {
  dst.gpr[0] = src.r0.u64;
  dst.gpr[1] = src.r1.u64;
  dst.gpr[2] = src.r2.u64;
  dst.gpr[3] = src.r3.u64;
  dst.gpr[4] = src.r4.u64;
  dst.gpr[5] = src.r5.u64;
  dst.gpr[6] = src.r6.u64;
  dst.gpr[7] = src.r7.u64;
  dst.gpr[8] = src.r8.u64;
  dst.gpr[9] = src.r9.u64;
  dst.gpr[10] = src.r10.u64;
  dst.gpr[11] = src.r11.u64;
  dst.gpr[12] = src.r12.u64;
  dst.gpr[13] = src.r13.u64;
  dst.gpr[14] = src.r14.u64;
  dst.gpr[15] = src.r15.u64;
  dst.gpr[16] = src.r16.u64;
  dst.gpr[17] = src.r17.u64;
  dst.gpr[18] = src.r18.u64;
  dst.gpr[19] = src.r19.u64;
  dst.gpr[20] = src.r20.u64;
  dst.gpr[21] = src.r21.u64;
  dst.gpr[22] = src.r22.u64;
  dst.gpr[23] = src.r23.u64;
  dst.gpr[24] = src.r24.u64;
  dst.gpr[25] = src.r25.u64;
  dst.gpr[26] = src.r26.u64;
  dst.gpr[27] = src.r27.u64;
  dst.gpr[28] = src.r28.u64;
  dst.gpr[29] = src.r29.u64;
  dst.gpr[30] = src.r30.u64;
  dst.gpr[31] = src.r31.u64;

  dst.fpr[0] = src.f0.f64;
  dst.fpr[1] = src.f1.f64;
  dst.fpr[2] = src.f2.f64;
  dst.fpr[3] = src.f3.f64;
  dst.fpr[4] = src.f4.f64;
  dst.fpr[5] = src.f5.f64;
  dst.fpr[6] = src.f6.f64;
  dst.fpr[7] = src.f7.f64;
  dst.fpr[8] = src.f8.f64;
  dst.fpr[9] = src.f9.f64;
  dst.fpr[10] = src.f10.f64;
  dst.fpr[11] = src.f11.f64;
  dst.fpr[12] = src.f12.f64;
  dst.fpr[13] = src.f13.f64;

  dst.lr = src.lr;
  dst.ctr = src.ctr.u64;
  dst.xer = {src.xer.so, src.xer.ov, src.xer.ca};

  const PPCCRRegister* crs[8] = {&src.cr0, &src.cr1, &src.cr2, &src.cr3,
                                 &src.cr4, &src.cr5, &src.cr6, &src.cr7};
  for (int i = 0; i < 8; ++i) {
    dst.cr[i] = {crs[i]->lt, crs[i]->gt, crs[i]->eq, crs[i]->so};
  }
}

void CopyToContext(const ppc_interp::GuestState& src, PPCContext& dst) noexcept {
  dst.r0.u64 = src.gpr[0];
  dst.r1.u64 = src.gpr[1];
  dst.r2.u64 = src.gpr[2];
  dst.r3.u64 = src.gpr[3];
  dst.r4.u64 = src.gpr[4];
  dst.r5.u64 = src.gpr[5];
  dst.r6.u64 = src.gpr[6];
  dst.r7.u64 = src.gpr[7];
  dst.r8.u64 = src.gpr[8];
  dst.r9.u64 = src.gpr[9];
  dst.r10.u64 = src.gpr[10];
  dst.r11.u64 = src.gpr[11];
  dst.r12.u64 = src.gpr[12];
  dst.r13.u64 = src.gpr[13];
  dst.r14.u64 = src.gpr[14];
  dst.r15.u64 = src.gpr[15];
  dst.r16.u64 = src.gpr[16];
  dst.r17.u64 = src.gpr[17];
  dst.r18.u64 = src.gpr[18];
  dst.r19.u64 = src.gpr[19];
  dst.r20.u64 = src.gpr[20];
  dst.r21.u64 = src.gpr[21];
  dst.r22.u64 = src.gpr[22];
  dst.r23.u64 = src.gpr[23];
  dst.r24.u64 = src.gpr[24];
  dst.r25.u64 = src.gpr[25];
  dst.r26.u64 = src.gpr[26];
  dst.r27.u64 = src.gpr[27];
  dst.r28.u64 = src.gpr[28];
  dst.r29.u64 = src.gpr[29];
  dst.r30.u64 = src.gpr[30];
  dst.r31.u64 = src.gpr[31];

  dst.f0.f64 = src.fpr[0];
  dst.f1.f64 = src.fpr[1];
  dst.f2.f64 = src.fpr[2];
  dst.f3.f64 = src.fpr[3];
  dst.f4.f64 = src.fpr[4];
  dst.f5.f64 = src.fpr[5];
  dst.f6.f64 = src.fpr[6];
  dst.f7.f64 = src.fpr[7];
  dst.f8.f64 = src.fpr[8];
  dst.f9.f64 = src.fpr[9];
  dst.f10.f64 = src.fpr[10];
  dst.f11.f64 = src.fpr[11];
  dst.f12.f64 = src.fpr[12];
  dst.f13.f64 = src.fpr[13];

  dst.lr = src.lr;
  dst.ctr.u64 = src.ctr;
  dst.xer.so = src.xer.so;
  dst.xer.ov = src.xer.ov;
  dst.xer.ca = src.xer.ca;

  PPCCRRegister* crs[8] = {&dst.cr0, &dst.cr1, &dst.cr2, &dst.cr3,
                           &dst.cr4, &dst.cr5, &dst.cr6, &dst.cr7};
  for (int i = 0; i < 8; ++i) {
    crs[i]->lt = src.cr[i].lt;
    crs[i]->gt = src.cr[i].gt;
    crs[i]->eq = src.cr[i].eq;
    crs[i]->so = src.cr[i].so;
  }
}

void InterpretUnresolvedFunction(PPCContext& ctx, rex::u8* base);

class KernelGuestMemory final : public ppc_interp::GuestMemoryInterface {
 public:
  KernelGuestMemory(rex::kernel::MemoryView view, PPCContext& ctx, rex::u8* base)
      : view_(view), ctx_(ctx), base_(base) {}

  std::optional<uint8_t> ReadU8(uint32_t addr) const override { return view_.TryLoad<rex::u8>(addr); }
  std::optional<uint16_t> ReadU16(uint32_t addr) const override { return view_.TryLoad<rex::u16>(addr); }
  std::optional<uint32_t> ReadU32(uint32_t addr) const override { return view_.TryLoad<rex::u32>(addr); }
  std::optional<uint64_t> ReadU64(uint32_t addr) const override { return view_.TryLoad<rex::u64>(addr); }

  bool WriteU8(uint32_t addr, uint8_t value) const override { return view_.TryStore<rex::u8>(addr, value); }
  bool WriteU16(uint32_t addr, uint16_t value) const override { return view_.TryStore<rex::u16>(addr, value); }
  bool WriteU32(uint32_t addr, uint32_t value) const override { return view_.TryStore<rex::u32>(addr, value); }
  bool WriteU64(uint32_t addr, uint64_t value) const override { return view_.TryStore<rex::u64>(addr, value); }

  bool CallCompiled(uint32_t target, ppc_interp::GuestState& state) const override {
    t_interpreting_resolve = true;
    PPCFunc* host = rex::ppc::ResolveFunction(target);
    t_interpreting_resolve = false;
    if (!host || host == &InterpretUnresolvedFunction) {
      return false;
    }
    CopyToContext(state, ctx_);
    ctx_.last_indirect_target = target;
    host(ctx_, base_);
    CopyFromContext(ctx_, state);
    return true;
  }

 private:
  rex::kernel::MemoryView view_;
  PPCContext& ctx_;
  rex::u8* base_;
};

void SafeNullFunc(PPCContext& ctx, rex::u8* /*base*/) { ctx.r3.u64 = 0; }

void InterpretUnresolvedFunction(PPCContext& ctx, rex::u8* base) {
  const rex::u32 target = ctx.last_indirect_target;
  const rex::kernel::ThreadState* thread = rex::kernel::ThreadState::Get();
  if (!thread || !thread->GetAddressSpace()) {
    ctx.r3.u64 = 0;
    return;
  }

  const rex::kernel::MemoryView view(*thread->GetAddressSpace());
  KernelGuestMemory memory(view, ctx, base);
  ppc_interp::GuestState state;
  CopyFromContext(ctx, state);
  const ppc_interp::InterpretResult result = ppc_interp::InterpretFunction(state, memory, target);
  CopyToContext(state, ctx);

  if (result.status != ppc_interp::InterpretStatus::kReturned) {
    bool first = false;
    {
      std::lock_guard lock(g_seen_mutex);
      first = g_seen_fault.insert(result.pc).second;
    }
    if (first) {
      REXLOG_WARN(
          "wos: PPC interpreter stopped for 0x{:08X} at pc=0x{:08X} insn=0x{:08X} (status {}, "
          "steps {}); declare [entrypoint.functions] 0x{:08X} in wos_manifest.toml",
          target, result.pc, result.opcode, static_cast<int>(result.status), result.steps, target);
    }
    ctx.r3.u64 = 0;
  }
}

::PPCFunc* ResolveUnresolved(rex::u32 guest_address) {
  if (t_interpreting_resolve) {
    return nullptr;
  }
  if (!IsPlausibleCodeAddress(guest_address)) {
    bool first = false;
    {
      std::lock_guard lock(g_seen_mutex);
      first = g_seen_null.insert(guest_address).second;
    }
    if (first) {
      REXLOG_WARN("wos: safe null indirect call to guest address 0x{:08X} intercepted",
                  guest_address);
    }
    return &SafeNullFunc;
  }

  bool first = false;
  {
    std::lock_guard lock(g_seen_mutex);
    first = g_seen_code.insert(guest_address).second;
  }
  if (first) {
    REXLOG_WARN(
        "wos: unindexed indirect call to 0x{:08X}; interpreting inline. Declare "
        "[entrypoint.functions] 0x{:08X} = {{ size = <bytes> }} in wos_manifest.toml for native "
        "codegen.",
        guest_address, guest_address);
  }
  return &InterpretUnresolvedFunction;
}

}  // namespace

void Install(rex::kernel::TitleRuntime& title) {
  ResetProcessGameState();
  ResetLanguageRuntime();
  REXLOG_INFO("wos: runtime hooks installed for title {:08X} (null guard + PPC fallback interpreter)",
              title.GetTitleID());
  rex::ppc::SetUnresolvedFunctionHandler(&ResolveUnresolved);
}

void Remove() {
  rex::ppc::SetUnresolvedFunctionHandler(nullptr);
  ResetProcessGameState();
  ResetLanguageRuntime();
}

}  // namespace wos::hooks
