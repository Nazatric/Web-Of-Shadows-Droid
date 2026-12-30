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
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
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
#include "hooks/pause_menu_data.h"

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

  const wos::hooks::SavedVolatileRegs saved = wos::hooks::SaveVolatile(ctx);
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

namespace {
std::atomic<int64_t> g_tilde_qte_seen_ms{0};
std::atomic<int32_t> g_tilde_qte_btn_id{-1};
std::atomic<const char*> g_tilde_qte_label{nullptr};
std::atomic<int64_t> g_loading_tip_seen_ms{0};
std::atomic<float> g_camera_aspect_override{16.0f / 9.0f};

int64_t SteadyNowMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

bool ContainsAsciiCaseInsensitive(const char* haystack, const char* needle) noexcept {
  if (!haystack || !needle || needle[0] == '\0') {
    return false;
  }
  const size_t nlen = std::strlen(needle);
  for (const char* p = haystack; *p != '\0'; ++p) {
    size_t i = 0;
    while (i < nlen && p[i] != '\0') {
      char a = p[i];
      char b = needle[i];
      if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + 32);
      if (b >= 'A' && b <= 'Z') b = static_cast<char>(b + 32);
      if (a != b) break;
      ++i;
    }
    if (i == nlen) {
      return true;
    }
  }
  return false;
}

bool StartsWithAsciiCaseInsensitive(const char* s, const char* prefix) noexcept {
  if (!s || !prefix) {
    return false;
  }
  for (size_t i = 0; prefix[i] != '\0'; ++i) {
    char a = s[i];
    char b = prefix[i];
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + 32);
    if (b >= 'A' && b <= 'Z') b = static_cast<char>(b + 32);
    if (a != b) return false;
  }
  return true;
}

uint32_t HashAscii(const char* s) noexcept {
  uint32_t h = 2166136261u;
  if (!s) return h;
  for (const char* p = s; *p != '\0'; ++p) {
    h ^= static_cast<uint8_t>(*p);
    h *= 16777619u;
  }
  return h;
}

bool RememberUniqueDiagHash(uint32_t h) noexcept {
  static std::array<std::atomic<uint32_t>, 48> s_hashes{};
  static std::atomic<uint32_t> s_count{0};
  const uint32_t cur = std::min<uint32_t>(s_count.load(std::memory_order_relaxed), s_hashes.size());
  for (uint32_t i = 0; i < cur; ++i) {
    if (s_hashes[i].load(std::memory_order_relaxed) == h) {
      return false;
    }
  }
  const uint32_t slot = s_count.fetch_add(1, std::memory_order_relaxed);
  if (slot >= s_hashes.size()) {
    return false;
  }
  s_hashes[slot].store(h, std::memory_order_relaxed);
  return true;
}

bool TryReadGuestF32(const rex::kernel::MemoryView& view, uint32_t va, float* out) noexcept {
  if (!out || va < 0x00010000u || va > 0xFFFFFFFCu) {
    return false;
  }
  const auto bits = view.TryLoad<rex::u32>(va);
  if (!bits) {
    return false;
  }
  float f = 0.0f;
  const uint32_t raw = *bits;
  std::memcpy(&f, &raw, sizeof(f));
  if (!std::isfinite(f)) {
    return false;
  }
  *out = f;
  return true;
}

bool ReadGuestAsciiWindowView(const rex::kernel::MemoryView& view, uint32_t ptr, char* out,
                              size_t cap) noexcept {
  if (!out || cap < 16 || ptr < 0x00010000u || ptr > 0xFFFFFF80u) {
    return false;
  }
  uint32_t start = ptr;
  for (int i = 0; i < 64 && start > 0x00010000u; ++i) {
    const auto ch = view.TryLoad<rex::u8>(start - 1u);
    if (!ch || *ch < 32u || *ch >= 127u) {
      break;
    }
    --start;
  }
  size_t len = 0;
  for (uint32_t addr = start; len + 1 < cap && addr < 0xFFFFFFFCu; ++addr) {
    const auto ch = view.TryLoad<rex::u8>(addr);
    if (!ch || *ch == 0u || *ch < 32u || *ch >= 127u) {
      break;
    }
    out[len++] = static_cast<char>(*ch);
  }
  out[len] = '\0';
  return len > 0;
}
}  // namespace

