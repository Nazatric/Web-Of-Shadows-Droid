// Game text language selection for the port's native Options menu.
//
// Verified guest layout (default.xex base 0x82000000):
// - 0x825E09C8 loads the globaltext resource. Its first call, 0x825E0898, maps the XConfig
//   language code to a language id and stores it at 0x82DBBD50 (0=ENGLISH, 1=FRENCH, 2=GERMAN,
//   3=SPANISH, 4=ITALIAN). The pack name comes from the table at 0x82C0FA68:
//   "globaltext_ENGLISH", "globaltext_FRENCH", "globaltext_GERMAN", "globaltext_SPANISH",
//   "globaltext_ITALIAN".
// - After the pack resource pointer is stored at [0x82D587B4] + 0x98 (0x825E0A98), the lookup at
//   0x825E3278 resolves a string as: resource = [0x82D587B4]+0x98, array = [resource+0xC],
//   entry = array[id*4], text char* = [entry+4].
//
// The official FR/DE/ES/IT packs ship with the game, so selecting them only needs the language id
// override. Portuguese (Brazil) has no official pack: we load the English pack and replace the
// 5050 loaded entry text pointers with guest-allocated strings from the embedded table. The
// original game files are never modified.

#include "hooks/language_hooks.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include <rex/kernel/guest_memory.h>
#include <rex/kernel/title_runtime.h>
#include <rex/logging/log_category.h>
#include <rex/setting.h>
#include <rex/ppc/context.h>
#include <rex/ppc/midasm.h>
#include <rex/types.h>

#include "hooks/game_state_model.h"
#include "wos/lang_data.h"
#include "wos/video_settings.h"

