#include "hooks/game_state.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/kernel/guest_memory.h>
#include <rex/kernel/title_runtime.h>
#include <rex/logging/log_category.h>
#include <rex/title.h>
#include <rex/types.h>

#include "hooks/menu_options_hooks.h"
#include "wos/boot_clock.h"

namespace wos::hooks {

namespace {

std::mutex g_state_mutex;
GuestSnapshot g_snapshot{};
std::atomic<GameUiMode> g_mode{GameUiMode::kUnknown};
std::atomic<bool> g_in_options{false};
std::mutex g_aspect_mutex;
bool g_aspect_protected = false;
float g_last_aspect = 16.0f / 9.0f;

std::optional<uint32_t> TryLoadU32(const rex::kernel::GuestMemory& mem, uint32_t addr) noexcept {
  if (!IsPlausibleGuestPtr(addr)) {
    return std::nullopt;
  }
  auto res = mem.Load<rex::be_u32>(addr);
  if (!res) {
    return std::nullopt;
  }
  return static_cast<uint32_t>(*res);
}

std::optional<int32_t> TryLoadI32(const rex::kernel::GuestMemory& mem, uint32_t addr) noexcept {
  if (!IsPlausibleGuestPtr(addr)) {
    return std::nullopt;
  }
  auto res = mem.Load<rex::be_i32>(addr);
  if (!res) {
    return std::nullopt;
  }
  return static_cast<int32_t>(*res);
}

std::optional<uint8_t> TryLoadU8(const rex::kernel::GuestMemory& mem, uint32_t addr) noexcept {
  if (addr < guest_addrs::kGuestMin) {
    return std::nullopt;
  }
  auto res = mem.Load<rex::u8>(addr);
  if (!res) {
    return std::nullopt;
  }
  return *res;
}

bool IsWidgetVisible(const rex::kernel::GuestMemory& mem, uint32_t widget_ptr) noexcept {
  if (!IsPlausibleGuestPtr(widget_ptr)) {
    return false;
  }
  const auto flags = TryLoadU32(mem, widget_ptr + guest_addrs::kWidgetFlagsOffset);
  return flags.has_value() && (*flags & 1u) != 0u;
}

std::optional<uint32_t> ResolveOptionsStructPtr(const rex::kernel::GuestMemory& mem) noexcept {
  const auto mgr = TryLoadU32(mem, guest_addrs::kProfileGlobalsAddr);
  if (!mgr || !IsPlausibleGuestPtr(*mgr)) {
    return std::nullopt;
  }
  const auto wrapper = TryLoadU32(mem, *mgr + guest_addrs::kProfileOptionsWrapperOffset);
  if (!wrapper || !IsPlausibleGuestPtr(*wrapper)) {
    return std::nullopt;
  }
  const auto opts = TryLoadU32(mem, *wrapper + guest_addrs::kOptionsWrapperStructOffset);
  if (!opts || !IsPlausibleGuestPtr(*opts)) {
    return std::nullopt;
  }
  return *opts;
}

// Bytes this process has read/written through syscalls (from /proc/self/io) and the CPU ticks it
// has burned (utime+stime from /proc/self/stat). A loading screen that keeps reading is working;
// one whose counts do not move is waiting on something else. CPU ticks separate the two kinds of
// wait: climbing ticks mean a guest thread is spinning on a condition, flat ticks mean it is
// blocked (fence, thread, or a callback that is never run). Returns zeros where /proc is absent.
struct ProcIo {
  uint64_t read_chars = 0;
  uint64_t write_chars = 0;
  uint64_t cpu_ticks = 0;
  bool io_readable = false;  // false when /proc/self/io cannot be opened on this kernel
};

ProcIo SampleProcIo() noexcept {
  ProcIo io;
  std::ifstream file("/proc/self/io");
  if (file) {
    std::string key;
    uint64_t value = 0;
    while (file >> key >> value) {
      if (key == "rchar:") {
        io.read_chars = value;
        io.io_readable = true;
      } else if (key == "wchar:") {
        io.write_chars = value;
      }
    }
  }
  // /proc/self/stat is sampled regardless of /proc/self/io: some Android kernels hide the I/O
  // accounting file, and an early return here used to print `cpu+=0` for a process that was
  // burning four cores. `/proc/self/stat` has the comm field in parentheses (it may contain
  // spaces), so parse after the last ')': utime and stime are then fields 11 and 12.
  std::ifstream stat_file("/proc/self/stat");
  std::string line;
  if (stat_file && std::getline(stat_file, line)) {
    const std::size_t close = line.rfind(')');
    if (close != std::string::npos) {
      std::istringstream fields(line.substr(close + 1));
      std::string field;
      for (int index = 0; index < 13 && fields >> field; ++index) {
        if (index == 11 || index == 12) {
          io.cpu_ticks += std::strtoull(field.c_str(), nullptr, 10);
        }
      }
    }
  }
  return io;
}

// CPU ticks per host thread, busiest first, as "tid:name:ticks". The loading gate waits on a guest
// job, and a job that never completes is almost always a worker thread that spins or sleeps
// forever. Naming the busy threads separates "the loader thread is running but its work returns
// nothing" from "the loader thread is blocked and a different thread is spinning". Empty where
// /proc is absent.
std::string SampleThreadCpu() noexcept {
  struct Entry {
    int tid = 0;
    std::string name;
    uint64_t ticks = 0;
  };
  static std::unordered_map<int, uint64_t> last_ticks;
  std::vector<Entry> busy;
  std::error_code ec;
  const std::filesystem::path task_dir("/proc/self/task");
  for (auto it = std::filesystem::directory_iterator(task_dir, ec);
       !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
    const std::string dir_name = it->path().filename().string();
    const int tid = std::atoi(dir_name.c_str());
    if (tid <= 0) {
      continue;
    }
    std::ifstream stat_file(it->path() / "stat");
    std::string line;
    if (!stat_file || !std::getline(stat_file, line)) {
      continue;
    }
    const std::size_t open = line.find('(');
    const std::size_t close = line.rfind(')');
    if (open == std::string::npos || close == std::string::npos || close < open) {
      continue;
    }
    uint64_t ticks = 0;
    std::istringstream fields(line.substr(close + 1));
    std::string field;
    for (int index = 0; index < 13 && fields >> field; ++index) {
      if (index == 11 || index == 12) {
        ticks += std::strtoull(field.c_str(), nullptr, 10);
      }
    }
    const auto prev = last_ticks.find(tid);
    const uint64_t delta = prev == last_ticks.end() ? 0 : ticks - prev->second;
    last_ticks[tid] = ticks;
    if (delta == 0) {
      continue;
    }
    Entry entry;
    entry.tid = tid;
    entry.name = line.substr(open + 1, close - open - 1);
    entry.ticks = delta;
    busy.push_back(std::move(entry));
  }
  std::sort(busy.begin(), busy.end(),
            [](const Entry& a, const Entry& b) { return a.ticks > b.ticks; });
  std::string out;
  for (std::size_t index = 0; index < busy.size() && index < 4; ++index) {
    if (!out.empty()) {
      out += ' ';
    }
    out += std::to_string(busy[index].tid);
    out += ':';
    out += busy[index].name;
    out += ':';
    out += std::to_string(busy[index].ticks);
  }
  return out;
}

// The title's slot accessor 0x82675680 takes an index (0..15) and returns `base[index]`:
//   lis r11,0x82DC ; slwi r10,r3,2 ; lwz r11,-4704(r11) ; lwz r9,4(r11) ; lwzx r3,r9,r10
// so `base = *(0x82DBEDA0) + 4` is a fixed 16-entry table of pointers, and each entry is a
// different subsystem - they are not all load slots. Entry 9 is the streaming job manager: queue_load
// (0x826A62B0) reads the same table and takes `*(base + 0x24)` as the manager it passes to find_job.
// The state-4 load gate (0x828B6470) therefore polls `*(manager + 0x0C) -> * -> +0x18`, i.e. **the
// first job in the manager's list**, and only advances to state 5 when that word is 4. A job reaches
// 4 when its `vtable[0]` step returns `(r3 & 0xFF) == 0` (job tick 0x826A1470, state 2). The dump
// below prints that exact chain plus the job's vtable, step and first words, so a stall names the
// guest function that never finishes.
std::string DescribeLoadSlots(const rex::kernel::GuestMemory& mem) noexcept {
  constexpr uint32_t kSlotManagerGlobal = 0x82DBEDA0u;
  constexpr uint32_t kSlotArrayOffset = 4u;

  const auto manager = TryLoadU32(mem, kSlotManagerGlobal);
  const auto base = manager ? TryLoadU32(mem, *manager + kSlotArrayOffset) : std::nullopt;
  std::string out = "wos: load slots mgr=0x";
  char hex[16];
  std::snprintf(hex, sizeof(hex), "%08X", manager.value_or(0));
  out += hex;
  if (!base || !IsPlausibleGuestPtr(*base)) {
    // The streaming manager is built during boot; before that there is nothing to report.
    return out + " base=unset";
  }
  std::snprintf(hex, sizeof(hex), " base=%08X", *base);
  out += hex;
  out += " jobs=";
  for (uint32_t index = 0; index < 16; ++index) {
    if (index != 0) {
      out += ' ';
    }
    out += std::to_string(index);
    out += ':';
    const auto slot = TryLoadU32(mem, *base + index * 4u);
    const auto handle = slot ? TryLoadU32(mem, *slot + 12u) : std::nullopt;
    const auto job = handle ? TryLoadU32(mem, *handle) : std::nullopt;
    const auto state = job ? TryLoadU32(mem, *job + 24u) : std::nullopt;
    if (job && state && *state <= 8u) {
      out += std::to_string(*state);
    } else {
      out += '-';
    }
  }

  // Entry 9 is the job manager the state-4 gate polls. Dump the chain and the first job's first
  // 80 bytes: word 0 is the class vtable, `*(vtable)` its step, word 6 (+0x18) the state the gate
  // tests, +4 the name hash find_job compares, and the job name string follows at +0x0C.
  const auto slot = TryLoadU32(mem, *base + 9u * 4u);
  const auto handle = slot ? TryLoadU32(mem, *slot + 12u) : std::nullopt;
  const auto job = handle ? TryLoadU32(mem, *handle) : std::nullopt;
  if (!job || !IsPlausibleGuestPtr(*job)) {
    return out + " slot9=unset";
  }
  out += " slot9[job=0x";
  std::snprintf(hex, sizeof(hex), "%08X", *job);
  out += hex;
  std::optional<uint32_t> job_step;
  if (const auto vtable = TryLoadU32(mem, *job); vtable && IsPlausibleGuestPtr(*vtable)) {
    std::snprintf(hex, sizeof(hex), " vt=%08X", *vtable);
    out += hex;
    if (const auto step = TryLoadU32(mem, *vtable)) {
      job_step = *step;
      std::snprintf(hex, sizeof(hex), " step=%08X", *step);
      out += hex;
    }
  }
  out += " w=";
  for (uint32_t index = 0; index < 20; ++index) {
    const auto word = TryLoadU32(mem, *job + index * 4u);
    if (index != 0) {
      out += ' ';
    }
    std::snprintf(hex, sizeof(hex), "%08X", word.value_or(0));
    out += hex;
  }
  out += ']';
  if (job_step && *job_step == 0x826786B8u) {
    const auto table = TryLoadU32(mem, *job + 0x2Cu);
    const auto gpu_frame = TryLoadU32(mem, 0x82F6CAB4u);
    uint32_t done = 0;
    std::optional<uint32_t> first_i;
    uint32_t first_st = 0;
    uint32_t first_vt = 0;
    uint32_t first_vt2 = 0;
    uint32_t first_cur = 0;
    uint32_t first_end = 0;
    for (uint32_t i = 0; i < 104u; ++i) {
      const auto item = TryLoadU32(mem, *job + 0x4Cu + i * 4u);
      if (!item || !IsPlausibleGuestPtr(*item)) {
        continue;
      }
      const uint32_t st = TryLoadU32(mem, *item + 4u).value_or(99u);
      if (st == 2u) {
        ++done;
      } else if (!first_i) {
        first_i = i;
        first_st = st;
        first_vt = TryLoadU32(mem, *item).value_or(0u);
        if (IsPlausibleGuestPtr(first_vt)) {
          first_vt2 = TryLoadU32(mem, first_vt + 8u).value_or(0u);
        }
        first_cur = TryLoadU32(mem, *item + 16u).value_or(0u);
        if (table && IsPlausibleGuestPtr(*table)) {
          const uint32_t s_idx = TryLoadU32(mem, *table + (i + 6u) * 4u).value_or(0u);
          const uint32_t cnt = TryLoadU32(mem, *table + (i + 110u) * 4u).value_or(0u);
          first_end = s_idx + cnt;
        }
      }
    }
    char sub_buf[128];
    if (first_i) {
      std::snprintf(sub_buf, sizeof(sub_buf),
                    " sub=%u/104 i=%u(st=%u vt=%08X vt2=%08X cur=%u/%u gpu=%u)",
                    done, *first_i, first_st, first_vt, first_vt2, first_cur, first_end,
                    gpu_frame.value_or(0u));
    } else {
      std::snprintf(sub_buf, sizeof(sub_buf), " sub=%u/104 gpu=%u", done,
                    gpu_frame.value_or(0u));
    }
    out += sub_buf;
  }
  return out;
}

// Independent second view of the same stall. The title keeps every live streaming job in one
// manager, reachable exactly the way queue_load (0x826A62B0) reaches it:
//   manager = *(0x82DBEDA0); slots = *(manager + 4); job_manager = *(slots + 0x24)
// and the jobs themselves are the pointer range `[*(jm + 0x0C), *(jm + 0x10))`. Each job starts
// with its class vtable and carries its state at +0x18 and a name hash at +4 (find_job
// 0x826758A8 compares it). This does not depend on the slot table being laid out as guessed, so
// if the slot-9 chain prints `-` this still names every running job and its step function.
std::string DescribeJobList(const rex::kernel::GuestMemory& mem) noexcept {
  constexpr uint32_t kStreamingManagerGlobal = 0x82DBEDA0u;
  const auto manager = TryLoadU32(mem, kStreamingManagerGlobal);
  const auto slots = manager ? TryLoadU32(mem, *manager + 4u) : std::nullopt;
  const auto job_manager = slots ? TryLoadU32(mem, *slots + 0x24u) : std::nullopt;
  if (!job_manager || !IsPlausibleGuestPtr(*job_manager)) {
    return "wos: jobs none";
  }
  const auto begin = TryLoadU32(mem, *job_manager + 0x0Cu);
  const auto end = TryLoadU32(mem, *job_manager + 0x10u);
  if (!begin || !end || *end < *begin || *end - *begin > 0x400u) {
    return "wos: jobs empty";
  }
  std::string out = "wos: jobs";
  char hex[64];
  const uint32_t count = (*end - *begin) / 4u;
  for (uint32_t index = 0; index < count && index < 12u; ++index) {
    const auto job = TryLoadU32(mem, *begin + index * 4u);
    if (!job || !IsPlausibleGuestPtr(*job)) {
      continue;
    }
    const auto state = TryLoadU32(mem, *job + 0x18u);
    const auto vtable = TryLoadU32(mem, *job);
    const auto step = (vtable && IsPlausibleGuestPtr(*vtable)) ? TryLoadU32(mem, *vtable) : std::nullopt;
    std::snprintf(hex, sizeof(hex), " [job=%08X st=%u vt=%08X step=%08X]", *job,
                  state.value_or(99u), vtable.value_or(0u), step.value_or(0u));
    out += hex;
  }
  return out;
}

}  // namespace

GuestSnapshot SampleGuestSnapshot(const rex::kernel::GuestMemory& mem) noexcept {
  GuestSnapshot s;
  s.memory_ready = true;

  if (const auto widescreen = TryLoadU8(
          mem, guest_addrs::kVideoGlobalsAddr + guest_addrs::kVideoGlobalsWidescreenOffset)) {
    s.is_widescreen = (*widescreen != 0);
  }

  if (const auto movie_ptr = TryLoadU32(mem, guest_addrs::kMoviePlayerPtr)) {
    s.movie_player_ptr = *movie_ptr;
    if (IsPlausibleGuestPtr(*movie_ptr)) {
      if (const auto st = TryLoadU32(mem, *movie_ptr + guest_addrs::kMovieStateOffset)) {
        s.movie_state = *st;
      }
    }
  }
  if (const auto bink = TryLoadU32(mem, guest_addrs::kBinkStream)) {
    s.bink_stream_handle = *bink;
  }

  if (const auto cs_byte = TryLoadU8(mem, guest_addrs::kCutsceneActiveByte)) {
    s.cutscene_active_byte = *cs_byte;
  }
  if (const auto cs_off = TryLoadU8(mem, guest_addrs::kCutsceneDebugOff)) {
    s.cutscene_debug_off = *cs_off;
  }
  if (const auto cs_mgr = TryLoadU32(mem, guest_addrs::kCutsceneMgrPtr)) {
    s.cutscene_mgr_ptr = *cs_mgr;
    if (IsPlausibleGuestPtr(*cs_mgr)) {
      if (const auto playing = TryLoadU8(mem, *cs_mgr + guest_addrs::kCutsceneMgrPlayingOffset)) {
        s.cutscene_mgr_playing = *playing;
      }
    }
  }

  if (const auto wr = TryLoadU8(mem, guest_addrs::kWorldReadyByteAddr)) {
    s.world_ready_byte = *wr;
  }
  if (const auto fa = TryLoadU8(mem, guest_addrs::kFrontEndLoadFlagA)) {
    s.fe_load_flag_a = *fa;
  }
  if (const auto fb = TryLoadU8(mem, guest_addrs::kFrontEndLoadFlagB)) {
    s.fe_load_flag_b = *fb;
  }
  if (const auto game_ptr = TryLoadU32(mem, guest_addrs::kGameSingletonPtr)) {
    s.game_ptr = *game_ptr;
    if (IsPlausibleGuestPtr(*game_ptr)) {
      if (const auto lst = TryLoadU32(mem, *game_ptr + guest_addrs::kGameLoadStateOffset)) {
        s.game_load_state = *lst;
      }
      if (const auto sst = TryLoadU32(mem, *game_ptr + guest_addrs::kGameSubStateOffset)) {
        s.game_sub_state = *sst;
      }
      if (const auto mst = TryLoadU32(mem, *game_ptr + guest_addrs::kGameMissionStateOffset)) {
        s.game_mission_state = *mst;
      }
    }
  }
  if (const auto head = TryLoadU32(mem, guest_addrs::kDistrictJobListHead + 4u)) {
    if (IsPlausibleGuestPtr(*head)) {
      uint32_t cur = 0;
      if (const auto first = TryLoadU32(mem, *head)) {
        cur = *first;
      }
      for (int i = 0; i < 64 && IsPlausibleGuestPtr(cur) && cur != *head; ++i) {
        if (const auto busy = TryLoadU32(mem, cur + 16u); busy && *busy == 1u) {
          ++s.world_busy_nodes;
        }
        const auto next_node = TryLoadU32(mem, cur);
        if (!next_node || *next_node == cur) {
          break;
        }
        cur = *next_node;
      }
    }
  }

  const auto fe = TryLoadU32(mem, guest_addrs::kIGOSystemFrontEnd);
  if (!fe || !IsPlausibleGuestPtr(*fe)) {
    return s;
  }
  const uint32_t fe_ptr = *fe;
  s.frontend_ptr = fe_ptr;

  if (const auto fe_state = TryLoadU32(mem, fe_ptr + guest_addrs::kFrontEndStateOffset)) {
    s.frontend_state = *fe_state;
  }
  if (const auto fe_active = TryLoadU8(mem, fe_ptr + guest_addrs::kFrontEndActiveOffset)) {
    s.frontend_active = *fe_active;
  }
  if (const auto fe_mask = TryLoadU32(mem, fe_ptr + guest_addrs::kFrontEndLoadMaskOffset)) {
    s.fe_load_mask = *fe_mask;
  }

  if (const auto dialog = TryLoadU32(mem, fe_ptr + guest_addrs::kFrontEndDialogOffset)) {
    s.dialog_visible = IsWidgetVisible(mem, *dialog);
  }

  // Choose-a-Path / moral choice overlay: verified RVB widget at fe+0x164 (constructed by
  // 0x82638fc0 -> 0x82632f20, 448 B, derived vtable 0x8203DA0C) plus IGO3DConversation at fe+0x160.
  // Generic dialog_visible stays set across pause/menu transitions, so require the widget's real
  // vtable and its own +0x160 shown / +0x161 confirmed bytes before treating it as a story choice.
  if (const auto conv = TryLoadU32(mem, fe_ptr + guest_addrs::kFrontEndConversationOffset)) {
    if (IsPlausibleGuestPtr(*conv)) {
      s.conversation_ptr = *conv;
    }
  }
  if (const auto rvb = TryLoadU32(mem, fe_ptr + guest_addrs::kFrontEndRvbChoiceOffset)) {
    if (IsPlausibleGuestPtr(*rvb)) {
      s.rvb_widget_ptr = *rvb;
      if (const auto vt = TryLoadU32(mem, *rvb)) {
        s.rvb_vtable = *vt;
        s.rvb_widget_valid = (*vt == guest_addrs::kRvbChoiceVtableDerived ||
                              *vt == guest_addrs::kRvbChoiceVtableBase);
      }
      if (s.rvb_widget_valid) {
        s.rvb_shown =
            TryLoadU8(mem, *rvb + guest_addrs::kRvbShownOffset).value_or(0u) != 0u;
        s.rvb_confirmed =
            TryLoadU8(mem, *rvb + guest_addrs::kRvbConfirmedOffset).value_or(0u) != 0u;
        s.rvb_selected = TryLoadU8(mem, *rvb + guest_addrs::kRvbSelectedOffset).value_or(0u);
        s.rvb_selected_black = (s.rvb_selected & 1u) != 0u;
        s.rvb_path_arg = TryLoadU8(mem, *rvb + guest_addrs::kRvbPathArgOffset).value_or(0u);
        s.rvb_state = TryLoadU32(mem, *rvb + guest_addrs::kRvbStateOffset).value_or(0u);
        s.rvb_active_flag = TryLoadU8(mem, *rvb + guest_addrs::kRvbActiveFlagOffset).value_or(0u);
        s.story_choice_active = s.rvb_shown && !s.rvb_confirmed;
      }
    }
  }
  if (const auto start_w = TryLoadU32(mem, fe_ptr + guest_addrs::kFrontEndStartScreenOffset)) {
    s.start_screen_visible = IsWidgetVisible(mem, *start_w);
  }
  if (const auto legal_w = TryLoadU32(mem, fe_ptr + guest_addrs::kFrontEndLegalScreenOffset)) {
    s.legal_screen_visible = IsWidgetVisible(mem, *legal_w);
  }

  // PauseRoot (+0x128): require both the Show/Hide flag (+0x30 != 0) and a valid active tab
  // index (+0x34 in [0, tab_count)) backed by a non-null tab pointer.
  if (const auto pause_root = TryLoadU32(mem, fe_ptr + guest_addrs::kFrontEndPauseRootOffset)) {
    if (IsPlausibleGuestPtr(*pause_root)) {
      if (const auto vis = TryLoadU8(mem, *pause_root + guest_addrs::kPauseRootVisibleOffset)) {
        s.pause_visible_byte = *vis;
      }
      if (const auto tab = TryLoadI32(mem, *pause_root + guest_addrs::kPauseRootActiveTabOffset)) {
        s.pause_active_tab = *tab;
      }
      const auto tabs_begin = TryLoadU32(mem, *pause_root + guest_addrs::kPauseRootTabsBeginOffset);
      const auto tabs_end = TryLoadU32(mem, *pause_root + guest_addrs::kPauseRootTabsEndOffset);
      int32_t tab_count = 0;
      if (tabs_begin && tabs_end && IsPlausibleGuestPtr(*tabs_begin) &&
          *tabs_end >= *tabs_begin) {
        const uint32_t span_bytes = *tabs_end - *tabs_begin;
        tab_count = static_cast<int32_t>(std::min<uint32_t>(span_bytes / 4u, 8u));
      }
      if (s.pause_visible_byte != 0 && s.pause_active_tab >= 0 &&
          s.pause_active_tab < tab_count) {
        const auto active_tab_ptr =
            TryLoadU32(mem, *tabs_begin + static_cast<uint32_t>(s.pause_active_tab) * 4u);
        if (active_tab_ptr && IsPlausibleGuestPtr(*active_tab_ptr)) {
          s.pause_widget_visible = true;
          s.in_options_menu = (s.pause_active_tab == guest_addrs::kPauseOptionsTabIndex);
        }
      }
    }
  }

  if (const auto map_mgr = TryLoadU32(mem, fe_ptr + guest_addrs::kFrontEndMapMgrOffset)) {
    if (IsPlausibleGuestPtr(*map_mgr)) {
      const auto a = TryLoadU8(mem, *map_mgr + guest_addrs::kMapMgrFlagAOffset);
      const auto b = TryLoadU8(mem, *map_mgr + guest_addrs::kMapMgrFlagBOffset);
      s.map_or_upgrade_visible = (a && *a != 0) || (b && *b != 0);
    }
  }
  // Never let the RVB choice overlay override a real Pause/Main/Upgrades menu opened on top.
  if (s.pause_widget_visible || s.main_menu_visible || s.map_or_upgrade_visible) {
    s.story_choice_active = false;
  }

  if (const auto main_menu = TryLoadU32(mem, fe_ptr + guest_addrs::kFrontEndMainMenuOffset)) {
    if (IsWidgetVisible(mem, *main_menu)) {
      s.main_menu_visible = true;
      if (const auto subpage = TryLoadI32(mem, *main_menu + guest_addrs::kMainMenuSubpageOffset)) {
        s.main_menu_subpage = *subpage;
      }
      if (const auto sel = TryLoadI32(mem, *main_menu + guest_addrs::kMainMenuSelectedOffset)) {
        s.main_menu_selected = *sel;
      }
      s.main_menu_scroll_top = 0;
      s.main_menu_item_count =
          (s.main_menu_subpage == 0) ? (MainMenuHasOptionsItem() ? 6 : 5) : 0;
      if (IsMainMenuOptionsOpen() || s.main_menu_subpage == kMainMenuOptionsSubpage) {
        s.in_options_menu = true;
      }
    }
  }

  // Track active overlay/objective/QTE banner (fe+0x130 corresponds to bit 0x08 in 0x825be2c8).
  if ((s.fe_load_mask & 0x08u) != 0u) {
    s.qte_banner_active = true;
  }

  // Read verified real cutscene & TOA QTE signals (REA/04 §3-§5):
  // CutscenePlayer::IsPlaying (0x8275BB68) checks ((flags_38 & 0x180) != 0) || (state_44 != 0).
  if (const auto cp = TryLoadU32(mem, guest_addrs::kCutscenePlayerPtr);
      cp && IsPlausibleGuestPtr(*cp)) {
    const auto flags = TryLoadU32(mem, *cp + guest_addrs::kCutscenePlayerFlagsOffset);
    const auto active = TryLoadU32(mem, *cp + guest_addrs::kCutscenePlayerActiveOffset);
    s.cutscene_player_playing =
        (flags && (*flags & 0x180u) != 0u) || (active && *active != 0u);
  }
  if (const auto toa_b = TryLoadU8(mem, guest_addrs::kToaMgrAddr + guest_addrs::kToaMgrActiveOffset)) {
    s.toa_active = (*toa_b != 0u);
  }
  if (const auto quad_b = TryLoadU8(mem, guest_addrs::kDisplayCutsceneQuadAddr)) {
    s.display_cutscene_quad = (*quad_b != 0u);
  }
  if (const auto fr_g = TryLoadU32(mem, guest_addrs::kHeroFreezeGlobalPtr);
      fr_g && IsPlausibleGuestPtr(*fr_g)) {
    if (const auto fr_obj = TryLoadU32(mem, *fr_g + 0x0Cu);
        fr_obj && IsPlausibleGuestPtr(*fr_obj)) {
      if (const auto rc = TryLoadI32(mem, *fr_obj + guest_addrs::kHeroFreezeRefcountOffset)) {
        s.hero_frozen = (*rc > 0);
      }
    }
  }
  if (const auto wg = TryLoadU32(mem, guest_addrs::kProfileGlobalsAddr);
      wg && IsPlausibleGuestPtr(*wg)) {
    if (const auto wsub = TryLoadU32(mem, *wg + guest_addrs::kWorldAnimCamFlagPtrOff);
        wsub && IsPlausibleGuestPtr(*wsub)) {
      if (const auto anim_cam = TryLoadU8(mem, *wsub + 0x64u)) {
        s.animated_cam_active = (*anim_cam != 0u);
      }
    }
  }

  // Drain lock-free QTE hook events (ShowButton, SetButtonAnimStyle, Remove, ClearAll, ShowX).
  // Cached map of serial_handle -> {anim_id, loop, x_rejected_until_ms} enriches live list nodes.
  static std::unordered_map<int32_t, std::pair<int32_t, uint8_t>> s_qte_anim_by_serial;
  static std::unordered_map<int32_t, int64_t> s_qte_x_until_by_serial;
  static int64_t s_global_x_until_ms = 0;
  const int64_t qte_now_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count();
  {
    QteEvent evs[32];
    const uint32_t n = DrainQteEvents(evs, 32u);
    for (uint32_t i = 0; i < n; ++i) {
      const QteEvent& e = evs[i];
      if (e.kind == QteEventKind::kClearAll) {
        s_qte_anim_by_serial.clear();
        s_qte_x_until_by_serial.clear();
      } else if (e.kind == QteEventKind::kRemove && e.serial >= 0) {
        s_qte_anim_by_serial.erase(e.serial);
        s_qte_x_until_by_serial.erase(e.serial);
      } else if (e.kind == QteEventKind::kStyle && e.serial >= 0) {
        s_qte_anim_by_serial[e.serial] = {e.anim_id, e.loop};
      } else if (e.kind == QteEventKind::kShowX) {
        if (e.serial >= 0) {
          s_qte_x_until_by_serial[e.serial] = e.timestamp_ms + 350;
        }
        s_global_x_until_ms = e.timestamp_ms + 350;
      }
    }
  }

  // Promote a 2+ prompt set to the simultaneous ST[3] chord / ST[2] dual-stick QTE mode.
  const auto classify_dual_qte = [&s]() {
    if (s.qte_prompt_count < 2u) {
      return;
    }
    const bool has_ls =
        (s.qte_prompts[0].btn_id == guest_addrs::kGameBtnLS ||
         s.qte_prompts[1].btn_id == guest_addrs::kGameBtnLS);
    const bool has_rs =
        (s.qte_prompts[0].btn_id == guest_addrs::kGameBtnRS ||
         s.qte_prompts[1].btn_id == guest_addrs::kGameBtnRS);
    if (has_ls && has_rs) {
      s.qte_is_dual_stick = true;
    } else {
      s.qte_is_dual_chord = true;
    }
  };

  // Active game-button / QTE widgets on UIFrontEnd + 0x124 (IGO3DFaceButtonSystem*).
  // FIXED (Doc 03 §1): Active widgets live in a circular doubly-linked std::list<Widget*>
  // sentinel at btn_sys + 0x14 (count at +0x18), NOT the template widget at +0x0C!
  // Each node: +0x00 next, +0x04 prev, +0x08 Widget*.
  if (const auto btn_sys = TryLoadU32(mem, fe_ptr + guest_addrs::kFrontEndGameButtonsOffset)) {
    if (IsPlausibleGuestPtr(*btn_sys)) {
      const uint32_t sentinel = *btn_sys + guest_addrs::kFaceBtnListOffset;
      const uint32_t reported_count =
          TryLoadU32(mem, *btn_sys + guest_addrs::kFaceBtnCountOffset).value_or(0u);
      const uint32_t max_walk = std::min<uint32_t>(reported_count > 0u ? reported_count : 8u, 8u);
      uint32_t cur_node = TryLoadU32(mem, sentinel).value_or(0u);
      uint32_t seen_nodes[8]{};
      uint32_t seen_count = 0u;
      for (uint32_t step = 0u; step < max_walk && IsPlausibleGuestPtr(cur_node) &&
                               cur_node != sentinel;
           ++step) {
        bool cycle = false;
        for (uint32_t j = 0; j < seen_count; ++j) {
          if (seen_nodes[j] == cur_node) {
            cycle = true;
            break;
          }
        }
        if (cycle) {
          break;
        }
        seen_nodes[seen_count++] = cur_node;
        const auto widget = TryLoadU32(mem, cur_node + 0x08u);
        if (widget && IsPlausibleGuestPtr(*widget)) {
          const auto wflags = TryLoadU32(mem, *widget + guest_addrs::kWidgetFlagsOffset);
          const auto bid =
              TryLoadI32(mem, *widget + guest_addrs::kGameButtonWidgetIdOffset);
          const auto serial =
              TryLoadI32(mem, *widget + guest_addrs::kGameButtonWidgetSerialOffset);
          const auto x_rej =
              TryLoadU8(mem, *widget + guest_addrs::kGameButtonWidgetXRejectedOffset);
          if (s.qte_prompt_count == 0u) {
            s.qte_widget_flags = wflags.value_or(0u);
          }
          if (bid && *bid >= 0 && *bid <= 11 && s.qte_prompt_count < 4u) {
            QtePromptSlot& slot = s.qte_prompts[s.qte_prompt_count++];
            slot.btn_id = *bid;
            slot.serial = serial.value_or(-1);
            if (slot.serial >= 0) {
              if (auto ait = s_qte_anim_by_serial.find(slot.serial);
                  ait != s_qte_anim_by_serial.end()) {
                slot.anim_id = ait->second.first;
                slot.is_looping = (ait->second.second != 0u);
              }
              if (auto xit = s_qte_x_until_by_serial.find(slot.serial);
                  xit != s_qte_x_until_by_serial.end() && qte_now_ms < xit->second) {
                slot.x_rejected = true;
              }
            }
            if (x_rej && *x_rej != 0u) {
              slot.x_rejected = true;
            }
            if (slot.x_rejected) {
              s.qte_x_rejected = true;
            }
            if (s.qte_prompt_count == 1u) {
              s.qte_active = true;
              s.qte_button_id = *bid;
            }
          }
        }
        cur_node = TryLoadU32(mem, cur_node).value_or(0u);
      }
      classify_dual_qte();
    }
  }
  if (qte_now_ms < s_global_x_until_ms) {
    s.qte_x_rejected = true;
  }
  if (s.qte_prompt_count == 0u && s_qte_anim_by_serial.size() > 16u) {
    s_qte_anim_by_serial.clear();
  }

  // Refresh UpgradeMgr (*(0x82F4F4CC)) bitset every ~250ms or when has_new (+0x5E) is dirty.
  static UnlockedAbilities s_cached_abilities{};
  static int64_t s_last_upgrade_poll_ms = 0;
  if (const auto upg_mgr = TryLoadU32(mem, guest_addrs::kUpgradeMgrPtr);
      upg_mgr && IsPlausibleGuestPtr(*upg_mgr)) {
    const uint8_t dirty =
        TryLoadU8(mem, *upg_mgr + guest_addrs::kUpgradeMgrHasNewOffset).value_or(0u);
    if (!s_cached_abilities.valid || dirty != 0u || (qte_now_ms - s_last_upgrade_poll_ms) >= 250) {
      const int32_t count =
          TryLoadI32(mem, *upg_mgr + guest_addrs::kUpgradeMgrCountOffset).value_or(0);
      const auto arr = TryLoadU32(mem, *upg_mgr + guest_addrs::kUpgradeMgrArrayOffset);
      if (count > 0 && count <= 256 && arr && IsPlausibleGuestPtr(*arr)) {
        UnlockedAbilities fresh{};
        fresh.valid = true;
        for (int32_t i = 0; i < count; ++i) {
          const auto item = TryLoadU32(mem, *arr + static_cast<uint32_t>(i) * 4u);
          if (!item || !IsPlausibleGuestPtr(*item)) {
            continue;
          }
          const int32_t state =
              TryLoadI32(mem, *item + guest_addrs::kUpgradeItemStateOffset).value_or(0);
          if (state != 3) {
            continue;
          }
          const auto str_ptr = TryLoadU32(mem, *item + guest_addrs::kUpgradeItemIdStrOffset);
          if (!str_ptr || !IsPlausibleGuestPtr(*str_ptr)) {
            continue;
          }
          char id_buf[48]{};
          for (size_t k = 0; k + 1 < sizeof(id_buf); ++k) {
            const auto ch = TryLoadU8(mem, *str_ptr + static_cast<uint32_t>(k));
            if (!ch || *ch == 0u || *ch < 0x20u || *ch > 0x7Eu) {
              break;
            }
            id_buf[k] = static_cast<char>(*ch);
          }
          ApplyUpgradeIdToAbilities(id_buf, state, fresh);
        }
        s_cached_abilities = fresh;
        s_last_upgrade_poll_ms = qte_now_ms;
      }
    }
  }
  s.abilities = s_cached_abilities;

  // Verified sparse-bitset ECS component lookup (mirrors 0x822c65f0):
  //   *(0x82F51288) -> +0x120 player_entity* -> +0x1C container*
  //   bitmask = *(container + 0x28), dense_arr = *(container + 0x08)
  //   idx = popcount(bitmask & ((1u << comp_id) - 1u))
  auto lookup_comp = [&](uint32_t container, uint32_t comp_id) -> uint32_t {
    if (!IsPlausibleGuestPtr(container) || comp_id >= 32u) {
      return 0u;
    }
    const auto mask = TryLoadU32(mem, container + guest_addrs::kCompTableMaskOffset);
    const uint32_t bit = 1u << comp_id;
    if (!mask || (*mask & bit) == 0u) {
      return 0u;
    }
    const auto arr = TryLoadU32(mem, container + guest_addrs::kCompTableArrayOffset);
    if (!arr || !IsPlausibleGuestPtr(*arr)) {
      return 0u;
    }
    const uint32_t idx = static_cast<uint32_t>(__builtin_popcount(*mask & (bit - 1u)));
    const auto comp = TryLoadU32(mem, *arr + idx * 4u);
    return (comp && IsPlausibleGuestPtr(*comp)) ? *comp : 0u;
  };

  if (const auto hero_world = TryLoadU32(mem, guest_addrs::kHeroWorldPtr)) {
    if (IsPlausibleGuestPtr(*hero_world)) {
      if (const auto player = TryLoadU32(mem, *hero_world + guest_addrs::kHeroPlayerOffset)) {
        if (IsPlausibleGuestPtr(*player)) {
          if (const auto container =
                  TryLoadU32(mem, *player + guest_addrs::kEntityCompContainerOffset)) {
            const uint32_t spidey = lookup_comp(*container, guest_addrs::kCompIdSpideyInterface);
            if (spidey != 0u) {
              s.gameplay_state_valid = true;
              if (const auto mode = TryLoadU32(mem, spidey + guest_addrs::kSpideyModeOffset)) {
                s.spidey_mode = *mode;
              }
              const auto swing_b =
                  TryLoadU8(mem, spidey + guest_addrs::kSpideySwingingByteOffset);
              const auto f250 = TryLoadU8(mem, spidey + guest_addrs::kSpideyFlag250Offset);
              const auto f252 = TryLoadU8(mem, spidey + guest_addrs::kSpideyFlag252Offset);
              const auto f253 = TryLoadU8(mem, spidey + guest_addrs::kSpideyFlag253Offset);
              s.spidey_flag_250 = f250.value_or(0u);
              s.spidey_flag_252 = f252.value_or(0u);
              s.spidey_flag_253 = f253.value_or(0u);
              s.is_swinging = (s.spidey_mode == 3u) || (swing_b && *swing_b != 0u);
              // Ground-truth spidey_mode verified directly from main.63 & run 017 logs:
              //   1 = ground idle/walk, 2 = wall-crawling, 3 = swinging (webline),
              //   4 = landing/transition, 5 = airborne free-fall/jump (NOT wall-crawling!),
              //   7 = wall-sprinting (MUST keep wall=1!), 9 = melee combat, 19 = shield/block,
              //   26 = web-strike/aerial lunge.
              s.is_wall_crawling = (s.spidey_mode == 2u || s.spidey_mode == 7u);
              s.is_airborne = (s.spidey_mode == 5u || s.spidey_mode == 26u) && !s.is_swinging;
              if (const auto sense_b =
                      TryLoadU8(mem, spidey + guest_addrs::kSpideySenseByteOffset)) {
                s.spider_sense_active = (*sense_b != 0u);
              }
              if (const auto black_b =
                      TryLoadU8(mem, spidey + guest_addrs::kSpideyBlackSuitByteOffset)) {
                s.is_black_suit = (*black_b != 0u);
              }
              // Revert broken +0x531 / ENABLE_PLR_CMD_BLACKSUIT forced lock (LOGS_045/046 proved it
              // locked suit_lock=1 on 100% of Act 1 frames!). Trust the game's verified
              // is_suit_mode_locked getter (spidey+0x532, 0x8265D060) and log raw bytes for audit.
              uint8_t dbg_s530 = 0, dbg_s531 = 0, dbg_s532 = 0;
              uint16_t dbg_bcmd = 0;
              if (const auto b530 = TryLoadU8(mem, spidey + 0x530u)) dbg_s530 = *b530;
              if (const auto b531 = TryLoadU8(mem, spidey + 0x531u)) dbg_s531 = *b531;
              if (const auto lock_b =
                      TryLoadU8(mem, spidey + guest_addrs::kSpideySuitLockedByteOffset)) {
                dbg_s532 = *lock_b;
                s.is_suit_locked = (*lock_b != 0u);
              }
              bool cmd_near_grabbable = false;
              if (const auto cmds = TryLoadU32(mem, spidey + 0x520u);
                  cmds && IsPlausibleGuestPtr(*cmds)) {
                if (auto f = mem.Load<rex::be_u16>(*cmds + 0x15ACu + 0x4Au)) {
                  dbg_bcmd = static_cast<uint16_t>(*f);
                }
                // REA/13 command gates: CAR_FINISHER (+0x0CC4) and GRAB_OBJ (+0x134C) are
                // enabled by the guest while a grabbable car/object is in front of Spider-Man.
                const auto grab_obj = mem.Load<rex::be_u16>(*cmds + 0x134Cu + 0x4Au);
                const auto car_fin = mem.Load<rex::be_u16>(*cmds + 0x0CC4u + 0x4Au);
                cmd_near_grabbable = (grab_obj && (*grab_obj & 0x10u) != 0u) ||
                                     (car_fin && (*car_fin & 0x10u) != 0u);
              }
              static uint8_t s_prev_s531 = 0xFFu, s_prev_s532 = 0xFFu;
              static uint16_t s_prev_bcmd = 0xFFFFu;
              if (dbg_s531 != s_prev_s531 || dbg_s532 != s_prev_s532 ||
                  dbg_bcmd != s_prev_bcmd) {
                s_prev_s531 = dbg_s531;
                s_prev_s532 = dbg_s532;
                s_prev_bcmd = dbg_bcmd;
                REXLOG_INFO("wos: suit raw mode={} s530={} s531={} s532={} bcmd=0x{:04X}",
                            s.spidey_mode, dbg_s530, dbg_s531, dbg_s532, dbg_bcmd);
              }
              if (const auto zlock =
                      TryLoadU32(mem, spidey + guest_addrs::kSpideyZLockEntityOffset)) {
                s.is_locked_on = (*zlock != 0u);
              }
              if (const auto prop =
                      TryLoadU32(mem, spidey + guest_addrs::kSpideyPropToThrowOffset)) {
                s.is_carrying_prop = (*prop != 0u);
              }
              s.near_vehicle = cmd_near_grabbable && !s.is_carrying_prop;
            }
            const uint32_t combo_comp = lookup_comp(*container, guest_addrs::kCompIdComboCounter);
            if (combo_comp != 0u) {
              if (const auto c =
                      TryLoadI32(mem, combo_comp + guest_addrs::kComboCounterOffset)) {
                s.combo_count = (*c >= 0 && *c < 10000) ? *c : 0;
              }
            }
          }
        }
      }
    }
  }

  if (const auto summon_mgr = TryLoadU32(mem, guest_addrs::kSummonMgrPtr)) {
    if (IsPlausibleGuestPtr(*summon_mgr)) {
      if (const auto can = TryLoadU8(mem, *summon_mgr + guest_addrs::kSummonCanOffset)) {
        s.can_summon = (*can != 0u);
      }
      if (const auto act = TryLoadU32(mem, *summon_mgr + guest_addrs::kSummonActiveOffset)) {
        s.ally_active = (*act != 0u);
      }
    }
  }

  // Diagnostic-only HUD/Portrait probe from IGO3DHeroPortraitWidget[2] (0x825d7cc8..0x825d7d04).
  // Anti-hijack guard: hud_vis==0 NEVER overrides kGameplay unless hud_vis==1 was actually seen!
  static std::atomic<bool> g_hud_vis_ever_true{false};
  if (const auto hud_mgr = TryLoadU32(mem, guest_addrs::kHudMgrPtrAddr)) {
    s.hud_mgr_ptr = *hud_mgr;
    if (IsPlausibleGuestPtr(*hud_mgr)) {
      if (const auto sub4c = TryLoadU32(mem, *hud_mgr + guest_addrs::kHudMgrSub4COffset)) {
        s.hud_sub4c_ptr = *sub4c;
        if (IsPlausibleGuestPtr(*sub4c)) {
          const auto raw144 = TryLoadU32(mem, *sub4c + guest_addrs::kHudSub4CPortraitVisOffset);
          const auto raw50 = TryLoadU32(mem, *hud_mgr + guest_addrs::kHudMgrHideByteOffset);
          const auto b144 = TryLoadU8(mem, *sub4c + guest_addrs::kHudSub4CPortraitVisOffset);
          const auto b50 = TryLoadU8(mem, *hud_mgr + guest_addrs::kHudMgrHideByteOffset);
          if (raw144) s.hud_raw_144 = *raw144;
          if (raw50) s.hud_raw_50 = *raw50;
          if (b144 && b50) {
            s.hud_mgr_valid = true;
            s.hud_b144 = *b144;
            s.hud_b50 = *b50;
            s.hud_visible = (*b144 != 0u) && (*b50 == 0u);
            if (s.hud_visible && s.game_mission_state >= 4u && s.world_ready_byte != 0u) {
              g_hud_vis_ever_true.store(true, std::memory_order_release);
            }
          }
        }
      }
    }
  }
  s.hud_vis_ever_observed_true = g_hud_vis_ever_true.load(std::memory_order_acquire);

  // Live ~button QTE & loading-tip detector hooked at REAL ParseTildeToken entry (0x825B6CC8).
  // Overrides IGO3DFaceButtonSystem AND overrides cs=1/1 during interactive QTEs like
  // "Quickly press [B] to save civilians".
  // Mirror real cutscene state (CutscenePlayer + legacy CutsceneMgr + 2D quad + freeze/cam)
  // AND ALWAYS let TOA / interactive QTE override cutscene!
  const bool legacy_cutscene =
      (s.cutscene_debug_off == 0 && s.cutscene_mgr_ptr != 0 && s.cutscene_mgr_playing != 0);
  const bool cutscene_playing = legacy_cutscene || s.cutscene_player_playing ||
                                s.display_cutscene_quad || (s.hero_frozen && s.animated_cam_active);
  {
    const int64_t now_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count();
    // Merge ALL simultaneously-live tilde QTE prompts (two-button strings such as
    // "press ~square ... and ~circle ..." arrive as separate ParseTildeToken calls). Never drop
    // the second prompt behind a single-slot global.
    LiveTildeQte live[4]{};
    const int live_count = QueryLiveTildeQtes(now_ms, live, 4);
    for (int i = 0; i < live_count; ++i) {
      const int32_t live_bid = live[i].btn_id;
      const char* live_label = live[i].label;
      if (live_bid < 0 || live_bid > 11) {
        continue;
      }
      s.qte_active = true;
      if (s.qte_prompt_count == 0u) {
        s.qte_button_id = live_bid;
        s.qte_label = live_label;
      }
      if (live_label && std::string_view(live_label) == "MASH") {
        s.qte_is_mash = true;
      } else if (live_label && std::string_view(live_label) == "SAVE") {
        s.save_civ_active = true;
      } else if (live_label && std::string_view(live_label) == "COUNTER") {
        s.counter_prompt_active = true;
      } else if (live_label && std::string_view(live_label) == "FINISH") {
        s.boss_finisher_active = true;
      }
      bool present = false;
      for (uint8_t p = 0; p < s.qte_prompt_count && p < 4; ++p) {
        if (s.qte_prompts[p].btn_id == live_bid) {
          present = true;
          if (!s.qte_prompts[p].label) s.qte_prompts[p].label = live_label;
          break;
        }
      }
      if (!present && s.qte_prompt_count < 4u) {
        QtePromptSlot& slot = s.qte_prompts[s.qte_prompt_count++];
        slot.btn_id = live_bid;
        slot.label = live_label;
      }
    }
    if (live_count > 0 && s.qte_prompt_count == 0u) {
      s.qte_prompt_count = 1u;
      s.qte_prompts[0].btn_id = s.qte_button_id;
      s.qte_prompts[0].label = s.qte_label;
    }
    // Never promote ParseTildeToken prose sentences ("press ~circle or ~triangle") into a
    // dual-button QTE chord! Real dual-button ST[3] chords come strictly from
    // IGO3DFaceButtonSystem active widgets above.
    if (!s.main_menu_visible && !s.pause_widget_visible && IsLiveLoadingTipVisible(now_ms)) {
      s.loading_tip_active = true;
    }
  }
  s.qte_in_cutscene = cutscene_playing && (s.qte_active || s.toa_active);

  // City Map is locked during Prelude (verified mission == 4 in run 017). Keep hidden until
  // progression unlocks it (no dead clickable map button in Prelude).
  s.map_unlocked = (s.game_mission_state >= 5u && s.world_ready_byte != 0u && !s.is_suit_locked);
  // Special Attacks stay hidden until a real special-attack unlock/meter offset is verified.
  s.special_ready = false;

  return s;
}

void RefreshProcessGameState() noexcept {
  rex::kernel::GuestMemory* mem = REX_GUEST_MEMORY();
  if (!mem) {
    ResetProcessGameState();
    return;
  }

  const GuestSnapshot next = SampleGuestSnapshot(*mem);
  GameUiMode next_mode = ClassifyGuestState(next);
  const bool mission_loading =
      (next.game_mission_state == 0u) ||
      (next.game_mission_state < 4u && next.fe_load_mask != 0u);
  if (next_mode == GameUiMode::kGameplay &&
      (next.game_ptr == 0 || next.world_ready_byte == 0 || (mission_loading && !next.qte_active))) {
    // Without an instantiated game singleton, ready world, and active mission (mission>=1 with
    // mask==0 on loaded saves, or mission>=4 during Prelude QTEs), treat transitional frames as
    // kLoading so the combat HUD never flashes on LOADING screens.
    next_mode = GameUiMode::kLoading;
  }
  const GameUiMode prev_mode = g_mode.exchange(next_mode, std::memory_order_acq_rel);
  const bool prev_opt = g_in_options.exchange(next.in_options_menu, std::memory_order_acq_rel);

  GuestSnapshot prev_snapshot{};
  {
    std::lock_guard lock(g_state_mutex);
    prev_snapshot = g_snapshot;
    g_snapshot = next;
  }

  if (next_mode != prev_mode || next.in_options_menu != prev_opt) {
    // Boot telemetry: the black screen lasts until the guest reports its first real UI phase.
    if (prev_mode == GameUiMode::kUnknown && next_mode != GameUiMode::kUnknown) {
      boot::Mark("guest front end first frame");
    }
    static std::atomic<bool> first_gameplay_marked{false};
    if (prev_mode != GameUiMode::kGameplay && next_mode == GameUiMode::kGameplay &&
        !first_gameplay_marked.exchange(true, std::memory_order_acq_rel)) {
      boot::Mark("first gameplay frame");
    }
    REXLOG_INFO(
        "wos: ui mode {} -> {} (fe=0x{:08X} state={} start={} legal={} menu={} pause={} "
        "tab={} opt={} map={} dialog={} rvb={}/{} shown={} conf={} sel={} st={} movie={}/0x{:X} "
        "cs={}/{} cp={} toa={} quad={} frz={} acam={} qte={}/{} banner={} mode={})",
        GameUiModeName(prev_mode), GameUiModeName(next_mode), next.frontend_ptr, next.frontend_state,
        next.start_screen_visible ? 1 : 0, next.legal_screen_visible ? 1 : 0,
        next.main_menu_visible ? 1 : 0, next.pause_widget_visible ? 1 : 0, next.pause_active_tab,
        next.in_options_menu ? 1 : 0, next.map_or_upgrade_visible ? 1 : 0,
        next.dialog_visible ? 1 : 0, next.rvb_widget_valid ? 1 : 0, next.rvb_vtable,
        next.rvb_shown ? 1 : 0, next.rvb_confirmed ? 1 : 0, next.rvb_selected,
        next.rvb_state, next.movie_state, next.bink_stream_handle,
        next.cutscene_active_byte, next.cutscene_mgr_playing,
        next.cutscene_player_playing ? 1 : 0, next.toa_active ? 1 : 0,
        next.display_cutscene_quad ? 1 : 0, next.hero_frozen ? 1 : 0,
        next.animated_cam_active ? 1 : 0, next.qte_active ? 1 : 0, next.qte_button_id,
        next.qte_banner_active ? 1 : 0, next.spidey_mode);
  }
  if (next.story_choice_active != prev_snapshot.story_choice_active ||
      next.rvb_selected != prev_snapshot.rvb_selected ||
      next.rvb_confirmed != prev_snapshot.rvb_confirmed) {
    REXLOG_INFO("wos: story choice active={} rvb_ptr=0x{:08X} vt=0x{:08X} shown={} conf={} "
                "sel={} path={} state={} conv=0x{:08X}",
                next.story_choice_active ? 1 : 0, next.rvb_widget_ptr, next.rvb_vtable,
                next.rvb_shown ? 1 : 0, next.rvb_confirmed ? 1 : 0, next.rvb_selected,
                next.rvb_path_arg, next.rvb_state, next.conversation_ptr);
  }
  if (next.qte_active != prev_snapshot.qte_active ||
      next.qte_button_id != prev_snapshot.qte_button_id ||
      next.spidey_mode != prev_snapshot.spidey_mode ||
      next.is_wall_crawling != prev_snapshot.is_wall_crawling ||
      next.is_suit_locked != prev_snapshot.is_suit_locked ||
      next.hud_visible != prev_snapshot.hud_visible) {
    REXLOG_INFO(
        "wos: ctx qte={}/{} wflags=0x{:X} banner={} hud_vis={}(seen={} mgr=0x{:08X} sub=0x{:08X} "
        "r144=0x{:08X} r50=0x{:08X}) spidey_mode={} swing={} wall={} suit_lock={} "
        "f250..253={}/{}/{}/{}",
        next.qte_active ? 1 : 0, next.qte_button_id, next.qte_widget_flags,
        next.qte_banner_active ? 1 : 0, next.hud_visible ? 1 : 0,
        next.hud_vis_ever_observed_true ? 1 : 0, next.hud_mgr_ptr, next.hud_sub4c_ptr,
        next.hud_raw_144, next.hud_raw_50, next.spidey_mode, next.is_swinging ? 1 : 0,
        next.is_wall_crawling ? 1 : 0, next.is_suit_locked ? 1 : 0, next.spidey_flag_250,
        next.is_swinging ? 1 : 0, next.spidey_flag_252, next.spidey_flag_253);
  }
  const bool load_gate_changed =
      next.game_ptr != prev_snapshot.game_ptr ||
      next.game_load_state != prev_snapshot.game_load_state ||
      next.game_sub_state != prev_snapshot.game_sub_state ||
      next.game_mission_state != prev_snapshot.game_mission_state ||
      next.world_ready_byte != prev_snapshot.world_ready_byte ||
      next.world_busy_nodes != prev_snapshot.world_busy_nodes ||
      next.fe_load_flag_a != prev_snapshot.fe_load_flag_a ||
      next.fe_load_flag_b != prev_snapshot.fe_load_flag_b ||
      next.fe_load_mask != prev_snapshot.fe_load_mask;
  if ((next_mode == GameUiMode::kLoading || prev_mode == GameUiMode::kLoading) &&
      (next_mode != prev_mode || load_gate_changed)) {
    REXLOG_INFO(
        "wos: load gate state={} sub={} mission={} world_ready={} busy_nodes={} fe_flags={}/{} "
        "mask=0x{:X} game=0x{:08X}",
        next.game_load_state, next.game_sub_state, next.game_mission_state, next.world_ready_byte,
        next.world_busy_nodes, next.fe_load_flag_a, next.fe_load_flag_b, next.fe_load_mask,
        next.game_ptr);
  }

  // While the title sits on a loading screen, report once a second even when no guest field
  // changes: the process I/O counters tell apart "still streaming level data" (rchar climbing)
  // from "waiting on something that never completes" (rchar flat). Without this the log stops at
  // the first loading frame and the next run cannot tell the two apart.
  if (next_mode == GameUiMode::kLoading) {
    using clock = std::chrono::steady_clock;
    static clock::time_point loading_since{};
    static clock::time_point last_report{};
    static clock::time_point last_slots_report{};
    const clock::time_point now = clock::now();
    if (prev_mode != GameUiMode::kLoading) {
      loading_since = now;
      last_report = clock::time_point{};
      last_slots_report = clock::time_point{};
    }
    if (now - last_report >= std::chrono::seconds(1)) {
      const auto held_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(now - loading_since).count();
      const ProcIo io = SampleProcIo();
      static ProcIo last_io{};
      static bool have_last_io = false;
      const uint64_t read_delta = have_last_io ? io.read_chars - last_io.read_chars : 0;
      const uint64_t write_delta = have_last_io ? io.write_chars - last_io.write_chars : 0;
      const uint64_t cpu_delta = have_last_io ? io.cpu_ticks - last_io.cpu_ticks : 0;
      last_io = io;
      have_last_io = true;
      last_report = now;
      const std::string threads = SampleThreadCpu();
      std::string io_text;
      if (io.io_readable) {
        io_text = "io_read+=" + std::to_string(read_delta) +
                  " io_write+=" + std::to_string(write_delta);
      } else {
        io_text = "io_read=n/a";
      }
      std::string why;
      auto add_why = [&](const char* r) {
        if (!why.empty()) why += '|';
        why += r;
      };
      if (next.game_ptr == 0) add_why("game_ptr0");
      if (next.frontend_ptr == 0) add_why("fe0");
      if (next.frontend_state == 0) add_why("fe_state0");
      if (next.loading_tip_active && !next.qte_active) add_why("tip");
      if (next.game_load_state != 0) add_why("state");
      if (next.world_busy_nodes != 0) add_why("busy");
      if (next.fe_load_flag_a != 0) add_why("flag_a");
      if (next.world_ready_byte == 0) add_why("!wr");
      if (next.game_mission_state == 0 && !next.qte_active) add_why("mission0");
      else if (next.game_mission_state < 4 && next.fe_load_mask != 0 && !next.qte_active)
        add_why("mission<4&mask");
      if (why.empty()) why = "other";
      REXLOG_INFO(
          "wos: loading {} ms: fe_state={} state={} sub={} mission={} world_ready={} busy_nodes={} "
          "fe_flags={}/{} mask=0x{:X} why={} {} cpu+={} threads={}",
          held_ms, next.frontend_state, next.game_load_state, next.game_sub_state,
          next.game_mission_state, next.world_ready_byte, next.world_busy_nodes,
          next.fe_load_flag_a, next.fe_load_flag_b, next.fe_load_mask, why, io_text, cpu_delta,
          threads);
      // Print the slot table every five seconds: the gate's decision is a single job state, and the
      // slot-9 dump names the guest step function that has to return zero for the loading screen to
      // come down. Repeated lines also show whether that state ever moves at all.
      if (now - last_slots_report >= std::chrono::seconds(5)) {
        last_slots_report = now;
        if (rex::kernel::GuestMemory* mem = REX_GUEST_MEMORY()) {
          const std::string slots = DescribeLoadSlots(*mem);
          if (!slots.empty()) {
            REXLOG_INFO("{}", slots);
          }
          const std::string jobs = DescribeJobList(*mem);
          if (!jobs.empty()) {
            REXLOG_INFO("{}", jobs);
          }
        }
      }
    }
  }
}

void ResetProcessGameState() noexcept {
  g_mode.store(GameUiMode::kUnknown, std::memory_order_release);
  g_in_options.store(false, std::memory_order_release);
  {
    std::lock_guard lock(g_state_mutex);
    g_snapshot = {};
  }
  {
    std::lock_guard lock(g_aspect_mutex);
    g_aspect_protected = false;
    g_last_aspect = 16.0f / 9.0f;
  }
}


GameUiMode CurrentGameUiMode() noexcept {
  return g_mode.load(std::memory_order_acquire);
}

bool IsInOptionsMenu() noexcept {
  return g_in_options.load(std::memory_order_acquire);
}

GuestSnapshot CurrentGuestSnapshot() noexcept {
  std::lock_guard lock(g_state_mutex);
  return g_snapshot;
}

void SyncGuestAspectRatio(float aspect) noexcept {
  if (!(aspect > 0.5f && aspect < 5.0f)) {
    return;
  }
  // Feed Hor+ 3D aspect ratio into REAL perspective & ortho camera hooks (0x8291439C / 0x8291442C /
  // 0x82915FC4 / 0x82915FF8 / 0x829152B0 / 0x82914598) plus 2D viewport aspect (0x828A1D5C /
  // 0x82CDB470) so 3D geometry is true unstretched Hor+ and circular HUD elements stay round.
  SetCameraAspectOverride(aspect);
  rex::kernel::GuestMemory* mem = REX_GUEST_MEMORY();
  if (!mem) {
    return;
  }
  std::lock_guard lock(g_aspect_mutex);
  constexpr float kNative16x9 = 16.0f / 9.0f;
  if (!g_aspect_protected) {
    if (!static_cast<bool>(
            mem->Protect(guest_addrs::kAspectRatio16x9Addr, 4, rex::kernel::GuestProtect::kReadWrite))) {
      return;
    }
    g_aspect_protected = true;
    (void)mem->Store<rex::be_f32>(guest_addrs::kAspectRatio16x9Addr, rex::be_f32(kNative16x9));
  }
  // Keep .data live inverse aspect (0x82CDB470, initialized to 9/16 at 0x8290B3FC) synced to
  // 1.0f / aspect for 2D HUD / radar / aspect calculations (never touches 0x82DBBF44 font scale).
  const float inv_aspect = 1.0f / aspect;
  (void)mem->Store<rex::be_f32>(guest_addrs::kInvAspectRatioLiveAddr, rex::be_f32(inv_aspect));
  if (std::fabs(aspect - g_last_aspect) >= 1e-3f) {
    REXLOG_INFO(
        "wos: synced Hor+ aspect -> {:.4f} (inv=0x82CDB470->{:.4f}; persp=0x8291439C/0x8291442C, "
        "vp=0x828A1D5C)",
        aspect, inv_aspect);
    g_last_aspect = aspect;
  }
}

void SyncGuestHudWidgets(const HudWidgetsConfig& cfg) noexcept {
  rex::kernel::GuestMemory* mem = REX_GUEST_MEMORY();
  if (!mem) {
    return;
  }

  // 1. Patch the 5 verified 3D Radar viewport .rdata floats (ONLY read inside 0x828A1780).
  //    Original defaults proven in default.xex + screenshots: cx=0.140, cy=0.813, diam_h=0.230.
  static std::mutex s_hud_mutex;
  static bool s_radar_protected = false;
  static float s_last_mm_x = -1.0f, s_last_mm_y = -1.0f, s_last_mm_s = -1.0f;
  const float mm_cx = std::clamp(cfg.minimap.x, 0.05f, 0.95f);
  const float mm_cy = std::clamp(cfg.minimap.y, 0.06f, 0.94f);
  const float mm_scale = std::clamp(cfg.minimap.scale, 0.60f, 1.50f);
  const float mm_diam = std::clamp(0.230f * mm_scale, 0.12f, 0.36f);
  const float mm_top = std::clamp(mm_cy - mm_diam * 0.5f, 0.0f, 1.0f - mm_diam);
  const float mm_bot = mm_top + mm_diam;

  {
    std::lock_guard lock(s_hud_mutex);
    if (std::fabs(mm_cx - s_last_mm_x) > 1e-4f || std::fabs(mm_cy - s_last_mm_y) > 1e-4f ||
        std::fabs(mm_scale - s_last_mm_s) > 1e-4f) {
      if (!s_radar_protected) {
        const bool p1 = static_cast<bool>(mem->Protect(
            guest_addrs::kRadarCenterX4x3Addr, 16, rex::kernel::GuestProtect::kReadWrite));
        const bool p2 = static_cast<bool>(
            mem->Protect(guest_addrs::kRadarTopYAddr, 8, rex::kernel::GuestProtect::kReadWrite));
        s_radar_protected = p1 && p2;
      }
      if (s_radar_protected) {
        (void)mem->Store<rex::be_f32>(guest_addrs::kRadarCenterX4x3Addr, rex::be_f32(mm_cx));
        (void)mem->Store<rex::be_f32>(guest_addrs::kRadarCenterXWideAddr, rex::be_f32(mm_cx));
        (void)mem->Store<rex::be_f32>(guest_addrs::kRadarDiamHAddr, rex::be_f32(mm_diam));
        (void)mem->Store<rex::be_f32>(guest_addrs::kRadarTopYAddr, rex::be_f32(mm_top));
        (void)mem->Store<rex::be_f32>(guest_addrs::kRadarBotYAddr, rex::be_f32(mm_bot));
        s_last_mm_x = mm_cx;
        s_last_mm_y = mm_cy;
        s_last_mm_s = mm_scale;
        REXLOG_INFO(
            "wos: hud minimap viewport -> cx={:.3f} cy={:.3f} diam={:.3f} y=[{:.3f},{:.3f}]",
            mm_cx, mm_cy, mm_diam, mm_top, mm_bot);
      }
    }
  }

  // 2. Delta-from-baseline transform on IGO3DWidget root nodes (pos_x/pos_y/scale + dirty_gen).
  //    Original defaults in 1280x720 space:
  //      - RadarWidget (fe+0x108):        (0.140, 0.813)
  //      - HeroHealth/Portrait/Special (D8/DC/B8): (0.795, 0.870)
  //      - BossMeterSystem (fe+0xE4):     (0.180, 0.120)
  //    Each node's initial (base_x, base_y, base_scale) is captured & logged ONCE per session.
  struct NodeBaseline {
    uint32_t node_va = 0;
    float base_x = 0.0f;
    float base_y = 0.0f;
    float base_scale = 1.0f;
    float last_x = 0.0f;
    float last_y = 0.0f;
    float last_scale = 1.0f;
  };
  static std::array<NodeBaseline, 16> s_baselines{};
  auto apply_widget_node = [&](const char* name, uint32_t widget_va, float dx_norm, float dy_norm,
                               float scale_mul) {
    if (!IsPlausibleGuestPtr(widget_va)) {
      return;
    }
    const auto node_opt = TryLoadU32(*mem, widget_va + guest_addrs::kWidgetNodeOffset);
    if (!node_opt || !IsPlausibleGuestPtr(*node_opt)) {
      return;
    }
    const uint32_t node_va = *node_opt;
    NodeBaseline* slot = nullptr;
    for (auto& b : s_baselines) {
      if (b.node_va == node_va) {
        slot = &b;
        break;
      }
    }
    if (!slot) {
      for (auto& b : s_baselines) {
        if (b.node_va == 0u) {
          const auto bx = mem->Load<rex::be_f32>(node_va + guest_addrs::kWidgetNodePosXOffset);
          const auto by = mem->Load<rex::be_f32>(node_va + guest_addrs::kWidgetNodePosYOffset);
          const auto bs = mem->Load<rex::be_f32>(node_va + guest_addrs::kWidgetNodeScaleOffset);
          if (!bx || !by || !bs) {
            return;
          }
          const float bxf = static_cast<float>(*bx);
          const float byf = static_cast<float>(*by);
          const float bsf = static_cast<float>(*bs);
          if (!(std::isfinite(bxf) && std::isfinite(byf) && std::isfinite(bsf) && bsf > 0.01f &&
                bsf < 100.0f)) {
            return;
          }
          b = NodeBaseline{node_va, bxf, byf, bsf, bxf, byf, bsf};
          slot = &b;
          REXLOG_INFO("wos: hud node '{}' va=0x{:08X} base=({:.2f},{:.2f}) scale={:.3f}", name,
                      node_va, bxf, byf, bsf);
          break;
        }
      }
    }
    if (!slot) {
      return;
    }
    // Clamp final transformed coordinates to safe visible widget bounds (relative to each node's
    // native baseline so valid off-center nodes are never clipped, while bad configs cannot throw
    // hero_health / hero_portrait / hero_special off to (-353, 804)).
    float min_x = std::min(slot->base_x, 40.0f);
    float max_x = std::max(slot->base_x, 580.0f);
    float min_y = std::min(slot->base_y, 10.0f);
    float max_y = std::max(slot->base_y, 440.0f);
    // The hero health/portrait/special cluster sits flush in the bottom-right corner. Moving it
    // further right or down pushes it off-screen, so only allow left/up moves from its baseline.
    const std::string_view node_name(name);
    if (node_name == "hero_health" || node_name == "hero_portrait" ||
        node_name == "hero_special") {
      max_x = slot->base_x;
      min_y = slot->base_y;
    }
    // Guest node coordinates live in a 640x480 space centered at (320, 240); use the exact
    // node-space extent (not 1280x720, which doubled every move delta and threw widgets off-screen).
    const float tx = std::clamp(slot->base_x + dx_norm * 640.0f, min_x, max_x);
    const float ty = std::clamp(slot->base_y - dy_norm * 480.0f, min_y, max_y);
    const float ts = slot->base_scale * std::clamp(scale_mul, 0.60f, 1.60f);
    if (std::fabs(tx - slot->last_x) < 0.25f && std::fabs(ty - slot->last_y) < 0.25f &&
        std::fabs(ts - slot->last_scale) < 0.005f) {
      return;
    }
    (void)mem->Store<rex::be_f32>(node_va + guest_addrs::kWidgetNodePosXOffset, rex::be_f32(tx));
    (void)mem->Store<rex::be_f32>(node_va + guest_addrs::kWidgetNodePosYOffset, rex::be_f32(ty));
    (void)mem->Store<rex::be_f32>(node_va + guest_addrs::kWidgetNodeScaleOffset, rex::be_f32(ts));
    if (const auto gen = TryLoadU32(*mem, node_va + guest_addrs::kWidgetNodeDirtyGenOffset)) {
      (void)mem->Store<rex::be_u32>(node_va + guest_addrs::kWidgetNodeDirtyGenOffset,
                                    rex::be_u32(*gen + 1u));
    }
    slot->last_x = tx;
    slot->last_y = ty;
    slot->last_scale = ts;
  };

  if (const auto fe = TryLoadU32(*mem, guest_addrs::kIGOSystemFrontEnd);
      fe && IsPlausibleGuestPtr(*fe)) {
    std::lock_guard lock(s_hud_mutex);
    static bool s_fe_hud_dumped = false;
    if (!s_fe_hud_dumped) {
      s_fe_hud_dumped = true;
      auto dump_fe_offset = [&](uint32_t off) {
        if (const auto wptr = TryLoadU32(*mem, *fe + off); wptr && IsPlausibleGuestPtr(*wptr)) {
          if (const auto nptr = TryLoadU32(*mem, *wptr + guest_addrs::kWidgetNodeOffset);
              nptr && IsPlausibleGuestPtr(*nptr)) {
            const auto bx = mem->Load<rex::be_f32>(*nptr + guest_addrs::kWidgetNodePosXOffset);
            const auto by = mem->Load<rex::be_f32>(*nptr + guest_addrs::kWidgetNodePosYOffset);
            const auto bs = mem->Load<rex::be_f32>(*nptr + guest_addrs::kWidgetNodeScaleOffset);
            if (bx && by && bs) {
              REXLOG_INFO("wos: fe+0x{:03X} widget=0x{:08X} node=0x{:08X} base=({:.2f},{:.2f}) scale={:.3f}",
                          off, *wptr, *nptr, static_cast<float>(*bx), static_cast<float>(*by),
                          static_cast<float>(*bs));
            }
          }
        }
      };
      dump_fe_offset(guest_addrs::kFrontEndHeroSpecialOffset);
      for (uint32_t off = 0x0D0u; off <= 0x0F4u; off += 4u) {
        dump_fe_offset(off);
      }
    }
    if (const auto hs = TryLoadU32(*mem, *fe + guest_addrs::kFrontEndHeroSpecialOffset)) {
      apply_widget_node("hero_special", *hs, cfg.health.x - 0.795f, cfg.health.y - 0.870f,
                        cfg.health.scale);
    }
    if (const auto hh = TryLoadU32(*mem, *fe + guest_addrs::kFrontEndHeroHealthOffset)) {
      apply_widget_node("hero_health", *hh, cfg.health.x - 0.795f, cfg.health.y - 0.870f,
                        cfg.health.scale);
    }
    if (const auto hp = TryLoadU32(*mem, *fe + guest_addrs::kFrontEndHeroPortraitOffset)) {
      apply_widget_node("hero_portrait", *hp, cfg.health.x - 0.795f, cfg.health.y - 0.870f,
                        cfg.health.scale);
    }
    if (const auto radar = TryLoadU32(*mem, *fe + guest_addrs::kFrontEndRadarOffset)) {
      apply_widget_node("radar", *radar, mm_cx - 0.140f, mm_cy - 0.813f, mm_scale);
    }
    // BossMeterSystem holds an intrusive/linked vector at +0x08..+0x0C of IGO3DBossMeterWidget*.
    if (const auto boss_sys = TryLoadU32(*mem, *fe + guest_addrs::kFrontEndBossMeterOffset);
        boss_sys && IsPlausibleGuestPtr(*boss_sys)) {
      const auto begin = TryLoadU32(*mem, *boss_sys + 0x08u);
      const auto end = TryLoadU32(*mem, *boss_sys + 0x0Cu);
      if (begin && end && IsPlausibleGuestPtr(*begin) && *end >= *begin &&
          (*end - *begin) <= 0x40u) {
        const uint32_t count = (*end - *begin) / 4u;
        for (uint32_t i = 0; i < count && i < 2u; ++i) {
          if (const auto bw = TryLoadU32(*mem, *begin + i * 4u)) {
            apply_widget_node("boss_meter", *bw, cfg.boss_bar.x - 0.180f, cfg.boss_bar.y - 0.120f,
                              cfg.boss_bar.scale);
          }
        }
      }
    }
  }
}

std::optional<float> ReadGuestGamma() noexcept {
  rex::kernel::GuestMemory* mem = REX_GUEST_MEMORY();
  if (!mem) {
    return std::nullopt;
  }
  const auto opts = ResolveOptionsStructPtr(*mem);
  if (!opts) {
    return std::nullopt;
  }
  auto gamma = mem->Load<rex::be_f32>(*opts + guest_addrs::kOptionsGammaOffset);
  if (!gamma) {
    return std::nullopt;
  }
  return static_cast<float>(*gamma);
}

bool WriteGuestGamma(float gamma) noexcept {
  rex::kernel::GuestMemory* mem = REX_GUEST_MEMORY();
  if (!mem) {
    return false;
  }
  const auto opts = ResolveOptionsStructPtr(*mem);
  if (!opts) {
    return false;
  }
  const float clamped = std::clamp(gamma, 0.0f, 1.0f);
  return static_cast<bool>(
      mem->Store<rex::be_f32>(*opts + guest_addrs::kOptionsGammaOffset, rex::be_f32(clamped)));
}

std::optional<bool> ReadGuestEasySwinging() noexcept {
  rex::kernel::GuestMemory* mem = REX_GUEST_MEMORY();
  if (!mem) {
    return std::nullopt;
  }
  const auto opts = ResolveOptionsStructPtr(*mem);
  if (!opts) {
    return std::nullopt;
  }
  const auto val = TryLoadU8(*mem, *opts + guest_addrs::kOptionsEasySwingingOffset);
  if (!val) {
    return std::nullopt;
  }
  return *val != 0;
}

bool WriteGuestEasySwinging(bool enabled) noexcept {
  rex::kernel::GuestMemory* mem = REX_GUEST_MEMORY();
  if (!mem) {
    return false;
  }
  const auto opts = ResolveOptionsStructPtr(*mem);
  if (!opts) {
    return false;
  }
  return static_cast<bool>(mem->Store<rex::u8>(*opts + guest_addrs::kOptionsEasySwingingOffset,
                                               static_cast<rex::u8>(enabled ? 1u : 0u)));
}

std::optional<bool> ReadGuestVibration() noexcept {
  rex::kernel::GuestMemory* mem = REX_GUEST_MEMORY();
  if (!mem) {
    return std::nullopt;
  }
  const auto vib_mgr = TryLoadU32(*mem, guest_addrs::kVibrationStatePtrAddr);
  if (!vib_mgr || !IsPlausibleGuestPtr(*vib_mgr)) {
    return std::nullopt;
  }
  const auto val = TryLoadU8(*mem, *vib_mgr + guest_addrs::kVibrationEnabledOffset);
  if (!val) {
    return std::nullopt;
  }
  return *val != 0;
}

bool WriteGuestVibration(bool enabled) noexcept {
  rex::kernel::GuestMemory* mem = REX_GUEST_MEMORY();
  if (!mem) {
    return false;
  }
  const auto vib_mgr = TryLoadU32(*mem, guest_addrs::kVibrationStatePtrAddr);
  if (!vib_mgr || !IsPlausibleGuestPtr(*vib_mgr)) {
    return false;
  }
  return static_cast<bool>(mem->Store<rex::u8>(*vib_mgr + guest_addrs::kVibrationEnabledOffset,
                                               static_cast<rex::u8>(enabled ? 1u : 0u)));
}

}  // namespace wos::hooks