// Live ~button token observer at REAL ParseTildeToken ENTRY (0x825B6CC8, BEFORE __savegprlr_22).
// Previously hooked at 0x825B6CDC reading ctx.r31 — broken because wos_manifest.toml sets
// non_volatile_as_local=true, leaving ctx.r31 stale (0x7010F160 garbage in run 011!).
// At entry 0x825B6CC8, ctx.r3 is guaranteed to hold the exact input token pointer via MemoryView.
REX_MIDASM_HOOK(WoSOnParseTildeToken, (PPCContext& ctx)) {
  rex::kernel::ThreadState* thread = rex::kernel::ThreadState::Get();
  if (!thread || !thread->GetAddressSpace()) {
    return;
  }
  const rex::kernel::MemoryView view(*thread->GetAddressSpace());
  const uint32_t tok_va = ctx.r3.u32;
  if (tok_va < 0x00010000u || tok_va > 0xFFFFFF80u) {
    return;
  }
  const auto first_ch = view.TryLoad<rex::u8>(tok_va);
  if (!first_ch || *first_ch != '~') {
    return;
  }
  char tok[28] = {};
  for (size_t i = 0; i + 1 < sizeof(tok); ++i) {
    const auto ch = view.TryLoad<rex::u8>(tok_va + static_cast<uint32_t>(i));
    if (!ch || *ch == 0u || *ch == ' ' || *ch == ',' || *ch == ')' || *ch == ']' || *ch == '.') {
      break;
    }
    tok[i] = static_cast<char>(*ch);
  }
  char sentence[192] = {};
  if (!ReadGuestAsciiWindowView(view, tok_va, sentence, sizeof(sentence))) {
    return;
  }
  if (RememberUniqueDiagHash(HashAscii(sentence))) {
    REXLOG_INFO("wos: tilde seen tok='{}' txt='{}'", tok, sentence);
  }
  const int64_t now_ms = SteadyNowMs();
  int32_t bid = -1;
  const char* label = nullptr;
  const wos::hooks::TildePromptKind kind =
      wos::hooks::ClassifyTildePrompt(sentence, tok, &bid, &label);
  if (kind == wos::hooks::TildePromptKind::kLoadingTip) {
    g_loading_tip_seen_ms.store(now_ms, std::memory_order_release);
    static int64_t s_last_load_log = 0;
    if (now_ms - s_last_load_log > 2000) {
      s_last_load_log = now_ms;
      REXLOG_INFO("wos: tilde loading tip detected tok='{}' txt='{}'", tok, sentence);
    }
    return;
  }
  if (kind == wos::hooks::TildePromptKind::kQte && bid >= 0) {
    const int32_t prev_bid = g_tilde_qte_btn_id.exchange(bid, std::memory_order_release);
    g_tilde_qte_label.store(label, std::memory_order_release);
    const int64_t prev_ms = g_tilde_qte_seen_ms.exchange(now_ms, std::memory_order_release);
    if (prev_bid != bid || (now_ms - prev_ms) > 1000) {
      REXLOG_INFO("wos: tilde qte detected btn={} label='{}' tok='{}' txt='{}'", bid,
                  label ? label : "", tok, sentence);
    }
  }
}
REX_MIDASM_AT(WoSOnParseTildeToken, 0x825B6CC8, before, ctx);

