#include "hooks/pause_menu_data.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>

#include <rex/kernel/guest_memory.h>
#include <rex/kernel/title_runtime.h>
#include <rex/types.h>

#include "hooks/game_state_model.h"

namespace wos::hooks {

namespace {

// Verified addresses from REA/01, REA/02, REA/09, REA/14, and REA/15 (default.xex base 0x82000000).
inline constexpr uint32_t kMissionMgrPtrAddr = 0x82E16F54u;
inline constexpr uint32_t kMissionMgrCountOffset = 0x04u;
inline constexpr uint32_t kMissionMgrArrayOffset = 0x08u;
inline constexpr uint32_t kMissionMgrMetaArrayOffset = 0x0Cu;
inline constexpr uint32_t kMissionMgrSpidersTotalOffset = 0x1Cu;
inline constexpr uint32_t kMissionMgrSpidersHaveOffset = 0x28u;
inline constexpr uint32_t kMissionMetaStride = 0x28u;
inline constexpr uint32_t kMissionMetaFlagsOffset = 0x20u;
inline constexpr uint32_t kMissionTitleOffset = 0x24u;
inline constexpr uint32_t kMissionStateOffset = 0x8Cu;
inline constexpr uint32_t kMissionObj0Offset = 0xC0u;
inline constexpr uint32_t kMissionObj1Offset = 0xC4u;
inline constexpr uint32_t kObjectiveStateOffset = 0x00u;
inline constexpr uint32_t kObjectiveTextOffset = 0x14u;

inline constexpr uint32_t kAlignmentMgrPtrAddr = 0x82F4F4B4u;
inline constexpr uint32_t kAlignmentTreeOffset = 0x04u;
inline constexpr uint32_t kAlignmentCurOffset = 0x24u;
inline constexpr uint32_t kAlignmentMinOffset = 0x28u;
inline constexpr uint32_t kAlignmentMaxOffset = 0x2Cu;

inline constexpr uint32_t kMapMgrMarkersOffset = 0x100u;
inline constexpr uint32_t kMapMgrMarkerCount = 450u;
inline constexpr uint32_t kMapMgrMarkerStride = 0x50u;
inline constexpr int32_t kMapMarkerKindEmpty = 0x38;

inline constexpr uint32_t kUpgradeMgrMaxLevelOffset = 0x70u;
inline constexpr uint32_t kUpgradeMgrThresholdsOffset = 0x74u;
inline constexpr uint32_t kUpgradeItemNameOffset = 0x0Cu;
inline constexpr uint32_t kUpgradeItemDescOffset = 0x18u;
inline constexpr uint32_t kUpgradeItemInstrOffset = 0x24u;
inline constexpr uint32_t kUpgradeItemCostOffset = 0x50u;
inline constexpr uint32_t kUpgradeItemStateOffset = 0xA0u;

inline constexpr uint32_t kCompIdProgression = 18u;
inline constexpr uint32_t kComp18XpOffset = 0x20u;

inline constexpr uint32_t kSummonMgrBeginOffset = 0x08u;
inline constexpr uint32_t kSummonMgrEndOffset = 0x0Cu;
inline constexpr uint32_t kSummonEntryAllyIdOffset = 0x1Cu;

inline constexpr uint32_t kOptionsBestComboOffset = 0x78u;
inline constexpr uint32_t kOptionsBestComboLevelOffset = 0x7Cu;
inline constexpr uint32_t kGameCanSaveFlagOffset = 0x2C8u;

inline constexpr uint32_t kSaveInnerOffset = 0x04u;
inline constexpr uint32_t kSaveInnerSlotsPtrOffset = 0x20u;
inline constexpr uint32_t kSaveInnerSlotStatusBaseOffset = 9u * 4u;
inline constexpr uint32_t kSaveInnerBusyOffset = 0xD6u;
inline constexpr uint32_t kSaveSlotStride = 0x6Cu;

std::atomic<int32_t> g_pending_buy_idx{-1};
std::atomic<const char*> g_pending_sfx{nullptr};
std::atomic<bool> g_pending_close_pause{false};
std::atomic<bool> g_pending_refresh{false};
std::atomic<bool> g_input_blocked{false};

std::optional<uint32_t> LoadU32(const rex::kernel::GuestMemory& mem, uint32_t addr) noexcept {
  if (!IsPlausibleGuestPtr(addr)) return std::nullopt;
  auto v = mem.Load<rex::be_u32>(addr);
  return v ? std::optional<uint32_t>(static_cast<uint32_t>(*v)) : std::nullopt;
}

std::optional<int32_t> LoadI32(const rex::kernel::GuestMemory& mem, uint32_t addr) noexcept {
  if (!IsPlausibleGuestPtr(addr)) return std::nullopt;
  auto v = mem.Load<rex::be_i32>(addr);
  return v ? std::optional<int32_t>(static_cast<int32_t>(*v)) : std::nullopt;
}

std::optional<float> LoadF32(const rex::kernel::GuestMemory& mem, uint32_t addr) noexcept {
  if (!IsPlausibleGuestPtr(addr)) return std::nullopt;
  auto bits = mem.Load<rex::be_u32>(addr);
  if (!bits) return std::nullopt;
  const uint32_t u = static_cast<uint32_t>(*bits);
  float f = 0.0f;
  std::memcpy(&f, &u, sizeof(f));
  if (!std::isfinite(f)) return std::nullopt;
  return f;
}

std::optional<uint8_t> LoadU8(const rex::kernel::GuestMemory& mem, uint32_t addr) noexcept {
  if (addr < guest_addrs::kGuestMin) return std::nullopt;
  auto v = mem.Load<rex::u8>(addr);
  return v ? std::optional<uint8_t>(*v) : std::nullopt;
}

std::string ReadCStr(const rex::kernel::GuestMemory& mem, uint32_t addr, size_t max_len = 256) {
  if (addr < guest_addrs::kGuestMin || addr > guest_addrs::kGuestMax) return {};
  std::string out;
  out.reserve(std::min<size_t>(max_len, 64));
  for (size_t i = 0; i < max_len; ++i) {
    auto ch = LoadU8(mem, addr + static_cast<uint32_t>(i));
    if (!ch || *ch == 0u) break;
    if (*ch >= 0x20u && *ch <= 0x7Eu) {
      out.push_back(static_cast<char>(*ch));
    } else if (*ch == '\n' || *ch == '\r' || *ch == '\t') {
      out.push_back(' ');
    }
  }
  return out;
}

// BasicStringA layout verified at 0x829C6230: +0x04 is always const char* payload pointer.
std::string ReadBasicString(const rex::kernel::GuestMemory& mem, uint32_t addr,
                            size_t max_len = 256) {
  auto ptr = LoadU32(mem, addr + 4u);
  if (!ptr || *ptr == 0u) return {};
  return ReadCStr(mem, *ptr, max_len);
}

std::string FormatUpgradeId(std::string_view id) {
  std::string out;
  out.reserve(id.size());
  bool cap = true;
  for (char ch : id) {
    if (ch == '_') {
      out.push_back(' ');
      cap = true;
    } else if (cap) {
      out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(ch))));
      cap = false;
    } else {
      out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
  }
  return out;
}

