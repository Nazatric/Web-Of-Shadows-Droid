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

bool ContainsAscii(const char* haystack, const char* needle) noexcept {
  return haystack && needle && std::strstr(haystack, needle) != nullptr;
}

bool StartsWithAscii(const char* s, const char* prefix) noexcept {
  return s && prefix && std::strncmp(s, prefix, std::strlen(prefix)) == 0;
}

bool ReadGuestAsciiWindow(const rex::kernel::GuestMemory& mem, uint32_t ptr, char* out,
                          size_t cap) noexcept {
  if (!out || cap < 16 || ptr < 0x00010000u || ptr > 0xFFFFFF80u) {
    return false;
  }
  uint32_t start = ptr;
  for (int i = 0; i < 48 && start > 0x00010000u; ++i) {
    auto ch = mem.Load<rex::u8>(start - 1u);
    if (!ch || *ch < 32u || *ch >= 127u) {
      break;
    }
    --start;
  }
  size_t len = 0;
  for (uint32_t addr = start; len + 1 < cap && addr < 0xFFFFFFFCu; ++addr) {
    auto ch = mem.Load<rex::u8>(addr);
    if (!ch || *ch == 0u || *ch < 32u || *ch >= 127u) {
      break;
    }
    out[len++] = static_cast<char>(*ch);
  }
  out[len] = '\0';
  return len > 0;
}

int32_t ParseTildeButtonId(const char* tok, const char** out_label) noexcept {
  using namespace wos::hooks::guest_addrs;
  if (StartsWithAscii(tok, "~circle")) {
    if (out_label) *out_label = "WEB SHOT";
    return kGameBtnB;
  }
  if (StartsWithAscii(tok, "~swing") || StartsWithAscii(tok, "~r2")) {
    if (out_label) *out_label = "WEB-ZIP";
    return kGameBtnRT;
  }
  if (StartsWithAscii(tok, "~l2") || StartsWithAscii(tok, "~senses")) {
    if (out_label) *out_label = "SENSE";
    return kGameBtnLT;
  }
  if (StartsWithAscii(tok, "~square") || StartsWithAscii(tok, "~attack")) {
    if (out_label) *out_label = "MASH";
    return kGameBtnX;
  }
  if (StartsWithAscii(tok, "~triangle") || StartsWithAscii(tok, "~counter")) {
    if (out_label) *out_label = "STRIKE";
    return kGameBtnY;
  }
  if (StartsWithAscii(tok, "~jump") || StartsWithAscii(tok, "~cross")) {
    if (out_label) *out_label = "JUMP";
    return kGameBtnA;
  }
  if (StartsWithAscii(tok, "~l1")) {
    if (out_label) *out_label = "SPRINT";
    return kGameBtnLB;
  }
  if (StartsWithAscii(tok, "~r1")) {
    if (out_label) *out_label = "CLIMB";
    return kGameBtnRB;
  }
  return -1;
}
}  // namespace

