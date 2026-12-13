// Built-in UIMainMenu OPTIONS item hooks for Spider-Man: Web of Shadows (default.xex).
//
// Disassembly findings:
// - 0x82637b38 (UIMainMenu::ctor): allocates list widget *(this+376) with capacity 7 and appends 5
//   items (2490=NEW GAME, 2491=CONTINUE, 2493=LOAD GAME, 384=VIBRATION, 351=CREDITS at 0x82637dbc)
//   plus 5 paired column-2 blanks in *(this+380) ending before 0x82637ec0.
// - 0x82041d34: "OPTIONS" NUL-terminated ASCII string literal in .rdata.
// - 0x8263c208 (UIMainMenu confirm): at 0x8263c40c checks r3 == 4 (CREDITS); subpage is stored at
//   *(r31+72) where r31 == this+0x160 (UIMainMenu+0x1a8).
// - 0x8263c600 (UIMainMenu::OnBack): returns subpage > 0 back to 0 when canceling.

#include "hooks/menu_options_hooks.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <thread>

#include <rex/kernel/guest_memory.h>
#include <rex/kernel/memory_view.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/title_runtime.h>
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/midasm.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/types.h>

#include "hooks/game_state_model.h"

namespace wos::hooks {

namespace {

inline constexpr uint32_t kGuestOptionsStrAddr = 0x82041D34u;    // "OPTIONS"
inline constexpr uint32_t kGuestEmptyStrAddr = 0x820033F7u;      // ""
inline constexpr uint32_t kGuestBasicStringCtorAddr = 0x829C6230u;
inline constexpr uint32_t kGuestBasicStringDtorAddr = 0x829C5F38u;
inline constexpr uint32_t kUIMenuListAddStringVtableOffset = 432u;

std::atomic<bool> g_options_injected{false};
std::atomic<bool> g_main_menu_options_open{false};
std::atomic<uint32_t> g_active_main_menu_ptr{0};
std::atomic<bool> g_pause_options_injected{false};
std::atomic<bool> g_pause_options_open{false};

struct SavedVolatileRegs {
  uint64_t r0, r1, r3, r4, r5, r6, r7, r8, r9, r10, r11, r12;
  uint64_t lr, ctr;
  uint8_t xer_so, xer_ov, xer_ca;
  PPCCRRegister cr[8];
};

SavedVolatileRegs SaveVolatile(const PPCContext& ctx) noexcept {
  return SavedVolatileRegs{
      ctx.r0.u64, ctx.r1.u64, ctx.r3.u64, ctx.r4.u64,  ctx.r5.u64,  ctx.r6.u64,
      ctx.r7.u64, ctx.r8.u64, ctx.r9.u64, ctx.r10.u64, ctx.r11.u64, ctx.r12.u64,
      ctx.lr,     ctx.ctr.u64,
      ctx.xer.so, ctx.xer.ov, ctx.xer.ca,
      {ctx.cr0, ctx.cr1, ctx.cr2, ctx.cr3, ctx.cr4, ctx.cr5, ctx.cr6, ctx.cr7},
  };
}

void RestoreVolatile(PPCContext& ctx, const SavedVolatileRegs& s) noexcept {
  ctx.r0.u64 = s.r0;
  ctx.r1.u64 = s.r1;
  ctx.r3.u64 = s.r3;
  ctx.r4.u64 = s.r4;
  ctx.r5.u64 = s.r5;
  ctx.r6.u64 = s.r6;
  ctx.r7.u64 = s.r7;
  ctx.r8.u64 = s.r8;
  ctx.r9.u64 = s.r9;
  ctx.r10.u64 = s.r10;
  ctx.r11.u64 = s.r11;
  ctx.r12.u64 = s.r12;
  ctx.lr = s.lr;
  ctx.ctr.u64 = s.ctr;
  ctx.xer.so = s.xer_so;
  ctx.xer.ov = s.xer_ov;
  ctx.xer.ca = s.xer_ca;
  ctx.cr0 = s.cr[0];
  ctx.cr1 = s.cr[1];
  ctx.cr2 = s.cr[2];
  ctx.cr3 = s.cr[3];
  ctx.cr4 = s.cr[4];
  ctx.cr5 = s.cr[5];
  ctx.cr6 = s.cr[6];
  ctx.cr7 = s.cr[7];
}

bool AppendMenuListString(PPCContext& ctx, uint32_t list_ptr, uint32_t cstr_guest_addr,
                          const char* stack_cstr = nullptr) noexcept {
  if (!IsPlausibleGuestPtr(list_ptr)) {
    return false;
  }
  rex::kernel::ThreadState* thread = rex::kernel::ThreadState::Get();
  if (!thread || !thread->GetAddressSpace()) {
    return false;
  }
  uint8_t* const base = thread->GetAddressSpace()->GetVirtualMembase();
  if (!base) {
    return false;
  }
  const rex::kernel::MemoryView view(*thread->GetAddressSpace());
  const auto vtable = view.TryLoad<rex::u32>(list_ptr);
  if (!vtable || !IsPlausibleGuestPtr(*vtable)) {
    return false;
  }
  const auto add_fn_addr = view.TryLoad<rex::u32>(*vtable + kUIMenuListAddStringVtableOffset);
  if (!add_fn_addr || !IsPlausibleGuestPtr(*add_fn_addr)) {
    return false;
  }

  PPCFunc* const ctor_fn = rex::ppc::ResolveFunction(kGuestBasicStringCtorAddr);
  PPCFunc* const add_fn = rex::ppc::ResolveFunction(*add_fn_addr);
  PPCFunc* const dtor_fn = rex::ppc::ResolveFunction(kGuestBasicStringDtorAddr);
  if (!ctor_fn || !add_fn || !dtor_fn) {
    return false;
  }

  const SavedVolatileRegs saved = SaveVolatile(ctx);
  // Allocate a 16-byte aligned guest frame; top bytes hold the temporary BasicStringA struct,
  // and +80..+111 can hold a short NUL-terminated C string when stack_cstr is provided.
  const uint32_t child_sp = (ctx.r1.u32 - 144u) & ~15u;
  const uint32_t str_obj = child_sp + 112u;
  uint32_t effective_cstr = cstr_guest_addr;
  if (stack_cstr != nullptr) {
    const uint32_t stack_buf = child_sp + 80u;
    size_t len = 0;
    while (stack_cstr[len] != '\0' && len < 31) {
      base[stack_buf + len] = static_cast<uint8_t>(stack_cstr[len]);
      ++len;
    }
    base[stack_buf + len] = 0;
    effective_cstr = stack_buf;
  }
  ctx.r1.u64 = child_sp;

  ctx.r3.u64 = str_obj;
  ctx.r4.u64 = effective_cstr;
  ctor_fn(ctx, base);

  const uint32_t built_str = ctx.r3.u32;
  ctx.r3.u64 = list_ptr;
  ctx.r4.u64 = built_str;
  ctx.ctr.u64 = *add_fn_addr;
  add_fn(ctx, base);

  ctx.r3.u64 = str_obj;
  ctx.r4.u64 = 0;
  dtor_fn(ctx, base);

  RestoreVolatile(ctx, saved);
  return true;
}

}  // namespace

bool MainMenuHasOptionsItem() noexcept {
  return g_options_injected.load(std::memory_order_acquire);
}

bool IsMainMenuOptionsOpen() noexcept {
  return g_main_menu_options_open.load(std::memory_order_acquire);
}

void CloseMainMenuOptions() noexcept {
  const bool was_open = g_main_menu_options_open.exchange(false, std::memory_order_acq_rel);
  const uint32_t mm_ptr = g_active_main_menu_ptr.load(std::memory_order_acquire);
  if (!was_open || !IsPlausibleGuestPtr(mm_ptr)) {
    return;
  }
  rex::kernel::GuestMemory* mem = REX_GUEST_MEMORY();
  if (!mem) {
    return;
  }
  auto cur = mem->Load<rex::be_i32>(mm_ptr + guest_addrs::kMainMenuSubpageOffset);
  if (cur && static_cast<int32_t>(*cur) == kMainMenuOptionsSubpage) {
    (void)mem->Store<rex::be_i32>(mm_ptr + guest_addrs::kMainMenuSubpageOffset, rex::be_i32(0));
  }
}

bool PauseMenuHasOptionsItem() noexcept {
  return g_pause_options_injected.load(std::memory_order_acquire);
}

bool IsPauseOptionsOpen() noexcept {
  return g_pause_options_open.load(std::memory_order_acquire);
}

void ClosePauseOptions() noexcept {
  g_pause_options_open.store(false, std::memory_order_release);
}

}  // namespace wos::hooks