bool ContainsAny(std::string_view hay, std::initializer_list<std::string_view> needles) {
  for (std::string_view n : needles) {
    if (hay.find(n) != std::string_view::npos) return true;
  }
  return false;
}

void ClassifyUpgrade(PauseUpgradeEntry& e) {
  const std::string& id = e.id;
  e.black_suit = ContainsAny(id, {"BLACK", "SYMBIOTE", "TENDRIL", "ICHOR", "BEATDOWN",
                                  "CHOKE", "CAR_THROW", "GROUND_POUND", "GRASP",
                                  "WALL_SMASH", "RAGDOLL", "BIO"});
  if (e.black_suit && ContainsAny(id, {"TENDRIL", "WHIP"})) {
    e.category = SkillCategory::kTendril;
  } else if (ContainsAny(id, {"STRIKE", "WEB_PULL", "WEB_YANK", "CRUSH_TWIST", "GRIND"})) {
    e.category = SkillCategory::kWebStrike;
  } else if (ContainsAny(id, {"AIR", "AERIAL", "EAGLE", "SCORPION", "SWING_KICK"})) {
    e.category = SkillCategory::kAir;
  } else if (ContainsAny(id, {"WALL"})) {
    e.category = SkillCategory::kWall;
  } else if (ContainsAny(id, {"SPECIAL", "RISING_WEB", "MULTI_FURY", "BLIZZARD", "GROUND_POUND",
                              "BEATDOWN", "ICHOR_GRASP", "ICHOR_UPGRADE"})) {
    e.category = SkillCategory::kSpecial;
  } else if (!e.black_suit && ContainsAny(id, {"WEB_BALL", "WEB_UPGRADE", "WEB_SHOT",
                                               "WEB_BLAST", "WEB_SWEEP"})) {
    e.category = SkillCategory::kWebShot;
  } else {
    e.category = SkillCategory::kGround;
  }
}

