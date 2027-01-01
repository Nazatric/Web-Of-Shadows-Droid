#include "touch/smart_context.h"

#include <algorithm>
#include <cmath>

#include "touch/layout.h"

namespace wos::touch {

StickCurve ParseStickCurve(std::string_view text) noexcept {
  if (text == "linear") {
    return StickCurve::kLinear;
  }
  if (text == "precise") {
    return StickCurve::kPrecise;
  }
  return StickCurve::kBalanced;
}

const char* StickCurveName(StickCurve curve) noexcept {
  switch (curve) {
    case StickCurve::kLinear:
      return "linear";
    case StickCurve::kPrecise:
      return "precise";
    case StickCurve::kBalanced:
    default:
      return "balanced";
  }
}

IconTheme ParseIconTheme(std::string_view text) noexcept {
  if (text == "classic") {
    return IconTheme::kClassic;
  }
  if (text == "symbiote") {
    return IconTheme::kSymbiote;
  }
  return IconTheme::kAutoSuit;
}

const char* IconThemeName(IconTheme theme) noexcept {
  switch (theme) {
    case IconTheme::kClassic:
      return "classic";
    case IconTheme::kSymbiote:
      return "symbiote";
    case IconTheme::kAutoSuit:
    default:
      return "auto_suit";
  }
}

const char* SmartContextName(SmartContext ctx) noexcept {
  switch (ctx) {
    case SmartContext::kHidden: return "Hidden";
    case SmartContext::kPortOptions: return "PortOptions";
    case SmartContext::kGameMenu: return "GameMenu";
    case SmartContext::kQteCutscene: return "QteCutscene";
    case SmartContext::kQteGameplay: return "QteGameplay";
    case SmartContext::kStoryChoice: return "StoryChoice";
    case SmartContext::kCivilianRescue: return "CivilianRescue";
    case SmartContext::kVehicleCar: return "VehicleCar";
    case SmartContext::kWebStrikeFlight: return "WebStrikeFlight";
    case SmartContext::kWallCombat: return "WallCombat";
    case SmartContext::kWallTraversal: return "WallTraversal";
    case SmartContext::kSwinging: return "Swinging";
    case SmartContext::kAirborne: return "Airborne";
    case SmartContext::kGroundCombat: return "GroundCombat";
    case SmartContext::kCalmRoam: return "CalmRoam";
  }
  return "Hidden";
}

float ApplyStickCurve(float mag, StickCurve curve) noexcept {
  const float m = std::clamp(mag, 0.0f, 1.0f);
  switch (curve) {
    case StickCurve::kLinear:
      return m;
    case StickCurve::kPrecise:
      return std::pow(m, 1.6f);
    case StickCurve::kBalanced:
    default:
      return 0.7f * m + 0.3f * m * m;
  }
}

int16_t ApplyGameDeadzonePrecomp(float v, bool compensate) noexcept {
  float mag = std::fabs(v);
  if (mag < 1e-4f) {
    return 0;
  }
  mag = std::min(mag, 1.0f);
  const float out = compensate
                        ? (kGameStickDeadzoneRaw + mag * (kGameStickMaxRaw - kGameStickDeadzoneRaw))
                        : (mag * kGameStickMaxRaw);
  return static_cast<int16_t>(std::clamp(std::copysign(std::round(out), v), -32767.0f, 32767.0f));
}

bool IsStickRotateAnim(int32_t anim_id) noexcept {
  return anim_id >= 5 && anim_id <= 22;
}

bool IsStickRotateCw(int32_t anim_id) noexcept {
  using namespace wos::hooks::guest_addrs;
  switch (anim_id) {
    case kQteAnimCircleFullCW:
    case kQteAnimCircleHalfTopCW:
    case kQteAnimCircleHalfBotCW:
    case kQteAnimCircleHalfLeftCW:
    case kQteAnimCircleHalfRightCW:
    case kQteAnimCircleQtrLrCW:
    case kQteAnimCircleQtrUrCW:
    case kQteAnimCircleQtrUlCW:
    case kQteAnimCircleQtrLlCW:
      return true;
    default:
      return false;
  }
}

uint16_t GameBtnIdToPadMask(int32_t btn_id) noexcept {
  using namespace wos::hooks::guest_addrs;
  switch (btn_id) {
    case kGameBtnA: return kA;
    case kGameBtnY: return kY;
    case kGameBtnX: return kX;
    case kGameBtnB: return kB;
    case kGameBtnLB: return kLeftShoulder;
    case kGameBtnRB: return kRightShoulder;
    case kGameBtnDPad:
    case kGameBtnDPadAlias:
      return kDPadDown;
    case kGameBtnLS: return kLeftThumb;
    case kGameBtnRS: return kRightThumb;
    default: return 0;
  }
}

std::string_view GameBtnIdToControlId(int32_t btn_id) noexcept {
  using namespace wos::hooks::guest_addrs;
  switch (btn_id) {
    case kGameBtnRT: return "swing";
    case kGameBtnLT: return "sense";
    case kGameBtnB: return "shot";
    case kGameBtnX: return "attack";
    case kGameBtnY: return "strike";
    case kGameBtnA: return "boost";
    case kGameBtnLB: return "climb";
    case kGameBtnRB: return "shield";
    default: return {};
  }
}

void SmartContextResolver::Reset() noexcept {
  current_ = SmartContext::kHidden;
  pending_ = SmartContext::kHidden;
  pending_since_ms_ = 0;
  initialized_ = false;
}

bool SmartContextResolver::IsImmediateEnter(SmartContext ctx) noexcept {
  switch (ctx) {
    case SmartContext::kHidden:
    case SmartContext::kPortOptions:
    case SmartContext::kGameMenu:
    case SmartContext::kQteCutscene:
    case SmartContext::kQteGameplay:
    case SmartContext::kStoryChoice:
    case SmartContext::kCivilianRescue:
      return true;
    default:
      return false;
  }
}

bool SmartContextResolver::NeedsExitDebounce(SmartContext from, SmartContext to) noexcept {
  if (from == SmartContext::kGroundCombat && to == SmartContext::kCalmRoam) return true;
  if (from == SmartContext::kAirborne && to == SmartContext::kCalmRoam) return true;
  if (from == SmartContext::kSwinging && to == SmartContext::kCalmRoam) return true;
  if (from == SmartContext::kWallTraversal && to == SmartContext::kCalmRoam) return true;
  if (from == SmartContext::kWallCombat && to == SmartContext::kWallTraversal) return true;
  if (from == SmartContext::kWallCombat && to == SmartContext::kCalmRoam) return true;
  return false;
}

SmartContext SmartContextResolver::RawClassify(const SmartContextInputs& in) const noexcept {
  using wos::hooks::GameUiMode;
  const auto& s = in.snapshot;

  // Priority 0: Hidden (physical controller, overlay hidden, boot/loading, passive cutscene)
  if (in.physical_controller_connected || in.overlay_hidden) {
    return SmartContext::kHidden;
  }
  // Priority 1: Native Port Options menu
  if (in.port_options_open) {
    return SmartContext::kPortOptions;
  }
  if (in.ui_mode == GameUiMode::kUnknown || in.ui_mode == GameUiMode::kLoading) {
    return SmartContext::kHidden;
  }
  // Verified RVB Choose-a-Path overlay takes precedence over generic dialog_visible kMenu/kCutscene
  // misclassification, except when the real Pause/Main/Upgrades menus are open.
  if (s.story_choice_active && !s.pause_widget_visible && !s.main_menu_visible &&
      !s.map_or_upgrade_visible) {
    return SmartContext::kStoryChoice;
  }
  // Priority 2: Game Menus (Main / Pause / Load / Upgrades / Map / Dialog / Start Screen)
  if (in.ui_mode == GameUiMode::kMenu || in.ui_mode == GameUiMode::kStartScreen) {
    return SmartContext::kGameMenu;
  }
  const bool has_qte = s.qte_active || s.toa_active || s.qte_prompt_count > 0;
  // Priority 3: Interactive Cutscene QTE (ALWAYS overrides passive cutscene!)
  if (has_qte && (s.qte_in_cutscene || s.toa_active || in.ui_mode == GameUiMode::kCutscene)) {
    return SmartContext::kQteCutscene;
  }
  // Passive Cutscene -> Hidden
  if (in.ui_mode == GameUiMode::kCutscene) {
    return SmartContext::kHidden;
  }
  // Priority 4: Active Gameplay QTE
  if (has_qte) {
    return SmartContext::kQteGameplay;
  }
  // Priority 5: Story Choice (Red vs Black)
  if (s.story_choice_active) {
    return SmartContext::kStoryChoice;
  }
  // Priority 6: Civilian Rescue
  if (s.grab_civ_active || s.save_civ_active) {
    return SmartContext::kCivilianRescue;
  }
  const bool symbiote = ResolveUseSymbioteIcons(in);
  // Priority 7: Vehicle Car Throw (Black Suit + CAR_THROW unlocked)
  if (symbiote && s.near_vehicle &&
      (!s.abilities.valid || s.abilities.Has(wos::hooks::UnlockedAbilities::kCarThrow))) {
    return SmartContext::kVehicleCar;
  }
  // Priority 8: Web-Strike Flight (spidey_mode == 26)
  if (s.spidey_mode == 26u) {
    return SmartContext::kWebStrikeFlight;
  }
  // Priority 9 & 10: Wall Combat / Wall Traversal (spidey_mode == 2 or 7)
  if (s.is_wall_crawling || s.spidey_mode == 2u || s.spidey_mode == 7u) {
    return (s.combo_count > 0 || s.is_locked_on) ? SmartContext::kWallCombat
                                                 : SmartContext::kWallTraversal;
  }
  // Priority 11: Swinging (spidey_mode == 3)
  if (s.is_swinging || s.spidey_mode == 3u) {
    return SmartContext::kSwinging;
  }
  // Priority 12: Airborne (spidey_mode == 5)
  if (s.is_airborne || s.spidey_mode == 5u) {
    return SmartContext::kAirborne;
  }
  // Priority 13: Ground Combat (spidey_mode 9/19 or combo > 0 or locked-on)
  if (s.spidey_mode == 9u || s.spidey_mode == 19u || s.combo_count > 0 || s.is_locked_on) {
    return SmartContext::kGroundCombat;
  }
  // Priority 14: Calm Roam
  return SmartContext::kCalmRoam;
}

SmartContext SmartContextResolver::Resolve(const SmartContextInputs& in) noexcept {
  const SmartContext next = RawClassify(in);
  if (!initialized_ || IsImmediateEnter(next) || !NeedsExitDebounce(current_, next)) {
    current_ = next;
    pending_ = next;
    pending_since_ms_ = in.now_ms;
    initialized_ = true;
    return current_;
  }
  if (next != pending_) {
    pending_ = next;
    pending_since_ms_ = in.now_ms;
    return current_;
  }
  if ((in.now_ms - pending_since_ms_) >= kExitDebounceMs) {
    current_ = next;
  }
  return current_;
}

bool SmartContextResolver::ResolveUseSymbioteIcons(const SmartContextInputs& in) const noexcept {
  switch (in.icon_theme) {
    case IconTheme::kClassic:
      return false;
    case IconTheme::kSymbiote:
      return true;
    case IconTheme::kAutoSuit:
    default:
      return in.suit_override_valid ? in.suit_override_black : in.snapshot.is_black_suit;
  }
}

bool SmartContextResolver::IsSpecialSlotUnlocked(
    int sector, bool symbiote, const wos::hooks::UnlockedAbilities& ab) const noexcept {
  if (!ab.valid) {
    return true;
  }
  using UA = wos::hooks::UnlockedAbilities;
  if (!symbiote) {
    if (sector == 0) return ab.Has(UA::kRedSpecialRisingWeb);
    if (sector == 1) return ab.Has(UA::kRedSpecialMultiFury);
    if (sector == 2) return ab.Has(UA::kRedSpecialWebBlizzard);
  } else {
    if (sector == 0) return ab.Has(UA::kBlackSpecialGroundPound);
    if (sector == 1) return ab.Has(UA::kBlackSpecialBeatdown);
    if (sector == 2) return ab.Has(UA::kBlackSpecialIchorGrasp);
  }
  return false;
}

bool SmartContextResolver::IsSpecialWheelAvailable(const SmartContextInputs& in) const noexcept {
  if (!in.special_wheel_enabled) {
    return false;
  }
  // Specials are suit-bound abilities: use actual active suit, independent of icon theme.
  const bool symbiote = in.suit_override_valid ? in.suit_override_black
                                               : in.snapshot.is_black_suit;
  const auto& ab = in.snapshot.abilities;
  if (!ab.valid) {
    return true;
  }
  return symbiote ? ab.HasAnyBlackSpecial() : ab.HasAnyRedSpecial();
}

bool SmartContextResolver::IsUppercutSlideEnabled(
    const wos::hooks::UnlockedAbilities& ab) const noexcept {
  if (!ab.valid) {
    return false;  // Do not enable locked Uppercut slide until UpgradeMgr confirms purchase.
  }
  return ab.Has(wos::hooks::UnlockedAbilities::kUppercut);
}

bool SmartContextResolver::ShouldSuppressAutoSprint(const SmartContextInputs& in,
                                                    SmartContext ctx) const noexcept {
  // Doc 04 §3 conflict guard: never emit auto-sprint LB hold during QTEs or ground combat
  // (the Specials radial always runs LB+X/Y/B while combat is active).
  if (in.snapshot.qte_active || in.snapshot.toa_active || in.snapshot.qte_prompt_count > 0) {
    return true;
  }
  if (ctx == SmartContext::kQteCutscene || ctx == SmartContext::kQteGameplay) {
    return true;
  }
  if (ctx == SmartContext::kGroundCombat) {
    return true;
  }
  return false;
}

SmartButtonMeta SmartContextResolver::DescribeButton(std::string_view control_id,
                                                     SmartContext ctx,
                                                     const SmartContextInputs& in) const noexcept {
  SmartButtonMeta meta{};
  if (!in.smart_morph) {
    return meta;
  }
  const auto& s = in.snapshot;
  const auto& ab = s.abilities;
  const bool symbiote = ResolveUseSymbioteIcons(in);
  using UA = wos::hooks::UnlockedAbilities;

  if (control_id == "attack") {
    if (ctx == SmartContext::kWebStrikeFlight) {
      if (!symbiote && ab.Has(UA::kWebcastCrushTwist)) {
        meta.pulse_ready = true;
        meta.badge = "CRUSH";
      } else if (symbiote && ab.Has(UA::kWebcastGrind)) {
        meta.pulse_ready = true;
        meta.badge = "GRIND";
      }
    } else if (ctx == SmartContext::kWallCombat) {
      if ((!symbiote && ab.Has(UA::kWallCrush)) || (symbiote && ab.Has(UA::kWallSmash))) {
        meta.show_hold_ring = true;
      }
    } else if (ctx == SmartContext::kAirborne) {
      if (!symbiote && ab.Has(UA::kAerialFury)) {
        meta.show_hold_ring = true;
        meta.hold_tiers = ab.aerial_fury_tier;
      } else if (symbiote && ab.Has(UA::kTentacleRage)) {
        meta.show_hold_ring = true;
        meta.hold_tiers = ab.tentacle_rage_tier;
      }
    } else if (ctx == SmartContext::kGroundCombat) {
      if (s.counter_prompt_active) {
        meta.pulse_ready = true;
        meta.badge = "COUNTER";
      } else if (s.stealth_kill_active) {
        meta.pulse_ready = true;
        meta.badge = "STEALTH";
      } else if (!symbiote && ab.Has(UA::kSpideyTornado)) {
        meta.show_hold_ring = true;
      } else if (symbiote && ab.Has(UA::kSymbioteCharge)) {
        meta.show_hold_ring = true;
      }
      if (!symbiote && ab.Has(UA::kPunchFlurry) && s.combo_count >= 3) {
        meta.pulse_ready = true;
      }
      if (symbiote && ab.Has(UA::kIchorSlam) && s.is_locked_on) {
        meta.pulse_ready = true;
      }
      meta.uppercut_slide_ok = IsUppercutSlideEnabled(ab);
    }
  } else if (control_id == "shot") {
    if (ctx == SmartContext::kCivilianRescue) {
      meta.pulse_ready = true;
      meta.badge = "SAVE";
    } else if (ctx == SmartContext::kVehicleCar) {
      meta.pulse_ready = true;
      meta.badge = "GRAB CAR";
    } else if (ctx == SmartContext::kWebStrikeFlight && ab.Has(UA::kWebcastThrow)) {
      meta.pulse_ready = true;
      meta.badge = "THROW";
    } else if (ctx == SmartContext::kWallCombat && ab.Has(UA::kWebSweep)) {
      meta.show_hold_ring = true;
    } else if (!symbiote && ab.Has(UA::kWebBlast)) {
      meta.show_hold_ring = true;
      meta.hold_tiers = ab.web_blast_tier;
    } else if (symbiote && ab.Has(UA::kChokeExplosion)) {
      meta.show_hold_ring = true;
    }
  } else if (control_id == "strike") {
    if (ctx == SmartContext::kWebStrikeFlight && ab.Has(UA::kWebcastBounce)) {
      meta.pulse_ready = true;
      meta.badge = "BOUNCE";
    }
  } else if (control_id == "boost") {
    if (ctx == SmartContext::kWebStrikeFlight) {
      meta.badge = "BREAK";
    }
  } else if (control_id == "suit") {
    if (ab.Has(UA::kTotalSuitControl)) {
      meta.dual_suit_ring = true;
    }
  }
  return meta;
}

}  // namespace wos::touch