REX_MIDASM_HOOK(WoSMainMenuAppendOptions, (PPCContext& ctx, PPCRegister& r31)) {
  rex::kernel::ThreadState* thread = rex::kernel::ThreadState::Get();
  if (!thread || !thread->GetAddressSpace()) {
    return;
  }
  const rex::kernel::MemoryView view(*thread->GetAddressSpace());
  const auto list_ptr = view.TryLoad<rex::u32>(r31.u32 + 376u);
  if (!list_ptr) {
    return;
  }
  if (wos::hooks::AppendMenuListString(ctx, *list_ptr, wos::hooks::kGuestOptionsStrAddr)) {
    wos::hooks::g_active_main_menu_ptr.store(r31.u32, std::memory_order_release);
    wos::hooks::g_options_injected.store(true, std::memory_order_release);
    REXLOG_INFO("wos: injected built-in OPTIONS item below CREDITS on UIMainMenu (0x{:08X})",
                r31.u32);
  }
}
REX_MIDASM_AT(WoSMainMenuAppendOptions, 0x82637DC0, before, ctx, r31);

REX_MIDASM_HOOK(WoSMainMenuAppendSubRow, (PPCContext& ctx, PPCRegister& r31)) {
  if (!wos::hooks::MainMenuHasOptionsItem()) {
    return;
  }
  rex::kernel::ThreadState* thread = rex::kernel::ThreadState::Get();
  if (!thread || !thread->GetAddressSpace()) {
    return;
  }
  const rex::kernel::MemoryView view(*thread->GetAddressSpace());
  const auto sub_list_ptr = view.TryLoad<rex::u32>(r31.u32 + 380u);
  if (sub_list_ptr) {
    (void)wos::hooks::AppendMenuListString(ctx, *sub_list_ptr, wos::hooks::kGuestEmptyStrAddr);
  }
}
REX_MIDASM_AT(WoSMainMenuAppendSubRow, 0x82637EC0, before, ctx, r31);