// Inline prompt icon alignment fix at 0x826111C8 (THE only vt[93] IGO3DText::DrawGlyph call inside
// the text engine, 0x82610C00..0x82611280).
// Proven by main.66 disassembly & screenshots:
//   - glyph_advance (0x825D2F70 @ 0x825D3000) & DrawString (0x825D38BC) use g3c = *(0x82DBBF44)
//     which is hardcoded to 1.333333 (16:9 / 4:3).
//   - At 0x826111B0, DrawGlyph receives f3 = cursor_x * g3c (still calibrated to 16:9!).
//   - Under ultrawide Hor+ (e.g. 2712x1220 = 2.2230), DrawString X spans 2.2230 / 1.7778 = 1.2504x
//     wider than DrawGlyph's 16:9 off_x, shifting inline icons left to ~0.7997x of (gap - start)
//     on BOTH short ("Quickly pres[B]") and long ("Use [LS]" in f_swing.png) sentences.
// Scale ONLY ctx.f3.f64 by (aspect / (16/9)) right before vt[93] — never mutates global g3c!
REX_MIDASM_HOOK(WoSInlineGlyphOffsetFix, (PPCContext& ctx)) {
  rex::kernel::ThreadState* thread = rex::kernel::ThreadState::Get();
  if (!thread || !thread->GetAddressSpace()) {
    return;
  }
  const rex::kernel::MemoryView view(*thread->GetAddressSpace());
  const float f3_in = static_cast<float>(ctx.f3.f64);
  if (!(std::fabs(f3_in) > 0.01f)) {
    return;  // Ignore Main Menu legend glyphs with off_x == 0.00.
  }
  const float aspect = g_camera_aspect_override.load(std::memory_order_relaxed);
  constexpr double kBase16x9 = 16.0 / 9.0;
  bool adjusted = false;
  if (aspect > static_cast<float>(kBase16x9) + 0.01f && aspect < 5.0f) {
    ctx.f3.f64 = ctx.f3.f64 * (static_cast<double>(aspect) / kBase16x9);
    adjusted = true;
  }
  const auto ch = (ctx.r5.u32 >= 0x00010000u) ? view.TryLoad<rex::u8>(ctx.r5.u32) : std::nullopt;
  const uint32_t q_off = static_cast<uint32_t>(std::max(0L, std::lround(std::fabs(f3_in) * 2.0f)));
  const uint32_t key = (static_cast<uint32_t>(ch.value_or(0u)) << 24) ^ q_off;
  static std::array<std::atomic<uint32_t>, 8> s_seen_glyphs{};
  static std::atomic<int> s_glyph_logs{0};
  bool is_new = false;
  for (auto& slot : s_seen_glyphs) {
    const uint32_t v = slot.load(std::memory_order_relaxed);
    if (v == key) {
      break;
    }
    if (v == 0u) {
      uint32_t expected = 0u;
      if (slot.compare_exchange_strong(expected, key, std::memory_order_relaxed)) {
        is_new = true;
        break;
      }
    }
  }
  if (is_new && s_glyph_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
    float g3c = 0.0f;
    float tscale = 0.0f;
    (void)TryReadGuestF32(view, 0x82DBBF44u, &g3c);
    (void)TryReadGuestF32(view, ctx.r3.u32 + 28u, &tscale);
    REXLOG_INFO(
        "wos: inline glyph ch=0x{:02X} base=({:.2f},{:.2f}) off_x={:.2f}->{:.2f} aspect={:.4f} "
        "g3c={:.4f} tscale={:.4f} adj={}",
        ch.value_or(0u), ctx.f1.f64, ctx.f2.f64, f3_in, ctx.f3.f64, aspect, g3c, tscale,
        adjusted ? 1 : 0);
  }
}
REX_MIDASM_AT(WoSInlineGlyphOffsetFix, 0x826111C8, before, ctx);

// True Hor+ 3D camera projection aspect override.
// Disassembly of 0x82914230 proves TWO distinct branches:
//   - Perspective (cam+0x3E0 == 1): reads cam+0x4B8 at 0x8291439C (`lfs f10, 1208(r31)`),
//     builds frustum planes, then calls 0x82912AD0 at 0x8291442C with f1=1/half_w, f2=1/half_h!
//   - Ortho (cam+0x3E0 != 1): reads cam+0x4B8 at 0x82914598 (`lfs f13, 1208(r31)`),
//     then calls 0x82912B70 at 0x829145B4 with f1=1/half_w, f2=1/half_h!
// Overriding BOTH the read sites AND enforcing f1 = f2 / aspect right before 0x82912AD0 guarantees
// m[1][1]/m[0][0] == panel_w/panel_h on every widescreen camera (ignoring 1:1 shadow/cube cams)
// even with wos_manifest.toml's non_argument_as_local=true.
static void LogCameraAspectApplied(std::atomic<float>& site_logged, const char* site,
                                   float aspect) noexcept {
  const float prev = site_logged.load(std::memory_order_relaxed);
  if (prev == 0.0f || (aspect > prev + 0.01f) || (aspect < prev - 0.01f)) {
    site_logged.store(aspect, std::memory_order_relaxed);
    REXLOG_INFO("wos: 3D proj aspect applied ({}) -> {:.4f} (m[1][1]/m[0][0] Hor+)", site, aspect);
  }
}

static bool IsWidescreenAspectValue(double v) noexcept {
  return std::isfinite(v) && v >= 1.60 && v <= 2.55;
}

