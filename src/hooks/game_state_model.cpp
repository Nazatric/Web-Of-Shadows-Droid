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

  if (IsMoviePlaying(s)) {
    // System/error dialogs (for example controller prompt) can overlay a movie.
    return s.dialog_visible ? GameUiMode::kMenu : GameUiMode::kCutscene;
  }

  // Menus & dialogs take precedence over background cinematics (for example pausing a cutscene).
  if (s.dialog_visible || s.main_menu_visible || s.pause_widget_visible ||
      s.map_or_upgrade_visible) {
    return GameUiMode::kMenu;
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

  // Mirror the game's canonical IsCutscenePlaying() (0x82825B60): ONLY checks
  // cutscene_debug_off == 0 && *(0x82F4E3E8) + 0x0C != 0. Do NOT check cutscene_active_byte
  // (0x82F4E3F0) — main.66 log (20:32:13.041 / 20:33:05.468 / 20:33:09.001) proved 0x82F4E3F0
  // stays stuck at 1 after cutscenes end, permanently locking live street gameplay behind
  // Skip/Pause once the objective banner fades out.
  const bool cutscene_playing =
      (s.cutscene_debug_off == 0 && s.cutscene_mgr_ptr != 0 && s.cutscene_mgr_playing != 0);
  if (cutscene_playing) {
    // Interactive QTE / slow-mo prompt (e.g. QTE #3 "Quickly press [B] to save civilians" where
    // cs=1/1 fired on device at 11:48:29.444!) MUST override cutscene so the player is NEVER
    // softlocked behind Skip/Pause.
    if (s.qte_active || (s.qte_banner_active && s.world_ready_byte != 0 &&
                         s.game_load_state == 0 && s.world_busy_nodes == 0)) {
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

  // 2. Passive tutorial info banners & menu legends (must NOT dim gameplay).
  if (ContainsCI(sentence, "NAVIGATE") || ContainsCI(sentence, "STORAGE DEVICE") ||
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
      ContainsCI(sentence, "moves between targets")) {
    return TildePromptKind::kNone;
  }

  // 3. Interactive QTE / slow-mo / boss / vehicle / grapple / finisher / choice prompts
  //    (Prelude through Endgame, including _013.log "Press ~circle to grab and throw a vehicle").
  const bool is_interactive =
      ContainsCI(sentence, "Quickly ") || ContainsCI(sentence, "Rapidly ") ||
      ContainsCI(sentence, "Mash ") || ContainsCI(sentence, "Tap ~swing") ||
      ContainsCI(sentence, "Tap ~r2") || ContainsCI(sentence, "once to ") ||
      ContainsCI(sentence, "grab and throw") || ContainsCI(sentence, "to grab") ||
      ContainsCI(sentence, "to throw") || ContainsCI(sentence, "to save civilians") ||
      ContainsCI(sentence, "to shoot Webs") || ContainsCI(sentence, "to Web-Zip") ||
      ContainsCI(sentence, "to escape") || ContainsCI(sentence, "break free") ||
      ContainsCI(sentence, "to finish") || ContainsCI(sentence, "finisher") ||
      ContainsCI(sentence, "to counter") || ContainsCI(sentence, "to dodge") ||
      ContainsCI(sentence, "to deflect") || ContainsCI(sentence, "to rip") ||
      ContainsCI(sentence, "to wrench") || ContainsCI(sentence, "to pry") ||
      ContainsCI(sentence, "to rescue") || ContainsCI(sentence, "to disarm") ||
      ContainsCI(sentence, "to shake off") || ContainsCI(sentence, "to struggle") ||
      ContainsCI(sentence, "to pull") || ContainsCI(sentence, "to toss") ||
      ContainsCI(sentence, "to launch") || ContainsCI(sentence, "Test of ") ||
      ContainsCI(sentence, "now!") || ContainsCI(sentence, "in time");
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

}  // namespace wos::hooks