REX_MIDASM_BRANCH(WoSMainMenuConfirmOptions, (PPCContext& ctx, PPCRegister& r31)) {
  if (!wos::hooks::MainMenuHasOptionsItem()) {
    return false;
  }
  rex::kernel::ThreadState* thread = rex::kernel::ThreadState::Get();
  bool is_options = (ctx.r3.s32 == 5);
  if (thread && thread->GetAddressSpace()) {
    const rex::kernel::MemoryView view(*thread->GetAddressSpace());
    if (!is_options) {
      if (const auto sel = view.TryLoad<rex::i32>(r31.u32 + 52u); sel && *sel == 5) {
        is_options = true;
      }
    }
    if (!is_options) {
      return false;
    }
    (void)view.TryStore<rex::i32>(r31.u32 + 72u, wos::hooks::kMainMenuOptionsSubpage);
    wos::hooks::g_active_main_menu_ptr.store(r31.u32 - 0x160u, std::memory_order_release);
  } else if (!is_options) {
    return false;
  }
  wos::hooks::g_main_menu_options_open.store(true, std::memory_order_release);
  REXLOG_INFO("wos: opened built-in Main Menu OPTIONS (subpage={})",
              wos::hooks::kMainMenuOptionsSubpage);
  return true;
}
REX_MIDASM_AT(WoSMainMenuConfirmOptions, 0x8263C40C, before, 0x8263C554, ctx, r31);