// Record each unique quantized aspect ratio (1/100 step) at most once per site (max 4 entries).
// Eliminates per-frame log spam when 1.0000 shadow/cube cameras alternate with 2.2230 gameplay.
static bool RememberUniqueRatio(std::array<std::atomic<uint32_t>, 4>& seen, double ratio) noexcept {
  if (!std::isfinite(ratio) || ratio <= 0.0) {
    return false;
  }
  const uint32_t q = static_cast<uint32_t>(std::max(1L, std::lround(ratio * 100.0)));
  for (auto& slot : seen) {
    const uint32_t v = slot.load(std::memory_order_relaxed);
    if (v == q) {
      return false;
    }
    if (v == 0u) {
      uint32_t expected = 0u;
      if (slot.compare_exchange_strong(expected, q, std::memory_order_relaxed)) {
        return true;
      }
      if (expected == q) {
        return false;
      }
    }
  }
  return false;
}

REX_MIDASM_HOOK(WoSCameraAspectStoreF0_16x9, (PPCContext& ctx)) {
  const float aspect = g_camera_aspect_override.load(std::memory_order_relaxed);
  if (aspect > 0.5f && aspect < 5.0f) {
    static std::atomic<float> s_logged{0.0f};
    ctx.f0.f64 = static_cast<double>(aspect);
    LogCameraAspectApplied(s_logged, "0x82915FC4", aspect);
  }
}
REX_MIDASM_AT(WoSCameraAspectStoreF0_16x9, 0x82915FC4, before, ctx);

REX_MIDASM_HOOK(WoSCameraAspectStoreF0_4x3, (PPCContext& ctx)) {
  const float aspect = g_camera_aspect_override.load(std::memory_order_relaxed);
  if (aspect > 0.5f && aspect < 5.0f) {
    static std::atomic<float> s_logged{0.0f};
    ctx.f0.f64 = static_cast<double>(aspect);
    LogCameraAspectApplied(s_logged, "0x82915FF8", aspect);
  }
}
REX_MIDASM_AT(WoSCameraAspectStoreF0_4x3, 0x82915FF8, before, ctx);

REX_MIDASM_HOOK(WoSCameraAspectStoreF1, (PPCContext& ctx)) {
  const float aspect = g_camera_aspect_override.load(std::memory_order_relaxed);
  if (aspect > 0.5f && aspect < 5.0f && IsWidescreenAspectValue(ctx.f1.f64)) {
    static std::atomic<float> s_logged{0.0f};
    ctx.f1.f64 = static_cast<double>(aspect);
    LogCameraAspectApplied(s_logged, "0x829152B0", aspect);
  }
}
REX_MIDASM_AT(WoSCameraAspectStoreF1, 0x829152B0, before, ctx);

// REAL 3D perspective camera aspect read (cam+0x3E0 == 1) before frustum plane computation.
REX_MIDASM_HOOK(WoSCameraPerspAspectReadF10, (PPCContext& ctx)) {
  const float aspect = g_camera_aspect_override.load(std::memory_order_relaxed);
  if (aspect > 0.5f && aspect < 5.0f && IsWidescreenAspectValue(ctx.f10.f64)) {
    static std::atomic<float> s_logged{0.0f};
    ctx.f10.f64 = static_cast<double>(aspect);
    LogCameraAspectApplied(s_logged, "0x8291439C-persp", aspect);
  }
}
REX_MIDASM_AT(WoSCameraPerspAspectReadF10, 0x8291439C, after, ctx);

// Mathematical proof & final guarantee at call to real perspective builder 0x82912AD0 (0x8291442C).
REX_MIDASM_HOOK(WoSCameraPerspMatrixEnforce, (PPCContext& ctx)) {
  const float target = g_camera_aspect_override.load(std::memory_order_relaxed);
  const double f1 = ctx.f1.f64;
  const double f2 = ctx.f2.f64;
  if (!(std::fabs(f1) > 1e-6 && std::fabs(f2) > 1e-6 && target > 0.5f && target < 5.0f)) {
    return;
  }
  const double before_ratio = f2 / f1;
  bool enforced = false;
  if (IsWidescreenAspectValue(before_ratio) &&
      std::fabs(before_ratio - static_cast<double>(target)) > 0.01) {
    ctx.f1.f64 = f2 / static_cast<double>(target);
    enforced = true;
  }
  const double after_ratio = f2 / ctx.f1.f64;
  static std::array<std::atomic<uint32_t>, 4> s_seen_persp{};
  if (RememberUniqueRatio(s_seen_persp, after_ratio)) {
    REXLOG_INFO(
        "wos: 3D persp matrix (0x8291442C) m[1][1]/m[0][0] {:.4f} -> {:.4f} (target={:.4f} "
        "enf={} f1={:.4f} f2={:.4f} near={:.3f} far={:.1f})",
        before_ratio, after_ratio, target, enforced ? 1 : 0, ctx.f1.f64, f2, ctx.f3.f64,
        ctx.f4.f64);
  }
}
REX_MIDASM_AT(WoSCameraPerspMatrixEnforce, 0x8291442C, before, ctx);