// Live ~button token observer at REAL ParseTildeToken (0x825B6CC8, 9 callers including font draw
// loops 0x825bb90c, 0x8260f768, 0x826110f0; previously mis-hooked at 0x825BC0C8!).
// Detects scripted QTE prompts ("Quickly press ~circle to save civilians", "Quickly press ~circle
// to shoot Webs", "Tap ~swing once to Web-Zip") even when cs=1/1 or IGO3DFaceButtonSystem stays
// idle, AND detects active loading tips ("Target-Lock ... civilians, then press").
REX_MIDASM_HOOK(WoSOnParseTildeToken, (PPCContext& ctx)) {
  rex::kernel::GuestMemory* mem = REX_GUEST_MEMORY();
  if (!mem) {
    return;
  }
  const uint32_t tok_va = ctx.r31.u32;
  char tok[24] = {};
  for (size_t i = 0; i + 1 < sizeof(tok); ++i) {
    auto ch = mem->Load<rex::u8>(tok_va + static_cast<uint32_t>(i));
    if (!ch || *ch == 0u || *ch == ' ') {
      break;
    }
    tok[i] = static_cast<char>(*ch);
  }
  static std::atomic<int> s_diag_calls{0};
  if (s_diag_calls.fetch_add(1, std::memory_order_relaxed) < 8) {
    char snippet[48] = {};
    for (size_t i = 0; i + 1 < sizeof(snippet); ++i) {
      auto ch = mem->Load<rex::u8>(tok_va + static_cast<uint32_t>(i));
      if (!ch || *ch == 0u) break;
      snippet[i] = (*ch >= 32u && *ch < 127u) ? static_cast<char>(*ch) : '.';
    }
    REXLOG_INFO("wos: tilde hook fired va=0x{:08X} tok='{}' snip='{}'", tok_va, tok, snippet);
  }
  if (tok[0] != '~') {
    return;
  }
  char sentence[160] = {};
  if (!ReadGuestAsciiWindow(*mem, tok_va, sentence, sizeof(sentence))) {
    return;
  }
  // Ignore Main Menu legend strings and passive swing tutorial completely.
  if (ContainsAscii(sentence, "NAVIGATE") || ContainsAscii(sentence, "STORAGE DEVICE") ||
      ContainsAscii(sentence, "swing farther")) {
    return;
  }
  const int64_t now_ms = SteadyNowMs();
  if (ContainsAscii(sentence, "Target-Lock") || ContainsAscii(sentence, "LOADING") ||
      ContainsAscii(sentence, "civilians, then press")) {
    g_loading_tip_seen_ms.store(now_ms, std::memory_order_release);
    static int64_t s_last_load_log = 0;
    if (now_ms - s_last_load_log > 2000) {
      s_last_load_log = now_ms;
      REXLOG_INFO("wos: tilde loading tip detected tok='{}' txt='{}'", tok, sentence);
    }
    return;
  }
  const bool is_qte_phrase =
      ContainsAscii(sentence, "Quickly ") || ContainsAscii(sentence, "Rapidly ") ||
      ContainsAscii(sentence, "to save civilians") || ContainsAscii(sentence, "to shoot Webs") ||
      ContainsAscii(sentence, "to Web-Zip") || ContainsAscii(sentence, "Tap ~swing") ||
      ContainsAscii(sentence, "Tap ~r2");
  if (!is_qte_phrase) {
    return;
  }
  const char* label = nullptr;
  const int32_t bid = ParseTildeButtonId(tok, &label);
  if (bid >= 0) {
    if (ContainsAscii(sentence, "save civilians")) {
      label = "SAVE";
    }
    const int32_t prev_bid = g_tilde_qte_btn_id.exchange(bid, std::memory_order_release);
    g_tilde_qte_label.store(label, std::memory_order_release);
    const int64_t prev_ms = g_tilde_qte_seen_ms.exchange(now_ms, std::memory_order_release);
    if (prev_bid != bid || (now_ms - prev_ms) > 1000) {
      REXLOG_INFO("wos: tilde qte detected btn={} label='{}' tok='{}' txt='{}'", bid,
                  label ? label : "", tok, sentence);
    }
  }
}
REX_MIDASM_AT(WoSOnParseTildeToken, 0x825B6CDC, before, ctx);

// True Hor+ 3D camera projection aspect override (previously mis-hooked at 0x8291B3C4!).
// Disassembly of default.xex proves camera+0x4B8 (1208) is written at 0x82915FC4 (16:9),
// 0x82915FF8 (4:3), and 0x829152B0 (SetCameraAspect), and consumed by the perspective projection
// matrix builder at 0x82914598 (`lfs f13, 1208(r31)` -> `fmuls f12, f0, f13` -> `fdivs f1, 1, f12`
// -> `bl 0x82912b70`). Overriding ALL 4 sites keeps 3D Hor+ mathematically exact (m[1][1]/m[0][0]
// == panel_w/panel_h) while leaving 0x8206E73C at native 16:9 so inline glyphs never shift left.
static void LogCameraAspectApplied(std::atomic<float>& site_logged, const char* site,
                                   float aspect) noexcept {
  const float prev = site_logged.load(std::memory_order_relaxed);
  if (prev == 0.0f || (aspect > prev + 0.01f) || (aspect < prev - 0.01f)) {
    site_logged.store(aspect, std::memory_order_relaxed);
    REXLOG_INFO("wos: 3D proj aspect applied ({}) -> {:.4f} (m[1][1]/m[0][0] Hor+)", site, aspect);
  }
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
  if (aspect > 0.5f && aspect < 5.0f) {
    static std::atomic<float> s_logged{0.0f};
    ctx.f1.f64 = static_cast<double>(aspect);
    LogCameraAspectApplied(s_logged, "0x829152B0", aspect);
  }
}
REX_MIDASM_AT(WoSCameraAspectStoreF1, 0x829152B0, before, ctx);

REX_MIDASM_HOOK(WoSCameraProjAspectReadF13, (PPCContext& ctx)) {
  const float aspect = g_camera_aspect_override.load(std::memory_order_relaxed);
  if (aspect > 0.5f && aspect < 5.0f) {
    static std::atomic<float> s_logged{0.0f};
    ctx.f13.f64 = static_cast<double>(aspect);
    LogCameraAspectApplied(s_logged, "0x82914598", aspect);
  }
}
REX_MIDASM_AT(WoSCameraProjAspectReadF13, 0x82914598, after, ctx);

namespace wos::hooks {

bool QueryLiveTildeQte(int64_t now_ms, int32_t* out_button_id, const char** out_label) noexcept {
  const int64_t seen = g_tilde_qte_seen_ms.load(std::memory_order_acquire);
  if (seen == 0 || now_ms < seen || (now_ms - seen) > 350) {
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