REX_MIDASM_HOOK(WoSMainMenuOnBack, (PPCContext& ctx)) {
  wos::hooks::g_main_menu_options_open.store(false, std::memory_order_release);
  rex::kernel::ThreadState* thread = rex::kernel::ThreadState::Get();
  if (thread && thread->GetAddressSpace()) {
    const rex::kernel::MemoryView view(*thread->GetAddressSpace());
    if (const auto sub = view.TryLoad<rex::i32>(ctx.r3.u32 + 72u);
        sub && *sub == wos::hooks::kMainMenuOptionsSubpage) {
      (void)view.TryStore<rex::i32>(ctx.r3.u32 + 72u, 0);
    }
  }
}
REX_MIDASM_AT(WoSMainMenuOnBack, 0x8263C600, before, ctx);

REX_MIDASM_HOOK(WoSMainMenuOnShow, (PPCRegister& r31)) {
  wos::hooks::g_main_menu_options_open.store(false, std::memory_order_release);
  wos::hooks::g_active_main_menu_ptr.store(r31.u32, std::memory_order_release);
}
REX_MIDASM_AT(WoSMainMenuOnShow, 0x8263C1D8, before, r31);

// UIMainMenu::MoveDown (0x825E4B0C) hardcodes `cmpwi r11, 4` -> `li r11, 4` (`CREDITS`). When
// `OPTIONS` (index 5) is injected, raise the inclusive clamp to 5 so D-Pad Down and direct row
// taps can highlight and confirm `OPTIONS`.
REX_MIDASM_BRANCH(WoSMainMenuMoveDownClamp, (PPCRegister& r3, PPCRegister& r11)) {
  if (!wos::hooks::MainMenuHasOptionsItem()) {
    return false;
  }
  rex::kernel::ThreadState* thread = rex::kernel::ThreadState::Get();
  if (!thread || !thread->GetAddressSpace()) {
    return false;
  }
  const rex::kernel::MemoryView view(*thread->GetAddressSpace());
  const int32_t clamped = std::clamp<int32_t>(r11.s32, 0, 5);
  (void)view.TryStore<rex::i32>(r3.u32 + 52u, clamped);
  r11.s64 = clamped;
  return true;
}
REX_MIDASM_AT(WoSMainMenuMoveDownClamp, 0x825E4B0C, before, 0x825E4B78, r3, r11);

// JQ worker threads (< 4) skip WaitForSingleObject when *(0x82F718C0) != 0 and loop calling
// Sleep(0) at 0x82962FCC. Even with Delay(0)=250us on Android, 4000 wakeups/sec pegs JQ worker 1
// at ~105% CPU. Sleeping 2 ms when idle and alive keeps job wakeups responsive while dropping CPU <2%.
REX_MIDASM_HOOK(WoSJQWorkerIdleYield, (PPCContext& ctx)) {
  if (ctx.r3.u32 != 0u) {
    return;
  }
  rex::kernel::ThreadState* thread = rex::kernel::ThreadState::Get();
  if (!thread || !thread->GetAddressSpace()) {
    return;
  }
  const rex::kernel::MemoryView view(*thread->GetAddressSpace());
  const auto alive = view.TryLoad<rex::u8>(0x82F71920u);
  if (!alive || *alive == 0u) {
    return;
  }
  const auto pending = view.TryLoad<rex::i32>(0x82F71910u);
  ctx.r3.u64 = (pending && *pending == 0) ? 2u : 1u;
}
REX_MIDASM_AT(WoSJQWorkerIdleYield, 0x82962FCC, before, ctx);
// Second Sleep(0) inside the main JQ dequeue/step function (0x829633A0 -> 0x829635EC) hit by
// workers when called directly without entering 0x82962EE8 (e.g. from 0x82963854).
REX_MIDASM_AT(WoSJQWorkerIdleYield, 0x829635EC, before, ctx);

