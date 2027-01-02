#include "hooks/game_state_model.h"

#include <algorithm>
#include <string>

namespace wos::hooks {

bool IsMoviePlaying(const GuestSnapshot& s) noexcept {
  return (s.movie_player_ptr != 0 && s.movie_state == 1) || s.bink_stream_handle != 0;
}

GameUiMode ClassifyGuestState(const GuestSnapshot& s) noexcept {
  if (!s.memory_ready) {
    return GameUiMode::kUnknown;
  }

  // Menus, pause screens, upgrades, and dialogs ALWAYS take precedence over embedded Bink movies
  // (e.g. PAUSE MENU -> UPGRADES plays a move-preview clip with movie=1 while pause=1).
  if (s.dialog_visible || s.main_menu_visible || s.pause_widget_visible ||
      s.map_or_upgrade_visible) {
    return GameUiMode::kMenu;
  }

  if (IsMoviePlaying(s)) {
    return GameUiMode::kCutscene;
  }

  if (s.start_screen_visible || s.legal_screen_visible) {
    return GameUiMode::kStartScreen;
  }

  const bool world_live =
      s.frontend_ptr != 0 && s.frontend_state >= 4 && s.game_load_state == 0 &&
      s.game_sub_state == 0 && s.world_ready_byte != 0 && s.world_busy_nodes == 0 &&
      s.fe_load_flag_a == 0 && s.fe_load_mask == 0 && s.game_mission_state >= 1u;
  if (s.loading_tip_active && !s.qte_active && !world_live) {
    return GameUiMode::kLoading;
  }

  // 1. REAL QTE / TOA ALWAYS WINS over cutscene/camera/freeze signals (REA/04 §5 & Doc 03 §3)!
  // Do NOT treat qte_banner_active (fe_load_mask & 0x08 == IGO3DBlackScreen / letterbox / curtain)
  // as a QTE — in LOGS_043 at 17:17:32 it forced real cutscenes back to kGameplay in 16 ms!
  const bool qte_override = s.qte_active || s.toa_active;
  // Real in-engine cutscene player (*(0x82E17640)) OR legacy CutsceneMgr (*(0x82F4E3E8)) OR
  // fullscreen 2D cutscene quad (0x82DBBF6C) OR hero-freeze/animated-cam passive cutscene.
  // Do NOT trust stuck 0x82F4E3F0 byte (proven stuck at 1 after cutscenes end).
  const bool legacy_cutscene =
      (s.cutscene_debug_off == 0 && s.cutscene_mgr_ptr != 0 && s.cutscene_mgr_playing != 0);
  const bool real_cutscene = s.cutscene_player_playing || s.display_cutscene_quad ||
                             (s.hero_frozen && s.animated_cam_active);
  const bool cutscene_playing = legacy_cutscene || real_cutscene;
  if (cutscene_playing) {
    if (qte_override) {
      return GameUiMode::kGameplay;
    }
    return GameUiMode::kCutscene;
  }

  if (s.frontend_ptr == 0) {
    return GameUiMode::kUnknown;
  }

  if (s.frontend_state != 0) {
    // State 1 is initial frontend startup when no menu widget is visible yet.
    if (s.frontend_state == 1) {
      return GameUiMode::kStartScreen;
    }
    // Disassembly of 0x825be2c8 proves fe_load_mask (UIFrontEnd+0x2D4) is a UI widget/profile
    // visibility bitmask (0x01/0x02 profile flags, 0x04 map, 0x08 widget+0x130, 0x10 widget+0x158,
    // 0x20 dialog+0xE8) — NEVER a loading barrier! Treating mask!=0 as loading softlocked touch
    // controls during Prelude's "Tap [RT] once to Web-Zip" QTE (fe_state=5, state=0, mission=4,
    // world_ready=1, busy_nodes=0, fe_flags=0/0, mask=0xA -> 0x2 -> 0x1).
    // Likewise fe_load_flag_b (0x82DBBD56) is Curtain_Show driven by BeginSense (LT Spider-Sense).
    if (s.frontend_state >= 4) {
      // LOGS_016 line 480-481 proved loading screen reports fe_state=4, state=0, mission=0,
      // world_ready=1, busy_nodes=0, mask=0x8 BEFORE gameplay actually begins. Loaded saves
      // (CONTINUE in main.71 _020.log) report fe_state=4, state=0, sub=0, mission=1,
      // world_ready=1, busy_nodes=0, fe_flags=0/0, mask=0x0 once gameplay is live!
      // Keep loading when mission==0, or mission<4 while mask!=0 (still loading).
      const bool mission_loading =
          (s.game_mission_state == 0u) || (s.game_mission_state < 4u && s.fe_load_mask != 0u);
      const bool load_barrier_active =
          s.game_load_state != 0 || s.world_busy_nodes != 0 || s.fe_load_flag_a != 0 ||
          !s.world_ready_byte || (mission_loading && !s.qte_active);
      if (load_barrier_active) {
        return GameUiMode::kLoading;
      }
      // hud_vis (r144/r50) is NOT a reliable cutscene signal (main.64 proved r144==0 in normal
      // gameplay). Removed completely as a kCutscene override; kept diagnostic-only in wos: ctx.
      return GameUiMode::kGameplay;
    }
    return GameUiMode::kMenu;
  }

  // UIFrontEnd state 0 with no active menu/start/legal/movie/cutscene is a front-end curtain or
  // transition between screens (e.g. legal -> Bink intro -> PRESS START), never 3D gameplay.
  return GameUiMode::kLoading;
}

const char* GameUiModeName(GameUiMode mode) noexcept {
  switch (mode) {
    case GameUiMode::kUnknown:
      return "unknown";
    case GameUiMode::kCutscene:
      return "cutscene";
    case GameUiMode::kStartScreen:
      return "start_screen";
    case GameUiMode::kMenu:
      return "menu";
    case GameUiMode::kGameplay:
      return "gameplay";
    case GameUiMode::kLoading:
      return "loading";
  }
  return "unknown";
}

AspectMode ParseAspectMode(std::string_view text) noexcept {
  if (text == "16:9") {
    return AspectMode::k16x9Classic;
  }
  if (text == "stretch") {
    return AspectMode::kStretch;
  }
  return AspectMode::kUltrawide;
}

const char* AspectModeName(AspectMode mode) noexcept {
  switch (mode) {
    case AspectMode::kUltrawide:
      return "ultrawide";
    case AspectMode::k16x9Classic:
      return "16:9";
    case AspectMode::kStretch:
      return "stretch";
  }
  return "ultrawide";
}

PresentAspectPlan ComputePresentAspectPlan(AspectMode mode, bool movie_playing, bool fmv_fill,
                                           int32_t window_w, int32_t window_h) noexcept {
  constexpr float kAspect16x9 = 16.0f / 9.0f;
  switch (mode) {
    case AspectMode::kStretch:
      return PresentAspectPlan{false, "", kAspect16x9};
    case AspectMode::k16x9Classic:
      return PresentAspectPlan{true, "16:9", kAspect16x9};
    case AspectMode::kUltrawide:
      if (window_w <= window_h || window_h <= 0) {
        return PresentAspectPlan{true, "16:9", kAspect16x9};
      }
      if (movie_playing) {
        return fmv_fill ? PresentAspectPlan{false, "", kAspect16x9}
                        : PresentAspectPlan{true, "16:9", kAspect16x9};
      }
      return PresentAspectPlan{
          true,
          std::to_string(window_w) + ":" + std::to_string(window_h),
          static_cast<float>(window_w) / static_cast<float>(window_h),
      };
  }
  return PresentAspectPlan{};
}

MenuTapAction ResolveMenuTapAction(const GuestSnapshot& s, float nx, float ny) noexcept {
  // UIMainMenu page 0 draws evenly spaced text rows at left of screen (x ~ 0.23..0.46):
  // NEW GAME (0), CONTINUE [date] (1), LOAD GAME (2), VIBRATION (3), CREDITS (4), OPTIONS (5).
  // Measured directly from device captures: rows begin at y = 0.598 with uniform pitch 0.025.
  if (s.main_menu_visible && s.main_menu_subpage == 0 && s.main_menu_item_count > 1 &&
      s.main_menu_selected >= 0) {
    constexpr float kFirstRowY = 0.598f;
    constexpr float kRowPitch = 0.025f;
    const int visible_slots = std::clamp(s.main_menu_item_count, 2, 7);
    const auto row_y = [](int index) { return kFirstRowY + static_cast<float>(index) * kRowPitch; };
    const float list_top = kFirstRowY - kRowPitch * 0.65f;
    const float list_bottom = row_y(visible_slots - 1) + kRowPitch * 0.70f;
    if (nx >= 0.19f && nx <= 0.58f && ny >= list_top && ny <= list_bottom) {
      int slot = -1;
      for (int index = 0; index < visible_slots; ++index) {
        const float top = (index == 0) ? list_top : (row_y(index) - kRowPitch * 0.5f);
        const float bottom =
            (index + 1 == visible_slots) ? list_bottom : (row_y(index) + kRowPitch * 0.5f);
        if (ny >= top && ny < bottom) {
          slot = index;
          break;
        }
      }
      if (slot < 0) {
        return MenuTapAction{};
      }
      const int target = std::max(0, s.main_menu_scroll_top) + slot;
      return MenuTapAction{
          .dpad_steps = target - s.main_menu_selected,
          .send_confirm = true,
      };
    }
    return MenuTapAction{};
  }

  // On modal confirmation dialogs, tapping in the central dialog band confirms the highlighted
  // option; dedicated D-pad, Select, Storage, Back, and Tab controls handle explicit navigation.
  if (s.dialog_visible && nx >= 0.24f && nx <= 0.76f && ny >= 0.28f && ny <= 0.72f) {
    return MenuTapAction{
        .dpad_steps = 0,
        .send_confirm = true,
    };
  }
  return MenuTapAction{};
}

MenuTapAction ResolveStoryChoiceTapAction(const GuestSnapshot& s, float nx, float ny) noexcept {
  if (!s.story_choice_active) {
    return MenuTapAction{};
  }
  const int current = s.rvb_selected != 0u ? 1 : 0;
  constexpr float kLeftX = 0.325f;
  constexpr float kRightX = 0.675f;
  constexpr float kPathY = 0.68f;
  constexpr float kPathR = 0.115f;
  const float ldx = nx - kLeftX;
  const float ldy = ny - kPathY;
  if (ldx * ldx + ldy * ldy <= kPathR * kPathR) {
    return MenuTapAction{.dpad_horizontal_steps = (0 - current), .send_confirm = false};
  }
  const float rdx = nx - kRightX;
  const float rdy = ny - kPathY;
  if (rdx * rdx + rdy * rdy <= kPathR * kPathR) {
    return MenuTapAction{.dpad_horizontal_steps = (1 - current), .send_confirm = false};
  }
  // Central bottom SELECT/CONFIRM button drawn by DrawStoryChoice.
  if (nx >= 0.38f && nx <= 0.62f && ny >= 0.815f && ny <= 0.925f) {
    return MenuTapAction{.send_confirm = true};
  }
  return MenuTapAction{};
}

namespace {

char AsciiLower(char c) noexcept {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

bool ContainsCI(std::string_view hay, std::string_view needle) noexcept {
  if (needle.empty() || needle.size() > hay.size()) {
    return false;
  }
  for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
    bool match = true;
    for (size_t j = 0; j < needle.size(); ++j) {
      if (AsciiLower(hay[i + j]) != AsciiLower(needle[j])) {
        match = false;
        break;
      }
    }
    if (match) {
      return true;
    }
  }
  return false;
}

bool StartsWithCI(std::string_view s, std::string_view prefix) noexcept {
  if (prefix.size() > s.size()) {
    return false;
  }
  for (size_t i = 0; i < prefix.size(); ++i) {
    if (AsciiLower(s[i]) != AsciiLower(prefix[i])) {
      return false;
    }
  }
  return true;
}

int32_t MapTildeTokenButton(std::string_view tok, const char** out_label) noexcept {
  using namespace guest_addrs;
  if (StartsWithCI(tok, "~circle") || StartsWithCI(tok, "~web") || StartsWithCI(tok, "~cancel")) {
    if (out_label) *out_label = "WEB SHOT";
    return kGameBtnB;
  }
  if (StartsWithCI(tok, "~swing") || StartsWithCI(tok, "~r2")) {
    if (out_label) *out_label = "WEB-ZIP";
    return kGameBtnRT;
  }
  if (StartsWithCI(tok, "~l2") || StartsWithCI(tok, "~senses")) {
    if (out_label) *out_label = "SENSE";
    return kGameBtnLT;
  }
  if (StartsWithCI(tok, "~square") || StartsWithCI(tok, "~attack") ||
      StartsWithCI(tok, "~light_attack") || StartsWithCI(tok, "~heavy_attack")) {
    if (out_label) *out_label = "MASH";
    return kGameBtnX;
  }
  if (StartsWithCI(tok, "~triangle") || StartsWithCI(tok, "~counter")) {
    if (out_label) *out_label = "STRIKE";
    return kGameBtnY;
  }
  if (StartsWithCI(tok, "~jump") || StartsWithCI(tok, "~cross") || StartsWithCI(tok, "~confirm")) {
    if (out_label) *out_label = "JUMP";
    return kGameBtnA;
  }
  if (StartsWithCI(tok, "~l1") || StartsWithCI(tok, "~sprint")) {
    if (out_label) *out_label = "SPRINT";
    return kGameBtnLB;
  }
  if (StartsWithCI(tok, "~r1") || StartsWithCI(tok, "~interactweb") ||
      StartsWithCI(tok, "~interact")) {
    if (out_label) *out_label = "CLIMB";
    return kGameBtnRB;
  }
  return -1;
}

}  // namespace

TildePromptKind ClassifyTildePrompt(std::string_view sentence, std::string_view token,
                                    int32_t* out_button_id, const char** out_label) noexcept {
  if (out_button_id) *out_button_id = -1;
  if (out_label) *out_label = nullptr;
  if (sentence.empty() || token.empty()) {
    return TildePromptKind::kNone;
  }

  // 1. Loading-screen tips (verified from _013.log).
  if (ContainsCI(sentence, "Target-Lock") || ContainsCI(sentence, "LOADING") ||
      ContainsCI(sentence, "civilians, then press")) {
    return TildePromptKind::kLoadingTip;
  }

  // 2. Passive tutorial info banners, civilian rescue hints & menu legends (must NOT trigger QTE
  //    mode or loading mode — verified from _100.log and REA/extracted/globaltext_english_5050.txt).
  if (ContainsCI(sentence, "NAVIGATE") || ContainsCI(sentence, "STORAGE DEVICE") ||
      ContainsCI(sentence, "to lock onto civilian") ||
      ContainsCI(sentence, "exploding vehicle") ||
      ContainsCI(sentence, "camera lock") ||
      ContainsCI(sentence, "Pedestrians in danger") ||
      ContainsCI(sentence, "civilian is injured") ||
      ContainsCI(sentence, "quickly pick them up") ||
      ContainsCI(sentence, "Upgrade Screen") || ContainsCI(sentence, "Mission Screen") ||
      ContainsCI(sentence, "Special-Meter") || ContainsCI(sentence, "dismiss ally") ||
      ContainsCI(sentence, "swing farther") || ContainsCI(sentence, "power swing") ||
      ContainsCI(sentence, "Pull and hold") || ContainsCI(sentence, "Pulling and holding") ||
      ContainsCI(sentence, "Spider-Sense") || ContainsCI(sentence, "attack enemies on the ground") ||
      ContainsCI(sentence, "while crawling on a wall") ||
      ContainsCI(sentence, "attach and swing around poles") ||
      ContainsCI(sentence, "target locks a specific") ||
      ContainsCI(sentence, "lock the camera on a target") ||
      ContainsCI(sentence, "locate cars and mission objectives") ||
      ContainsCI(sentence, "while touching a wall") ||
      ContainsCI(sentence, "moves between targets") ||
      ContainsCI(sentence, "Web-Strike") ||
      ContainsCI(sentence, "to Web-Zip") ||
      ContainsCI(sentence, "to Wall-Zip") ||
      ContainsCI(sentence, "to grab onto pole") ||
      ContainsCI(sentence, "to climb over") ||
      ContainsCI(sentence, "Try this move now") ||
      ContainsCI(sentence, "Red path -") ||
      ContainsCI(sentence, "Black path -")) {
    return TildePromptKind::kNone;
  }

  // 3. Genuine interactive QTE / struggle / finisher directives ONLY.
  //    Broad prose keywords ("Quickly ", "to grab", "to throw", "to save civilians", "Tap ~swing",
  //    etc.) were removed because they matched 40+ normal gameplay tutorial sentences in
  //    GLOBALTEXT_ENGLISH and locked players out of missions.
  const bool is_interactive =
      ContainsCI(sentence, "Rapidly ") || ContainsCI(sentence, "Mash ") ||
      ContainsCI(sentence, "break free") || ContainsCI(sentence, "to finish") ||
      ContainsCI(sentence, "finisher") || ContainsCI(sentence, "to rip") ||
      ContainsCI(sentence, "to wrench") || ContainsCI(sentence, "to pry") ||
      ContainsCI(sentence, "to disarm") || ContainsCI(sentence, "to shake off") ||
      ContainsCI(sentence, "to struggle") || ContainsCI(sentence, "Test of ");
  if (!is_interactive) {
    return TildePromptKind::kNone;
  }

  const char* label = nullptr;
  const int32_t bid = MapTildeTokenButton(token, &label);
  if (bid < 0) {
    return TildePromptKind::kNone;
  }

  if (ContainsCI(sentence, "grab and throw") || ContainsCI(sentence, "vehicle") ||
      ContainsCI(sentence, "to grab") || ContainsCI(sentence, "to throw")) {
    label = "GRAB";
  } else if (ContainsCI(sentence, "save civilians") || ContainsCI(sentence, "to rescue")) {
    label = "SAVE";
  } else if (ContainsCI(sentence, "Rapidly") || ContainsCI(sentence, "Mash") ||
             ContainsCI(sentence, "break free") || ContainsCI(sentence, "to escape") ||
             ContainsCI(sentence, "struggle") || ContainsCI(sentence, "shake off")) {
    label = "MASH";
  } else if (ContainsCI(sentence, "finish")) {
    label = "FINISH";
  } else if (ContainsCI(sentence, "counter") || ContainsCI(sentence, "deflect")) {
    label = "COUNTER";
  } else if (ContainsCI(sentence, "dodge")) {
    label = "DODGE";
  } else if (ContainsCI(sentence, "shoot webs")) {
    label = "WEB SHOT";
  } else if (ContainsCI(sentence, "web-zip")) {
    label = "WEB-ZIP";
  } else if (ContainsCI(sentence, "hold ") || ContainsCI(sentence, "to rip") ||
             ContainsCI(sentence, "to pull") || ContainsCI(sentence, "to pry") ||
             ContainsCI(sentence, "to wrench")) {
    label = "HOLD";
  }

  if (out_button_id) *out_button_id = bid;
  if (out_label) *out_label = label;
  return TildePromptKind::kQte;
}

void ApplyUpgradeIdToAbilities(std::string_view id, int32_t state,
                               UnlockedAbilities& out) noexcept {
  if (id.empty() || state != 3) {
    return;
  }
  using UA = UnlockedAbilities;
  auto eq = [&](std::string_view k) { return id == k; };
  auto pfx = [&](std::string_view k) { return StartsWithCI(id, k); };

  if (pfx("WEB_FLURRY_")) {
    out.bits |= UA::kWebFlurry;
  } else if (eq("WEB_BLAST_1")) {
    out.bits |= UA::kWebBlast;
    out.web_blast_tier = std::max<uint8_t>(out.web_blast_tier, 1);
  } else if (eq("WEB_BLAST_2")) {
    out.bits |= UA::kWebBlast;
    out.web_blast_tier = std::max<uint8_t>(out.web_blast_tier, 2);
  } else if (eq("WEB_BLAST_3")) {
    out.bits |= UA::kWebBlast;
    out.web_blast_tier = std::max<uint8_t>(out.web_blast_tier, 3);
  } else if (eq("SPIDEY_TORNADO_UPGRADE_1")) {
    out.bits |= UA::kSpideyTornado;
  } else if (eq("PUNCH_FLURRY_1")) {
    out.bits |= UA::kPunchFlurry;
    out.punch_flurry_tier = std::max<uint8_t>(out.punch_flurry_tier, 1);
  } else if (eq("PUNCH_FLURRY_2")) {
    out.bits |= UA::kPunchFlurry;
    out.punch_flurry_tier = std::max<uint8_t>(out.punch_flurry_tier, 2);
  } else if (eq("PUNCH_FLURRY_3")) {
    out.bits |= UA::kPunchFlurry;
    out.punch_flurry_tier = std::max<uint8_t>(out.punch_flurry_tier, 3);
  } else if (eq("FLURRY_WEB_SLAM_1")) {
    out.bits |= UA::kFlurryWebSlam;
  } else if (eq("AERIAL_FURY_1")) {
    out.bits |= UA::kAerialFury;
    out.aerial_fury_tier = std::max<uint8_t>(out.aerial_fury_tier, 1);
  } else if (eq("AERIAL_FURY_2")) {
    out.bits |= UA::kAerialFury;
    out.aerial_fury_tier = std::max<uint8_t>(out.aerial_fury_tier, 2);
  } else if (eq("AERIAL_FURY_3")) {
    out.bits |= UA::kAerialFury;
    out.aerial_fury_tier = std::max<uint8_t>(out.aerial_fury_tier, 3);
  } else if (pfx("EAGLE_KICK_")) {
    out.bits |= UA::kEagleKick;
  } else if (pfx("RED_COUNTER_") || pfx("BLACK_COUNTER_") || eq("COUNTER_ATTACK")) {
    out.bits |= UA::kCounterAttack;
  } else if (pfx("WEBCAST_BOUNCE_")) {
    out.bits |= UA::kWebcastBounce;
  } else if (eq("WEBCAST_CRUSH") || eq("CRITICAL_SPIDEY_TWISTS") || pfx("VARIABLE_TWIST_")) {
    out.bits |= UA::kWebcastCrushTwist;
  } else if (eq("CRITICAL_SPIDEY_GRIND") || pfx("SPIDEY_GRIND_")) {
    out.bits |= UA::kWebcastGrind;
  } else if (eq("WEBCAST_THROW")) {
    out.bits |= UA::kWebcastThrow;
  } else if (pfx("UPPERCUT_UPGRADE_")) {
    out.bits |= UA::kUppercut;
  } else if (eq("TOTAL_SUIT_CONTROL")) {
    out.bits |= UA::kTotalSuitControl;
  } else if (pfx("RISING_WEB_")) {
    out.bits |= UA::kRedSpecialRisingWeb;
  } else if (pfx("MULTI_FURY_")) {
    out.bits |= UA::kRedSpecialMultiFury;
  } else if (pfx("WEB_BLIZZARD_")) {
    out.bits |= UA::kRedSpecialWebBlizzard;
  } else if (pfx("GROUND_POUND_")) {
    out.bits |= UA::kBlackSpecialGroundPound;
  } else if (pfx("BEATDOWN_")) {
    out.bits |= UA::kBlackSpecialBeatdown;
  } else if (pfx("ICHOR_GRASP_")) {
    out.bits |= UA::kBlackSpecialIchorGrasp;
  } else if (eq("WEB_PULL") || pfx("ICHOR_PULL_")) {
    out.bits |= UA::kWebPull;
  } else if (pfx("ICHOR_SLAM_")) {
    out.bits |= UA::kIchorSlam;
  } else if (pfx("CHOKE_EXPLOSION_")) {
    out.bits |= UA::kChokeExplosion;
  } else if (eq("CAR_THROW")) {
    out.bits |= UA::kCarThrow;
  } else if (eq("SYMBIOTE_CHARGE")) {
    out.bits |= UA::kSymbioteCharge;
  } else if (eq("TENTACLE_RAGE_1")) {
    out.bits |= UA::kTentacleRage;
    out.tentacle_rage_tier = std::max<uint8_t>(out.tentacle_rage_tier, 1);
  } else if (eq("TENTACLE_RAGE_2")) {
    out.bits |= UA::kTentacleRage;
    out.tentacle_rage_tier = std::max<uint8_t>(out.tentacle_rage_tier, 2);
  } else if (eq("TENTACLE_RAGE_3")) {
    out.bits |= UA::kTentacleRage;
    out.tentacle_rage_tier = std::max<uint8_t>(out.tentacle_rage_tier, 3);
  } else if (pfx("TENTACLE_WHIP_") || eq("TENTACLE_EXPLOSION")) {
    out.bits |= UA::kTentacleWhip;
  } else if (pfx("WALL_CRUSH_") || pfx("WEB_CRUSH_")) {
    out.bits |= UA::kWallCrush;
  } else if (pfx("WALL_SMASH_")) {
    out.bits |= UA::kWallSmash;
  } else if (pfx("WEB_SWEEP")) {
    out.bits |= UA::kWebSweep;
  }
}

}  // namespace wos::hooks