uint32_t LookupEcsComponent(const rex::kernel::GuestMemory& mem, uint32_t container,
                            uint32_t comp_id) noexcept {
  if (!IsPlausibleGuestPtr(container) || comp_id >= 32u) return 0u;
  auto mask = LoadU32(mem, container + guest_addrs::kCompTableMaskOffset);
  const uint32_t bit = 1u << comp_id;
  if (!mask || (*mask & bit) == 0u) return 0u;
  auto arr = LoadU32(mem, container + guest_addrs::kCompTableArrayOffset);
  if (!arr || !IsPlausibleGuestPtr(*arr)) return 0u;
  const uint32_t idx = static_cast<uint32_t>(__builtin_popcount(*mask & (bit - 1u)));
  auto comp = LoadU32(mem, *arr + idx * 4u);
  return (comp && IsPlausibleGuestPtr(*comp)) ? *comp : 0u;
}

// Walks MSVC std::map RB-tree in g_AlignmentMgr (*(0x82F4F4B4) + 0x04) for key == 1.
// Verified in 0x824A2C50 / 0x82641A30 / 0x82862588.
bool ReadAlignmentNormalized(const rex::kernel::GuestMemory& mem, float& out_norm) noexcept {
  auto mgr = LoadU32(mem, kAlignmentMgrPtrAddr);
  if (!mgr || !IsPlausibleGuestPtr(*mgr)) return false;
  auto head = LoadU32(mem, *mgr + kAlignmentTreeOffset + 4u);
  if (!head || !IsPlausibleGuestPtr(*head)) return false;
  auto node = LoadU32(mem, *head + 4u);  // root
  for (int steps = 0; steps < 32 && node && IsPlausibleGuestPtr(*node); ++steps) {
    if (*node == *head) break;
    auto is_nil = LoadU8(mem, *node + 21u);
    if (!is_nil || *is_nil != 0u) break;
    auto key = LoadI32(mem, *node + 0x0Cu);
    if (!key) break;
    if (*key == 1) {
      auto val_obj = LoadU32(mem, *node + 0x10u);
      if (!val_obj || !IsPlausibleGuestPtr(*val_obj)) return false;
      auto cur = LoadF32(mem, *val_obj + kAlignmentCurOffset);
      auto mn = LoadF32(mem, *val_obj + kAlignmentMinOffset);
      auto mx = LoadF32(mem, *val_obj + kAlignmentMaxOffset);
      if (!cur || !mn || !mx) return false;
      const float span = *mx - *mn;
      if (span <= 0.0001f) return false;
      out_norm = std::clamp((*cur - *mn) / span, 0.0f, 1.0f);
      return true;
    }
    node = LoadU32(mem, *node + ((*key < 1) ? 0x08u : 0x00u));
  }
  return false;
}

void InitAllyDefaults(PauseAllyEntry (&allies)[7]) {
  allies[0] = {"Luke Cage", "Hero assist — Heavy brawler", false, false};
  allies[1] = {"Moon Knight", "Hero assist — Boomerang & strikes", false, false};
  allies[2] = {"Wolverine", "Hero assist — Claws & leaping slash", false, false};
  allies[3] = {"Black Cat", "Symbiote assist — Agile striker", true, false};
  allies[4] = {"Vulture", "Symbiote assist — Aerial swoop", true, false};
  allies[5] = {"Rhino", "Symbiote assist — Heavy charge", true, false};
  allies[6] = {"Electro", "Symbiote assist — Lightning barrage", true, false};
}

}  // namespace