// JQ worker idle loop (0x82962F2C..0x82962FA4) calls WaitForSingleObject(*(0x82F71918), 1) while
// pending == 0, waking 1,000+ times/sec (or spinning if the manual-reset event stayed signaled).
// Raise idle WaitForSingleObject timeout to 16 ms so workers wake immediately on SetEvent without
// busy polling, and yield 1 ms if the event returns WAIT_OBJECT_0 while pending == 0.
REX_MIDASM_HOOK(WoSJQWorkerWaitTimeout, (PPCContext& ctx)) {
  rex::kernel::ThreadState* thread = rex::kernel::ThreadState::Get();
  if (!thread || !thread->GetAddressSpace()) {
    return;
  }
  const rex::kernel::MemoryView view(*thread->GetAddressSpace());
  const auto pending = view.TryLoad<rex::i32>(0x82F71910u);
  if (pending && *pending == 0 && ctx.r4.u32 == 1u) {
    ctx.r4.u64 = 16u;
  }
}
REX_MIDASM_AT(WoSJQWorkerWaitTimeout, 0x82962F78, before, ctx);

REX_MIDASM_HOOK(WoSJQWorkerStaleSignalYield, (PPCContext& ctx)) {
  if (ctx.r3.u32 != 0u) {
    return;
  }
  rex::kernel::ThreadState* thread = rex::kernel::ThreadState::Get();
  if (!thread || !thread->GetAddressSpace()) {
    return;
  }
  const rex::kernel::MemoryView view(*thread->GetAddressSpace());
  const auto pending = view.TryLoad<rex::i32>(0x82F71910u);
  if (pending && *pending == 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}
REX_MIDASM_AT(WoSJQWorkerStaleSignalYield, 0x82962F7C, before, ctx);

// IGO3DScrapbook_Options::ctor (0x8263A8F0) reserves 9 rows on *(this+352) at 0x8263A984 (`li r4, 9`).
// Raise capacity to 10 so our native PORT OPTIONS row fits cleanly after STORAGE DEVICE.
REX_MIDASM_HOOK(WoSPauseOptionsReserveCapacity, (PPCContext& ctx)) {
  ctx.r4.u64 = 10u;
}
REX_MIDASM_AT(WoSPauseOptionsReserveCapacity, 0x8263A988, before, ctx);

// IGO3DScrapbook_Options::Init (0x825F99E0) populates 9 localized rows (indices 0..8) ending at 0x825F9AB4.
// Append row 9 ("PORT OPTIONS") directly to *(this+352) so it renders with the native font, highlight, and SFX.
REX_MIDASM_HOOK(WoSPauseOptionsAppendRow, (PPCContext& ctx, PPCRegister& r31)) {
  rex::kernel::ThreadState* thread = rex::kernel::ThreadState::Get();
  if (!thread || !thread->GetAddressSpace()) {
    return;
  }
  const rex::kernel::MemoryView view(*thread->GetAddressSpace());
  const auto list_ptr = view.TryLoad<rex::u32>(r31.u32 + 352u);
  if (!list_ptr) {
    return;
  }
  if (wos::hooks::AppendMenuListString(ctx, *list_ptr, wos::hooks::kGuestOptionsStrAddr,
                                       "PORT OPTIONS")) {
    wos::hooks::g_pause_options_injected.store(true, std::memory_order_release);
    REXLOG_INFO("wos: injected native PORT OPTIONS row into Pause Menu OPTIONS (0x{:08X})",
                r31.u32);
  }
}
REX_MIDASM_AT(WoSPauseOptionsAppendRow, 0x825F9AB8, before, ctx, r31);

// IGO3DScrapbook_Options::ShouldHighlightSlot (0x825CB7B8) compares the unadjusted selected row
// `*(this+384)` directly against scene highlight slot `0..8` (`cmpw cr6, r10, r5` at 0x825CB81C).
// Because `UIMenuList` (`*(this+352)`) only has 9 visible slots (0..8), selecting row 9 (PORT
// OPTIONS) scrolls `top_index` (`*(list+176)`) to 1, placing row 9 into visual slot 8 (9 - 1).
// Subtract `top_index` here so the selected row highlights at its actual visual slot `0..8`.
REX_MIDASM_HOOK(WoSPauseOptionsHighlightRowAdjust, (PPCContext& ctx)) {
  if (!wos::hooks::PauseMenuHasOptionsItem()) {
    return;
  }
  rex::kernel::ThreadState* thread = rex::kernel::ThreadState::Get();
  if (!thread || !thread->GetAddressSpace()) {
    return;
  }
  const rex::kernel::MemoryView view(*thread->GetAddressSpace());
  const auto list_ptr = view.TryLoad<rex::u32>(ctx.r3.u32 + 352u);
  if (!list_ptr || *list_ptr == 0u) {
    return;
  }
  const auto top_index = view.TryLoad<rex::i32>(*list_ptr + 176u);
  if (top_index && *top_index > 0) {
    ctx.r10.s64 = static_cast<int64_t>(ctx.r10.s32 - *top_index);
  }
}
REX_MIDASM_AT(WoSPauseOptionsHighlightRowAdjust, 0x825CB81C, before, ctx);

// IGO3DScrapbook_Options::SwitchSubPanel (0x825F9D50) dispatches rows 0..7 via jump table and 8 via Storage Device.
// When row 9 (PORT OPTIONS) is confirmed, open our native port Options overlay and return cleanly without
// launching a guest subpanel, keeping the Pause Menu intact underneath.
REX_MIDASM_BRANCH(WoSPauseOptionsSwitchSubPanel, (PPCContext& ctx)) {
  if (!wos::hooks::PauseMenuHasOptionsItem() || ctx.r4.u32 != 9u) {
    return false;
  }
  wos::hooks::g_pause_options_open.store(true, std::memory_order_release);
  REXLOG_INFO("wos: opened native Pause Menu PORT OPTIONS (row=9)");
  return true;
}
REX_MIDASM_AT(WoSPauseOptionsSwitchSubPanel, 0x825F9D60, before, 0x825FA014, ctx);

// D3DDevice_SynchronizeToPresentationInterval (0x82AC4960) loads *(device+13596) into r11 at
// 0x82AC4A10 (`lwz r11, 13596(r31)`). Web of Shadows defaults to PresentationInterval = 2 (30 FPS
// cap even when host VBlank / frame limit is 60/120 Hz). Override the loaded r11 after the load
// without mutating guest memory so switching FPS LIMIT back to 30 live in Options still works.
REX_MIDASM_HOOK(WoSUnlockPresentationInterval, (PPCRegister& r11)) {
  if (r11.u32 != 2u) {
    return;
  }
  long frame_limit = 60;
  if (auto found = REX_SETTINGS().Find("gpu.frame_limit"); found && *found) {
    const std::string text = (*found)->GetText();
    char* end = nullptr;
    const long parsed = std::strtol(text.c_str(), &end, 10);
    if (end != text.c_str()) {
      frame_limit = parsed;
    }
  }
  if (frame_limit == 30) {
    return;
  }
  bool vsync = false;
  if (auto found = REX_SETTINGS().Find("gpu.vsync"); found && *found) {
    const std::string text = (*found)->GetText();
    vsync = (text == "true" || text == "1");
  }
  double vblank_rate = 60.0;
  if (auto found = REX_SETTINGS().Find("gpu.vblank_rate"); found && *found) {
    const std::string text = (*found)->GetText();
    char* end = nullptr;
    const double parsed = std::strtod(text.c_str(), &end);
    if (end != text.c_str() && parsed > 0.0) {
      vblank_rate = parsed;
    }
  }
  const uint32_t target_interval =
      (!vsync && (frame_limit <= 0 || static_cast<double>(frame_limit) > vblank_rate + 0.5))
          ? 0x80000000u
          : 1u;
  r11.u64 = target_interval;
  static std::atomic<bool> logged{false};
  if (!logged.exchange(true, std::memory_order_relaxed)) {
    REXLOG_INFO("wos: unlocked PresentationInterval 2 -> 0x{:X} (limit={}, vsync={}, vblank={})",
                target_interval, frame_limit, vsync, vblank_rate);
  }
}
REX_MIDASM_AT(WoSUnlockPresentationInterval, 0x82AC4A10, after, r11);