REX_MIDASM_HOOK(WoSCameraProjAspectReadF13, (PPCContext& ctx)) {
  const float aspect = g_camera_aspect_override.load(std::memory_order_relaxed);
  if (aspect > 0.5f && aspect < 5.0f && IsWidescreenAspectValue(ctx.f13.f64)) {
    static std::atomic<float> s_logged{0.0f};
    ctx.f13.f64 = static_cast<double>(aspect);
    LogCameraAspectApplied(s_logged, "0x82914598-ortho", aspect);
  }
}
REX_MIDASM_AT(WoSCameraProjAspectReadF13, 0x82914598, after, ctx);

// Read-only diagnostic proving ortho/HUD matrix m[1][1]/m[0][0] at 0x829145B4 (bl 0x82912B70).
REX_MIDASM_HOOK(WoSCameraOrthoMatrixLog, (PPCContext& ctx)) {
  if (!(std::fabs(ctx.f1.f64) > 1e-6 && std::fabs(ctx.f2.f64) > 1e-6)) {
    return;
  }
  const double ratio = ctx.f2.f64 / ctx.f1.f64;
  static std::array<std::atomic<uint32_t>, 4> s_seen_ortho{};
  if (RememberUniqueRatio(s_seen_ortho, ratio)) {
    REXLOG_INFO("wos: ortho matrix (0x829145B4) m[1][1]/m[0][0]={:.4f} (f1={:.4f} f2={:.4f})",
                ratio, ctx.f1.f64, ctx.f2.f64);
  }
}
REX_MIDASM_AT(WoSCameraOrthoMatrixLog, 0x829145B4, before, ctx);

// Only other reader of 0x8206E73C (16:9) in default.xex: 2D HUD/viewport aspect setup (0x828A1D5C).
REX_MIDASM_HOOK(WoSHudViewportAspect16x9, (PPCContext& ctx)) {
  const float aspect = g_camera_aspect_override.load(std::memory_order_relaxed);
  if (aspect > 0.5f && aspect < 5.0f && IsWidescreenAspectValue(ctx.f13.f64)) {
    static std::atomic<float> s_logged{0.0f};
    ctx.f13.f64 = static_cast<double>(aspect);
    LogCameraAspectApplied(s_logged, "0x828A1D5C-hud", aspect);
  }
}
REX_MIDASM_AT(WoSHudViewportAspect16x9, 0x828A1D5C, after, ctx);

// Only writer of 0x82CDB470 (9/16 .data live inverse aspect) at boot/mode switch (0x8290B3FC).
// Overwrite guest memory directly after `stfs f0, -19344(r10)` to avoid non_argument_as_local f0.
REX_MIDASM_HOOK(WoSInvAspectLiveSync, (PPCContext& ctx)) {
  (void)ctx;
  const float aspect = g_camera_aspect_override.load(std::memory_order_relaxed);
  if (!(aspect > 0.5f && aspect < 5.0f)) {
    return;
  }
  rex::kernel::GuestMemory* mem = REX_GUEST_MEMORY();
  if (!mem) {
    return;
  }
  const float inv = 1.0f / aspect;
  (void)mem->Store<rex::be_f32>(wos::hooks::guest_addrs::kInvAspectRatioLiveAddr,
                                rex::be_f32(inv));
  static std::atomic<float> s_logged{0.0f};
  const float prev = s_logged.load(std::memory_order_relaxed);
  if (prev == 0.0f || std::fabs(inv - prev) > 0.01f) {
    s_logged.store(inv, std::memory_order_relaxed);
    REXLOG_INFO("wos: inv aspect applied (0x8290B3FC -> 0x82CDB470) -> {:.4f}", inv);
  }
}
REX_MIDASM_AT(WoSInvAspectLiveSync, 0x8290B3FC, after, ctx);