PauseMenuSnapshot SamplePauseMenuSnapshot() noexcept {
  PauseMenuSnapshot out;
  InitAllyDefaults(out.allies);

  rex::kernel::GuestMemory* mem = REX_GUEST_MEMORY();
  if (!mem) return out;
  out.valid = true;

  // --- Player position (Entity::GetWorldPosition 0x823A8D10), suit, XP, combo ---
  if (auto hero_world = LoadU32(*mem, guest_addrs::kHeroWorldPtr);
      hero_world && IsPlausibleGuestPtr(*hero_world)) {
    if (auto player = LoadU32(*mem, *hero_world + guest_addrs::kHeroPlayerOffset);
        player && IsPlausibleGuestPtr(*player)) {
      if (auto p8 = LoadU32(*mem, *player + 0x08u); p8 && IsPlausibleGuestPtr(*p8)) {
        if (auto p4 = LoadU32(*mem, *p8 + 0x04u); p4 && IsPlausibleGuestPtr(*p4)) {
          if (auto p690 = LoadU32(*mem, *p4 + 0x690u); p690 && IsPlausibleGuestPtr(*p690)) {
            if (auto node = LoadU32(*mem, *p690 + 0x10u); node && IsPlausibleGuestPtr(*node)) {
              auto px = LoadF32(*mem, *node + 0x30u);
              auto py = LoadF32(*mem, *node + 0x34u);
              auto pz = LoadF32(*mem, *node + 0x38u);
              if (px && py && pz && std::fabs(*px) < 30000.0f && std::fabs(*pz) < 30000.0f) {
                out.has_player_pos = true;
                out.player_x = *px;
                out.player_y = *py;
                out.player_z = *pz;
              }
            }
          }
        }
      }
      if (auto container = LoadU32(*mem, *player + guest_addrs::kEntityCompContainerOffset)) {
        if (uint32_t spidey = LookupEcsComponent(*mem, *container,
                                                 guest_addrs::kCompIdSpideyInterface)) {
          out.is_black_suit =
              LoadU8(*mem, spidey + guest_addrs::kSpideyBlackSuitByteOffset).value_or(0u) != 0u;
        }
        if (uint32_t comp18 = LookupEcsComponent(*mem, *container, kCompIdProgression)) {
          if (auto xp = LoadF32(*mem, comp18 + kComp18XpOffset)) {
            out.xp = std::max(0, static_cast<int32_t>(*xp));
          }
        }
        if (uint32_t comp19 =
                LookupEcsComponent(*mem, *container, guest_addrs::kCompIdComboCounter)) {
          if (auto c = LoadI32(*mem, comp19 + guest_addrs::kComboCounterOffset)) {
            out.live_combo = (*c >= 0 && *c < 10000) ? *c : 0;
          }
        }
      }
    }
  }

  // --- Alignment / Morality ---
  if (ReadAlignmentNormalized(*mem, out.alignment_norm)) {
    out.has_alignment = true;
  }

  // --- OptionsStruct (saved alignment + best combo) + SaveMgr ---
  if (auto prof_mgr = LoadU32(*mem, guest_addrs::kProfileGlobalsAddr);
      prof_mgr && IsPlausibleGuestPtr(*prof_mgr)) {
    if (auto save_mgr = LoadU32(*mem, *prof_mgr + guest_addrs::kProfileOptionsWrapperOffset);
        save_mgr && IsPlausibleGuestPtr(*save_mgr)) {
      if (auto opts = LoadU32(*mem, *save_mgr + guest_addrs::kOptionsWrapperStructOffset);
          opts && IsPlausibleGuestPtr(*opts)) {
        out.alignment_level = LoadI32(*mem, *opts + 0x48u).value_or(0);
        out.alignment_points = LoadI32(*mem, *opts + 0x4Cu).value_or(0);
        out.best_combo = std::max(0, LoadI32(*mem, *opts + kOptionsBestComboOffset).value_or(0));
        out.best_combo_level =
            std::max(0, LoadI32(*mem, *opts + kOptionsBestComboLevelOffset).value_or(0));
        if (!out.has_alignment && (out.alignment_points != 0 || out.alignment_level != 0)) {
          out.has_alignment = true;
          out.alignment_norm =
              std::clamp(0.5f + static_cast<float>(out.alignment_points) / 200.0f, 0.0f, 1.0f);
        }
        // SaveMgr inner fields (verified in 0x826C5390 / 0x826C5620 / 0x826C5648)
        out.save_busy = LoadU8(*mem, *opts + kSaveInnerBusyOffset).value_or(0u) != 0u;
        const auto slots_base = LoadU32(*mem, *opts + kSaveInnerSlotsPtrOffset);
        for (int32_t i = 0; i < 4; ++i) {
          PauseSaveSlot& slot = out.save_slots[i];
          slot.index = i;
          slot.status =
              LoadI32(*mem, *opts + kSaveInnerSlotStatusBaseOffset + static_cast<uint32_t>(i) * 4u)
                  .value_or(0);
          if (slots_base && IsPlausibleGuestPtr(*slots_base)) {
            const uint32_t entry = *slots_base + static_cast<uint32_t>(i) * kSaveSlotStride;
            const int32_t id = LoadI32(*mem, entry + 0x00u).value_or(-1);
            const uint32_t ready = LoadU32(*mem, entry + 0x68u).value_or(0u);
            if (id != -1 && ready != 0u && (slot.status == 1 || slot.status == 2)) {
              const int32_t yr = LoadI32(*mem, entry + 0x50u).value_or(0);
              const int32_t mo = LoadI32(*mem, entry + 0x4Cu).value_or(0);
              const int32_t dy = LoadI32(*mem, entry + 0x48u).value_or(0);
              const int32_t hr = LoadI32(*mem, entry + 0x44u).value_or(0);
              const int32_t mn = LoadI32(*mem, entry + 0x40u).value_or(0);
              if (yr >= 70 && yr <= 300 && mo >= 0 && mo <= 11 && dy >= 1 && dy <= 31) {
                slot.valid = true;
                slot.year = yr + 1900;
                slot.month = mo + 1;
                slot.day = dy;
                slot.hour = std::clamp(hr, 0, 23);
                slot.minute = std::clamp(mn, 0, 59);
              }
            }
          }
        }
      }
      // Fallback: SaveMgr inner may be at *(save_mgr + 0x04) identical to opts
      (void)kSaveInnerOffset;
    }
  }

  // CanSave() logic verified at 0x825CB8A8:
  if (auto game = LoadU32(*mem, guest_addrs::kGameSingletonPtr);
      game && IsPlausibleGuestPtr(*game)) {
    const uint32_t mission_state = LoadU32(*mem, *game + guest_addrs::kGameMissionStateOffset)
                                       .value_or(4u);
    const uint8_t flag_2c8 = LoadU8(*mem, *game + kGameCanSaveFlagOffset).value_or(0u);
    out.can_save = (mission_state != 4u) || (flag_2c8 != 0u);
  }

  // --- Active Mission & Objectives + Collectible Spiders (g_MissionMgr = *(0x82E16F54)) ---
  if (auto mm = LoadU32(*mem, kMissionMgrPtrAddr); mm && IsPlausibleGuestPtr(*mm)) {
    out.spiders_total = std::max(0, LoadI32(*mem, *mm + kMissionMgrSpidersTotalOffset).value_or(0));
    out.spiders_collected =
        std::max(0, LoadI32(*mem, *mm + kMissionMgrSpidersHaveOffset).value_or(0));
    const int32_t count =
        std::clamp(LoadI32(*mem, *mm + kMissionMgrCountOffset).value_or(0), 0, 128);
    const auto arr = LoadU32(*mem, *mm + kMissionMgrArrayOffset);
    const auto meta_arr = LoadU32(*mem, *mm + kMissionMgrMetaArrayOffset);
    if (arr && IsPlausibleGuestPtr(*arr)) {
      for (int32_t i = 0; i < count; ++i) {
        auto m = LoadU32(*mem, *arr + static_cast<uint32_t>(i) * 4u);
        if (!m || !IsPlausibleGuestPtr(*m)) continue;
        const int32_t state = LoadI32(*mem, *m + kMissionStateOffset).value_or(0);
        // Active states: 3, 4, 6, 7 (verified in 0x8273A590). Skip 8/9 (done/hidden).
        if (state != 3 && state != 4 && state != 6 && state != 7) continue;
        std::string title = ReadBasicString(*mem, *m + kMissionTitleOffset, 128);
        if (title.empty()) continue;
        out.mission_title = std::move(title);
        if (meta_arr && IsPlausibleGuestPtr(*meta_arr)) {
          const uint32_t flags =
              LoadU32(*mem, *meta_arr + static_cast<uint32_t>(i) * kMissionMetaStride +
                                kMissionMetaFlagsOffset)
                  .value_or(0u);
          out.mission_optional = (flags == 16u);
        }
        bool has_priority = false;
        uint32_t objs[2] = {
            LoadU32(*mem, *m + kMissionObj0Offset).value_or(0u),
            LoadU32(*mem, *m + kMissionObj1Offset).value_or(0u),
        };
        for (uint32_t obj : objs) {
          if (obj && IsPlausibleGuestPtr(obj) &&
              LoadI32(*mem, obj + kObjectiveStateOffset).value_or(0) == 6) {
            has_priority = true;
          }
        }
        for (uint32_t obj : objs) {
          if (!obj || !IsPlausibleGuestPtr(obj)) continue;
          const int32_t ost = LoadI32(*mem, obj + kObjectiveStateOffset).value_or(0);
          if (ost < 2) continue;
          if (has_priority && ost != 6) continue;
          std::string txt = ReadBasicString(*mem, obj + kObjectiveTextOffset, 192);
          if (!txt.empty()) {
            out.mission_objectives.push_back(std::move(txt));
          }
        }
        break;
      }
    }
  }

  // --- Map Markers (MapMgr = *(UIFrontEnd + 0x12C), +0x100, 450 x 0x50 B) ---
  if (auto fe = LoadU32(*mem, guest_addrs::kIGOSystemFrontEnd); fe && IsPlausibleGuestPtr(*fe)) {
    if (auto map_mgr = LoadU32(*mem, *fe + guest_addrs::kFrontEndMapMgrOffset);
        map_mgr && IsPlausibleGuestPtr(*map_mgr)) {
      out.markers.reserve(64);
      for (uint32_t i = 0; i < kMapMgrMarkerCount && out.markers.size() < 128; ++i) {
        const uint32_t entry = *map_mgr + kMapMgrMarkersOffset + i * kMapMgrMarkerStride;
        const int32_t kind = LoadI32(*mem, entry + 0x18u).value_or(kMapMarkerKindEmpty);
        if (kind == kMapMarkerKindEmpty || kind < 0 || kind > 0x40) continue;
        const uint8_t shown = LoadU8(*mem, entry + 0x20u).value_or(0u);
        if (shown == 0u) continue;
        auto mx = LoadF32(*mem, entry + 0x04u);
        auto my = LoadF32(*mem, entry + 0x08u);
        auto mz = LoadF32(*mem, entry + 0x0Cu);
        if (!mx || !my || !mz) continue;
        if (*mx == 0.0f && *mz == 0.0f) continue;
        if (std::fabs(*mx) > 30000.0f || std::fabs(*mz) > 30000.0f) continue;
        PauseMapMarker mk;
        mk.x = *mx;
        mk.y = *my;
        mk.z = *mz;
        mk.kind = kind;
        mk.handle = LoadI32(*mem, entry + 0x28u).value_or(-1);
        mk.label = ReadBasicString(*mem, entry + 0x34u, 96);
        out.markers.push_back(std::move(mk));
      }
    }
  }

  // --- Allies (g_SummonMgr = *(0x82F4F970)) ---
  if (auto sm = LoadU32(*mem, guest_addrs::kSummonMgrPtr); sm && IsPlausibleGuestPtr(*sm)) {
    const auto begin = LoadU32(*mem, *sm + kSummonMgrBeginOffset);
    const auto end = LoadU32(*mem, *sm + kSummonMgrEndOffset);
    if (begin && end && IsPlausibleGuestPtr(*begin) && *end >= *begin) {
      const uint32_t count = std::min<uint32_t>((*end - *begin) / 4u, 32u);
      for (uint32_t i = 0; i < count; ++i) {
        auto entry = LoadU32(*mem, *begin + i * 4u);
        if (!entry || !IsPlausibleGuestPtr(*entry)) continue;
        const int32_t id = LoadI32(*mem, *entry + kSummonEntryAllyIdOffset).value_or(-1);
        if (id == 2) out.allies[0].unlocked = true;
        else if (id == 16) out.allies[1].unlocked = true;
        else if (id == 17) out.allies[2].unlocked = true;
        else if (id == 5 || id == 46) out.allies[3].unlocked = true;
        else if (id == 18) out.allies[4].unlocked = true;
        else if (id == 21) out.allies[5].unlocked = true;
        else if (id == 19) out.allies[6].unlocked = true;
      }
    }
  }

  // --- Upgrades + Hero Level Thresholds (UpgradeMgr = *(0x82F4F4CC)) ---
  if (auto um = LoadU32(*mem, guest_addrs::kUpgradeMgrPtr); um && IsPlausibleGuestPtr(*um)) {
    const int32_t max_lv =
        std::clamp(LoadI32(*mem, *um + kUpgradeMgrMaxLevelOffset).value_or(0), 0, 64);
    out.hero_max_level = max_lv;
    if (max_lv > 0) {
      if (auto thresh = LoadU32(*mem, *um + kUpgradeMgrThresholdsOffset);
          thresh && IsPlausibleGuestPtr(*thresh)) {
        int32_t lv = 0;
        for (int32_t i = 0; i < max_lv; ++i) {
          const int32_t req =
              LoadI32(*mem, *thresh + static_cast<uint32_t>(i) * 4u).value_or(0x7FFFFFFF);
          if (out.spiders_collected >= req) {
            lv = i + 1;
          } else {
            out.spiders_next_level = std::max(0, req - out.spiders_collected);
            break;
          }
        }
        out.hero_level = lv;
      }
    }

    const int32_t count =
        std::clamp(LoadI32(*mem, *um + guest_addrs::kUpgradeMgrCountOffset).value_or(0), 0, 256);
    if (auto arr = LoadU32(*mem, *um + guest_addrs::kUpgradeMgrArrayOffset);
        arr && IsPlausibleGuestPtr(*arr)) {
      out.upgrades.reserve(static_cast<size_t>(count));
      for (int32_t i = 0; i < count; ++i) {
        auto item = LoadU32(*mem, *arr + static_cast<uint32_t>(i) * 4u);
        if (!item || !IsPlausibleGuestPtr(*item)) continue;
        PauseUpgradeEntry e;
        e.index = i;
        if (auto id_ptr = LoadU32(*mem, *item + guest_addrs::kUpgradeItemIdStrOffset)) {
          e.id = ReadCStr(*mem, *id_ptr, 64);
        }
        if (e.id.empty()) continue;
        e.name = ReadBasicString(*mem, *item + kUpgradeItemNameOffset, 96);
        if (e.name.empty()) e.name = FormatUpgradeId(e.id);
        e.desc = ReadBasicString(*mem, *item + kUpgradeItemDescOffset, 256);
        e.instr = ReadBasicString(*mem, *item + kUpgradeItemInstrOffset, 256);
        e.cost = LoadF32(*mem, *item + kUpgradeItemCostOffset).value_or(0.0f);
        e.state = LoadI32(*mem, *item + kUpgradeItemStateOffset).value_or(0);
        ClassifyUpgrade(e);
        if (e.black_suit) {
          ++out.black_total;
          if (e.state == 3) ++out.black_owned;
        } else {
          ++out.red_total;
          if (e.state == 3) ++out.red_owned;
        }
        out.upgrades.push_back(std::move(e));
      }
    }
  }

  return out;
}

