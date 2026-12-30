// Read-only guest-memory sampler + thread-safe action queue for the native WoS-City-style
// Pause Hub (Map, Skills, Allies, Status, Settings, Game).
// All addresses and struct layouts are verified from default.xex in REA/14 and REA/15.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace wos::hooks {

enum class SkillCategory : uint8_t {
  kGround = 0,
  kAir,
  kWall,
  kWebStrike,
  kSpecial,
  kWebShot,
  kTendril,
  kCount,
};

struct PauseMapMarker {
  float x = 0.0f;
  float y = 0.0f;
  float z = 0.0f;
  int32_t kind = 0x38;  // 0x38 = empty
  int32_t handle = -1;
  std::string label;
};

struct PauseUpgradeEntry {
  int32_t index = -1;     // Index inside UpgradeMgr array (passed to Purchase).
  std::string id;         // Internal ID (e.g. "PUNCH_FLURRY_1").
  std::string name;       // Display name (localized from guest, or formatted from ID).
  std::string desc;       // Description (localized from guest if resolved).
  std::string instr;      // Button instruction text (localized from guest if resolved).
  float cost = 0.0f;
  int32_t state = 0;      // 0 = locked, 1 = available, 3 = purchased.
  bool black_suit = false;
  SkillCategory category = SkillCategory::kGround;
};

struct PauseAllyEntry {
  const char* name = "";
  const char* role = "";
  bool symbiote_side = false;
  bool unlocked = false;
};

struct PauseSaveSlot {
  int32_t index = 0;
  int32_t status = 0;     // 0 = empty, 1/2 = occupied/valid
  bool valid = false;
  int32_t year = 0;
  int32_t month = 0;
  int32_t day = 0;
  int32_t hour = 0;
  int32_t minute = 0;
};

struct PauseMenuSnapshot {
  bool valid = false;

  // Player world position & suit
  bool has_player_pos = false;
  float player_x = 0.0f;
  float player_y = 0.0f;
  float player_z = 0.0f;
  bool is_black_suit = false;

  // Alignment / morality (0.0 = Symbiote, 1.0 = Hero; bad_pct = 0..100 where 100 = Symbiote)
  bool has_alignment = false;
  float alignment_norm = 0.5f;   // 0..1 (1 = Hero, 0 = Symbiote)
  int32_t alignment_points = 0;
  int32_t alignment_level = 0;

  // XP & Progression
  int32_t xp = 0;
  int32_t spiders_collected = 0;
  int32_t spiders_total = 0;
  int32_t spiders_next_level = 0;
  int32_t hero_level = 0;
  int32_t hero_max_level = 0;
  int32_t best_combo = 0;
  int32_t best_combo_level = 0;
  int32_t live_combo = 0;
  int32_t red_owned = 0;
  int32_t red_total = 0;
  int32_t black_owned = 0;
  int32_t black_total = 0;

  // Active Mission & Objectives
  std::string mission_title;
  std::vector<std::string> mission_objectives;
  bool mission_optional = false;

  // Live Map Markers (excluding empty kind == 0x38)
  std::vector<PauseMapMarker> markers;

  // All Upgrades (117 from UpgradeMgr)
  std::vector<PauseUpgradeEntry> upgrades;

  // Allies (7 real slots from g_SummonMgr)
  PauseAllyEntry allies[7]{};

  // Save/Load state
  bool can_save = false;
  bool save_busy = false;
  PauseSaveSlot save_slots[4]{};
};

/** Samples all verified guest pause-menu data safely (call only while Pause Hub is visible). */
PauseMenuSnapshot SamplePauseMenuSnapshot() noexcept;

/** Thread-safe UI->guest action queues (executed on the guest thread in PauseRoot::Update). */
void RequestUpgradePurchase(int32_t upgrade_index) noexcept;
void RequestPlayUiSfx(const char* event_name) noexcept;
void RequestClosePauseMenu() noexcept;
void RequestPauseDataRefresh() noexcept;

/** Consumed by menu_options_hooks.cpp guest-thread hooks. */
int32_t TakePendingUpgradePurchase() noexcept;
const char* TakePendingUiSfx() noexcept;
bool TakePendingClosePauseMenu() noexcept;
bool TakePendingPauseDataRefresh() noexcept;

/** Gates XInput swallowing in XenonPad::Update so physical pads never leak into hidden Pause UI. */
void SetPauseHubInputBlocked(bool blocked) noexcept;
bool IsPauseHubInputBlocked() noexcept;

}  // namespace wos::hooks