// ---------------------------------------------------------------------------
// Lock-free 64-entry QTE event ring buffer (IGO3DFaceButtonSystem hooks, Doc 03 §2 & §4).
// All hooks sit at function ENTRY (before) reading ONLY PPC argument registers r3..r7
// (safe under non_volatile_as_local=true). Zero mutexes, zero allocations.
// ---------------------------------------------------------------------------
namespace {
constexpr uint32_t kQteRingSize = 64u;
constexpr uint32_t kQteRingMask = kQteRingSize - 1u;
wos::hooks::QteEvent g_qte_ring[kQteRingSize]{};
std::atomic<uint32_t> g_qte_write_idx{0};
std::atomic<uint32_t> g_qte_read_idx{0};

void PushQteEvent(const wos::hooks::QteEvent& ev) noexcept {
  const uint32_t w = g_qte_write_idx.load(std::memory_order_relaxed);
  const uint32_t r = g_qte_read_idx.load(std::memory_order_acquire);
  if ((w - r) >= kQteRingSize) {
    // Ring full: drop oldest by advancing read index is unsafe from writer; drop newest instead.
    return;
  }
  g_qte_ring[w & kQteRingMask] = ev;
  g_qte_write_idx.store(w + 1u, std::memory_order_release);
}
}  // namespace

// ShowButton(btn_sys, btn_id 0..11, scale_p1, p2) -> serial_handle (0x82633698)
REX_MIDASM_HOOK(WoSQteShowButton, (PPCContext& ctx)) {
  const int32_t btn_id = static_cast<int32_t>(ctx.r4.s32);
  if (btn_id < 0 || btn_id > 11) {
    return;
  }
  wos::hooks::QteEvent ev{};
  ev.kind = wos::hooks::QteEventKind::kShow;
  ev.btn_id = btn_id;
  ev.timestamp_ms = SteadyNowMs();
  PushQteEvent(ev);
}
REX_MIDASM_AT(WoSQteShowButton, 0x82633698, before, ctx);

// ClearAllButtons(btn_sys) (0x8260A010)
REX_MIDASM_HOOK(WoSQteClearAllButtons, (PPCContext& ctx)) {
  (void)ctx;
  wos::hooks::QteEvent ev{};
  ev.kind = wos::hooks::QteEventKind::kClearAll;
  ev.timestamp_ms = SteadyNowMs();
  PushQteEvent(ev);
}
REX_MIDASM_AT(WoSQteClearAllButtons, 0x8260A010, before, ctx);

// RemoveGameButton(btn_sys, serial_handle) (0x82609F38)
REX_MIDASM_HOOK(WoSQteRemoveButton, (PPCContext& ctx)) {
  wos::hooks::QteEvent ev{};
  ev.kind = wos::hooks::QteEventKind::kRemove;
  ev.serial = static_cast<int32_t>(ctx.r4.s32);
  ev.timestamp_ms = SteadyNowMs();
  PushQteEvent(ev);
}
REX_MIDASM_AT(WoSQteRemoveButton, 0x82609F38, before, ctx);

// SetButtonAnimStyle(btn_sys, serial_handle, anim_id 0..22, loop, param) (0x825FF710)
REX_MIDASM_HOOK(WoSQteSetButtonAnimStyle, (PPCContext& ctx)) {
  const int32_t serial = static_cast<int32_t>(ctx.r4.s32);
  const int32_t anim_id = static_cast<int32_t>(ctx.r5.s32);
  if (anim_id < 0 || anim_id > 22) {
    return;
  }
  wos::hooks::QteEvent ev{};
  ev.kind = wos::hooks::QteEventKind::kStyle;
  ev.serial = serial;
  ev.anim_id = anim_id;
  ev.loop = static_cast<uint8_t>(ctx.r6.u32 != 0u ? 1u : 0u);
  ev.timestamp_ms = SteadyNowMs();
  PushQteEvent(ev);
}
REX_MIDASM_AT(WoSQteSetButtonAnimStyle, 0x825FF710, before, ctx);

// ShowXOverButton(btn_sys, ...) (0x825FFCD8) — red "X" wrong/cancelled overlay.
REX_MIDASM_HOOK(WoSQteShowXOverButton, (PPCContext& ctx)) {
  wos::hooks::QteEvent ev{};
  ev.kind = wos::hooks::QteEventKind::kShowX;
  ev.serial = static_cast<int32_t>(ctx.r4.s32);
  ev.x_rejected = 1u;
  ev.timestamp_ms = SteadyNowMs();
  PushQteEvent(ev);
}
REX_MIDASM_AT(WoSQteShowXOverButton, 0x825FFCD8, before, ctx);