void RequestUpgradePurchase(int32_t upgrade_index) noexcept {
  if (upgrade_index >= 0) {
    g_pending_buy_idx.store(upgrade_index, std::memory_order_release);
  }
}

void RequestPlayUiSfx(const char* event_name) noexcept {
  if (event_name != nullptr && event_name[0] != '\0') {
    g_pending_sfx.store(event_name, std::memory_order_release);
  }
}

void RequestClosePauseMenu() noexcept {
  g_pending_close_pause.store(true, std::memory_order_release);
}

void RequestPauseDataRefresh() noexcept {
  g_pending_refresh.store(true, std::memory_order_release);
}

int32_t TakePendingUpgradePurchase() noexcept {
  return g_pending_buy_idx.exchange(-1, std::memory_order_acq_rel);
}

const char* TakePendingUiSfx() noexcept {
  return g_pending_sfx.exchange(nullptr, std::memory_order_acq_rel);
}

bool TakePendingClosePauseMenu() noexcept {
  return g_pending_close_pause.exchange(false, std::memory_order_acq_rel);
}

bool TakePendingPauseDataRefresh() noexcept {
  return g_pending_refresh.exchange(false, std::memory_order_acq_rel);
}

void SetPauseHubInputBlocked(bool blocked) noexcept {
  g_input_blocked.store(blocked, std::memory_order_release);
}

bool IsPauseHubInputBlocked() noexcept {
  return g_input_blocked.load(std::memory_order_acquire);
}

}  // namespace wos::hooks