namespace wos::hooks {

namespace {

inline constexpr uint32_t kGuestGlobalTextLanguageIdAddr = 0x82DBBD50u;
inline constexpr uint32_t kGuestResourceRootAddr = 0x82D587B4u;
inline constexpr uint32_t kResourceTextOffset = 0x98u;
inline constexpr uint32_t kResourceEntryArrayOffset = 0x0Cu;
inline constexpr uint32_t kEntryTextOffset = 0x04u;
inline constexpr uint32_t kGlobalTextStringCount = 5050u;

std::mutex g_language_mutex;
uint32_t g_ptbr_guest_block = 0;
std::atomic<int> g_logged_pack_id{-1};

bool ReadU32(rex::kernel::GuestMemory& mem, uint32_t addr, uint32_t& out) noexcept {
  auto value = mem.Load<rex::be_u32>(addr);
  if (!value) {
    return false;
  }
  out = static_cast<uint32_t>(*value);
  return true;
}

int PackIdForLanguage(GameLanguage language) noexcept {
  // Language ids are the indices of the 0x82C0FA68 pack-name table (see header comment).
  switch (language) {
    case GameLanguage::kEnglish:
    case GameLanguage::kPortugueseBrazil:
      return 0;
    case GameLanguage::kFrench:
      return 1;
    case GameLanguage::kGerman:
      return 2;
    case GameLanguage::kSpanish:
      return 3;
    case GameLanguage::kItalian:
      return 4;
    case GameLanguage::kAuto:
      break;
  }
  return -1;
}

void ParsePtBrOffsets(const unsigned char* blob, size_t size, std::vector<uint32_t>& offsets) {
  offsets.clear();
  offsets.reserve(kGlobalTextStringCount);
  size_t pos = 0;
  while (pos < size) {
    offsets.push_back(static_cast<uint32_t>(pos));
    const void* terminator = std::memchr(blob + pos, 0, size - pos);
    if (terminator == nullptr) {
      break;
    }
    pos = static_cast<size_t>(static_cast<const unsigned char*>(terminator) - blob) + 1;
  }
}

}  // namespace

GameLanguage SelectedLanguage() noexcept {
  const std::string value = Video().language.Get();
  if (value == "en") return GameLanguage::kEnglish;
  if (value == "pt_br") return GameLanguage::kPortugueseBrazil;
  if (value == "es") return GameLanguage::kSpanish;
  if (value == "fr") return GameLanguage::kFrench;
  if (value == "de") return GameLanguage::kGerman;
  if (value == "it") return GameLanguage::kItalian;
  return GameLanguage::kAuto;
}

const char* GameLanguageId(GameLanguage language) noexcept {
  switch (language) {
    case GameLanguage::kEnglish: return "en";
    case GameLanguage::kPortugueseBrazil: return "pt_br";
    case GameLanguage::kSpanish: return "es";
    case GameLanguage::kFrench: return "fr";
    case GameLanguage::kGerman: return "de";
    case GameLanguage::kItalian: return "it";
    case GameLanguage::kAuto: break;
  }
  return "auto";
}

void ResetLanguageRuntime() noexcept {
  std::lock_guard lock(g_language_mutex);
  g_ptbr_guest_block = 0;
  g_logged_pack_id.store(-1, std::memory_order_relaxed);
}

void ApplyLanguageIdOverride() noexcept {
  const GameLanguage language = SelectedLanguage();
  const int pack_id = PackIdForLanguage(language);
  if (pack_id < 0) {
    return;
  }
  rex::kernel::GuestMemory* mem = REX_GUEST_MEMORY();
  if (!mem) {
    return;
  }
  if (auto stored = mem->Store<rex::be_u32>(kGuestGlobalTextLanguageIdAddr,
                                            rex::be_u32(static_cast<uint32_t>(pack_id)));
      !stored) {
    REXLOG_WARN("wos: language override could not write globaltext id at 0x{:08X}: {}",
                kGuestGlobalTextLanguageIdAddr, stored.error().message);
    return;
  }
  if (g_logged_pack_id.load(std::memory_order_relaxed) != pack_id ||
      language == GameLanguage::kPortugueseBrazil) {
    g_logged_pack_id.store(pack_id, std::memory_order_relaxed);
    REXLOG_INFO("wos: language '{}{}' -> globaltext pack id {} (0x{:08X})",
                GameLanguageId(language),
                language == GameLanguage::kPortugueseBrazil ? " (custom translated strings)" : "",
                pack_id, kGuestGlobalTextLanguageIdAddr);
  }
}

void PatchLoadedGlobalText() noexcept {
  if (SelectedLanguage() != GameLanguage::kPortugueseBrazil) {
    return;
  }
  rex::kernel::GuestMemory* mem = REX_GUEST_MEMORY();
  if (!mem) {
    return;
  }
  std::lock_guard lock(g_language_mutex);

  const unsigned char* blob = lang::PtBrData();
  const size_t blob_size = lang::PtBrSize();
  std::vector<uint32_t> offsets;
  if (blob != nullptr && blob_size > 0) {
    ParsePtBrOffsets(blob, blob_size, offsets);
  }
  if (offsets.size() != kGlobalTextStringCount) {
    REXLOG_WARN("wos: embedded pt-BR table is malformed ({} strings, expected {})",
                offsets.size(), kGlobalTextStringCount);
    return;
  }

  uint32_t manager = 0;
  uint32_t resource = 0;
  uint32_t array = 0;
  if (!ReadU32(*mem, kGuestResourceRootAddr, manager) || !IsPlausibleGuestPtr(manager) ||
      !ReadU32(*mem, manager + kResourceTextOffset, resource) ||
      !IsPlausibleGuestPtr(resource) ||
      !ReadU32(*mem, resource + kResourceEntryArrayOffset, array) ||
      !IsPlausibleGuestPtr(array)) {
    REXLOG_WARN(
        "wos: globaltext resource is not ready for the pt-BR override "
        "(manager=0x{:08X} resource=0x{:08X} array=0x{:08X})",
        manager, resource, array);
    return;
  }

  if (g_ptbr_guest_block != 0) {
    (void)mem->Free(g_ptbr_guest_block);
    g_ptbr_guest_block = 0;
  }
  auto allocation = mem->Allocate(static_cast<uint32_t>(blob_size), 4096,
                                  rex::kernel::GuestProtect::kReadWrite,
                                  rex::kernel::GuestHeap::kTitle);
  if (!allocation) {
    REXLOG_WARN("wos: could not allocate {} bytes for pt-BR globaltext: {}",
                blob_size, allocation.error().message);
    return;
  }
  const uint32_t base = *allocation;
  const std::span<const std::byte> bytes(
      reinterpret_cast<const std::byte*>(blob), blob_size);
  if (auto copied = mem->CopyTo(base, bytes); !copied) {
    REXLOG_WARN("wos: could not copy pt-BR globaltext into guest memory: {}",
                copied.error().message);
    (void)mem->Free(base);
    return;
  }

  uint32_t patched = 0;
  uint32_t missing = 0;
  for (uint32_t i = 0; i < kGlobalTextStringCount; ++i) {
    uint32_t entry = 0;
    if (!ReadU32(*mem, array + i * 4u, entry) || !IsPlausibleGuestPtr(entry)) {
      ++missing;
      continue;
    }
    const uint32_t text_addr = base + offsets[i];
    if (auto stored = mem->Store<rex::be_u32>(entry + kEntryTextOffset, rex::be_u32(text_addr));
        !stored) {
      ++missing;
      continue;
    }
    ++patched;
  }
  if (patched == 0) {
    REXLOG_WARN("wos: pt-BR globaltext override patched no entries (array 0x{:08X})", array);
    (void)mem->Free(base);
    return;
  }
  g_ptbr_guest_block = base;
  if (missing != 0) {
    REXLOG_INFO(
        "wos: pt-BR globaltext override applied: {}/{} entries, block 0x{:08X} ({} bytes, {} "
        "skipped)",
        patched, kGlobalTextStringCount, base, blob_size, missing);
  } else {
    REXLOG_INFO("wos: pt-BR globaltext override applied: {}/{} entries, block 0x{:08X} ({} bytes)",
                patched, kGlobalTextStringCount, base, blob_size);
  }
}

}  // namespace wos::hooks

REX_MIDASM_HOOK(WoSLanguageIdOverride, (PPCContext& ctx)) {
  (void)ctx;
  wos::hooks::ApplyLanguageIdOverride();
}
REX_MIDASM_AT(WoSLanguageIdOverride, 0x825E09AC, before, ctx);

REX_MIDASM_HOOK(WoSGlobalTextPackLoaded, (PPCContext& ctx)) {
  (void)ctx;
  wos::hooks::PatchLoadedGlobalText();
}
REX_MIDASM_AT(WoSGlobalTextPackLoaded, 0x825E0A9C, before, ctx);