namespace wos::hooks {

uint32_t DrainQteEvents(QteEvent* out_events, uint32_t max_events) noexcept {
  if (!out_events || max_events == 0u) {
    return 0u;
  }
  uint32_t count = 0u;
  uint32_t r = g_qte_read_idx.load(std::memory_order_relaxed);
  const uint32_t w = g_qte_write_idx.load(std::memory_order_acquire);
  while (r != w && count < max_events) {
    out_events[count++] = g_qte_ring[r & kQteRingMask];
    ++r;
  }
  if (count > 0u) {
    g_qte_read_idx.store(r, std::memory_order_release);
  }
  return count;
}

bool QueryLiveTildeQte(int64_t now_ms, int32_t* out_button_id, const char** out_label) noexcept {
  const int64_t seen = g_tilde_qte_seen_ms.load(std::memory_order_acquire);
  if (seen == 0 || now_ms < seen || (now_ms - seen) > 600) {
    return false;
  }
  const int32_t bid = g_tilde_qte_btn_id.load(std::memory_order_acquire);
  if (bid < 0) {
    return false;
  }
  if (out_button_id) *out_button_id = bid;
  if (out_label) *out_label = g_tilde_qte_label.load(std::memory_order_acquire);
  return true;
}

bool IsLiveLoadingTipVisible(int64_t now_ms) noexcept {
  const int64_t seen = g_loading_tip_seen_ms.load(std::memory_order_acquire);
  return seen != 0 && now_ms >= seen && (now_ms - seen) <= 450;
}

void SetCameraAspectOverride(float aspect) noexcept {
  if (aspect > 0.5f && aspect < 5.0f) {
    g_camera_aspect_override.store(aspect, std::memory_order_relaxed);
  }
}

float GetCameraAspectOverride() noexcept {
  return g_camera_aspect_override.load(std::memory_order_relaxed);
}

}  // namespace wos::hooks

// Executes queued UI actions safely on the guest thread inside PauseRoot::Update (0x826004B0):
//   - RequestPlayUiSfx: Chuck::FireEvent(&hash, 0x10000000, &empty_hash) (REA/15 §6)
//   - RequestUpgradePurchase: UpgradeMgr::CanPurchase (0x82851AA8) + Purchase (0x828614A0)
//   - RequestClosePauseMenu: PauseRoot::Hide (0x82600AE0), unpausing game cleanly for both
//     touch and physical controllers.
namespace {

inline constexpr uint32_t kGuestStringHashAddr = 0x829C4E28u;
inline constexpr uint32_t kGuestChuckFireEventAddr = 0x828280F8u;
inline constexpr uint32_t kGuestUpgradeCanPurchaseAddr = 0x82851AA8u;
inline constexpr uint32_t kGuestUpgradePurchaseAddr = 0x828614A0u;
inline constexpr uint32_t kGuestPauseRootHideAddr = 0x82600AE0u;

void GuestFireUiSfx(PPCContext& ctx, uint8_t* base, const char* event_name) noexcept {
  if (!event_name || event_name[0] == '\0') return;
  PPCFunc* const hash_fn = rex::ppc::ResolveFunction(kGuestStringHashAddr);
  PPCFunc* const fire_fn = rex::ppc::ResolveFunction(kGuestChuckFireEventAddr);
  if (!hash_fn || !fire_fn) return;

  const uint32_t sp = (ctx.r1.u32 - 192u) & ~15u;
  const uint32_t ev_hash = sp + 96u;
  const uint32_t empty_hash = sp + 100u;
  const uint32_t name_buf = sp + 112u;
  size_t len = 0;
  while (event_name[len] != '\0' && len < 63u) {
    base[name_buf + len] = static_cast<uint8_t>(event_name[len]);
    ++len;
  }
  base[name_buf + len] = 0;

  ctx.r1.u64 = sp;
  ctx.r3.u64 = empty_hash;
  ctx.r4.u64 = 0u;
  ctx.r5.u64 = 0u;
  ctx.r6.u64 = 0u;
  hash_fn(ctx, base);

  ctx.r3.u64 = ev_hash;
  ctx.r4.u64 = 0u;
  ctx.r5.u64 = name_buf;
  ctx.r6.u64 = 0u;
  hash_fn(ctx, base);

  ctx.r3.u64 = ev_hash;
  ctx.r4.u64 = 0x10000000u;
  ctx.r5.u64 = empty_hash;
  fire_fn(ctx, base);
}

}  // namespace

REX_MIDASM_BRANCH(WoSPauseHubGuestTick, (PPCContext& ctx, PPCRegister& r31)) {
  const bool want_close = wos::hooks::TakePendingClosePauseMenu();
  const int32_t buy_idx = wos::hooks::TakePendingUpgradePurchase();
  const char* sfx_name = wos::hooks::TakePendingUiSfx();
  if (!want_close && buy_idx < 0 && sfx_name == nullptr) {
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
  const uint32_t pause_root = r31.u32;
  if (!wos::hooks::IsPlausibleGuestPtr(pause_root)) {
    return false;
  }

  const wos::hooks::SavedVolatileRegs saved = wos::hooks::SaveVolatile(ctx);
  const double saved_f1 = ctx.f1.f64;

  if (buy_idx >= 0) {
    const auto upg_mgr = view.TryLoad<rex::u32>(wos::hooks::guest_addrs::kUpgradeMgrPtr);
    PPCFunc* const can_fn = rex::ppc::ResolveFunction(kGuestUpgradeCanPurchaseAddr);
    PPCFunc* const buy_fn = rex::ppc::ResolveFunction(kGuestUpgradePurchaseAddr);
    bool bought = false;
    if (upg_mgr && wos::hooks::IsPlausibleGuestPtr(*upg_mgr) && can_fn && buy_fn) {
      const uint32_t sp = (ctx.r1.u32 - 128u) & ~15u;
      ctx.r1.u64 = sp;
      ctx.r3.u64 = *upg_mgr;
      ctx.r4.u64 = static_cast<uint32_t>(buy_idx);
      can_fn(ctx, base);
      if ((ctx.r3.u32 & 0xFFu) != 0u) {
        ctx.r1.u64 = sp;
        ctx.r3.u64 = *upg_mgr;
        ctx.r4.u64 = static_cast<uint32_t>(buy_idx);
        ctx.r5.u64 = 0u;
        buy_fn(ctx, base);
        bought = true;
      }
    }
    wos::hooks::RequestPauseDataRefresh();
    GuestFireUiSfx(ctx, base, bought ? "ui_upgrade_purchase" : "ui_button_deny");
    ctx.r1.u64 = saved.r1;
  }

  if (sfx_name != nullptr) {
    GuestFireUiSfx(ctx, base, sfx_name);
    ctx.r1.u64 = saved.r1;
  }

  if (want_close) {
    PPCFunc* const hide_fn = rex::ppc::ResolveFunction(kGuestPauseRootHideAddr);
    if (hide_fn) {
      ctx.r1.u64 = saved.r1;
      ctx.r3.u64 = pause_root;
      hide_fn(ctx, base);
      wos::hooks::RestoreVolatile(ctx, saved);
      ctx.f1.f64 = saved_f1;
      return true;
    }
  }

  wos::hooks::RestoreVolatile(ctx, saved);
  ctx.f1.f64 = saved_f1;
  return false;
}
REX_MIDASM_AT(WoSPauseHubGuestTick, 0x826004D0, before, 0x826007FC, ctx, r31);

// Zeroes polled XINPUT_GAMEPAD bytes (r31 + 0x0C..0x17, 12 bytes) right after XInputGetState
// returns inside XenonPad::Update (0x8290B728) while our Pause Hub owns input, so neither physical
// controllers nor touch inputs can leak into the hidden native Xbox 360 Pause Menu.
REX_MIDASM_HOOK(WoSPauseHubSwallowPad, (PPCRegister& r31)) {
  if (!wos::hooks::IsPauseHubInputBlocked()) {
    return;
  }
  rex::kernel::ThreadState* thread = rex::kernel::ThreadState::Get();
  if (!thread || !thread->GetAddressSpace()) {
    return;
  }
  const uint32_t pad_ptr = r31.u32 + 0x0Cu;
  if (!wos::hooks::IsPlausibleGuestPtr(pad_ptr)) {
    return;
  }
  uint8_t* const base = thread->GetAddressSpace()->GetVirtualMembase();
  if (base) {
    std::memset(base + pad_ptr, 0, 12u);
  }
}
REX_MIDASM_AT(WoSPauseHubSwallowPad, 0x8290B7A0, before, r31);
