// Pure C++ (stdlib-only) smart context, upgrade-gating, stick curve, and deadzone engine for
// Spider-Man: Web of Shadows Android touch controls.
// Implements Docs 01, 02, 03, 04, 05, 06 with zero SDK/ImGui dependencies so it is 100% unit-tested
// inside wos_touch_test.

#pragma once

#include <cstdint>
#include <string_view>

#include "hooks/game_state_model.h"

namespace wos::touch {

/** Exact 15-level context priority hierarchy (Doc 02 §1, lowest value = highest priority). */
enum class SmartContext : uint8_t {
  kHidden = 0,           // Boot / Loading / Black Curtain / Passive Cutscene / Physical Controller
  kPortOptions = 1,      // Native C++ Port Options menu open
  kGameMenu = 2,         // Main Menu / Pause Menu / Load / Upgrades / Map / Dialog
  kQteCutscene = 3,      // Interactive QTE during cutscene (ToA_* / GCE_* / CS QTE)
  kQteGameplay = 4,      // Active QTE during live gameplay (btn_sys+0x14 / ST[0..7] / tilde)
  kStoryChoice = 5,      // Red vs Black moral decision
  kCivilianRescue = 6,   // Grab/Save civilian prompt or carrying civilian
  kVehicleCar = 7,       // Black Suit + CAR_THROW unlocked near vehicle
  kWebStrikeFlight = 8,  // spidey_mode == 26 (Web-Strike lunge branches)
  kWallCombat = 9,       // On wall (mode 2/7) + enemy engaged
  kWallTraversal = 10,   // On wall (mode 2/7), calm
  kSwinging = 11,        // Webline swinging (mode 3)
  kAirborne = 12,        // Jump / free-fall (mode 5)
  kGroundCombat = 13,    // Combat (mode 9/19 or combo > 0 or locked-on)
  kCalmRoam = 14,        // Ground calm free-roam
};

enum class StickCurve : uint8_t {
  kLinear = 0,
  kBalanced = 1,  // Default: 0.7 * m + 0.3 * m^2
  kPrecise = 2,   // m^1.6
};

enum class IconTheme : uint8_t {
  kAutoSuit = 0,  // Classic (BLUE/) for Red suit, Symbiote (RED'S/) for Black suit
  kClassic = 1,
  kSymbiote = 2,
};

enum class ButtonVisualState : uint8_t {
  kIdle = 0,
  kDim = 1,
  kReadyGlow = 2,
  kQtePulse = 3,
  kQteRejected = 4,
  kChordLinked = 5,
  kPressed = 6,
  kHoldCharge = 7,
};

/** Exact verified Xbox 360 stick deadzone from XenonPad::NormalizeStickAxis (0x8290AA58). */
inline constexpr float kGameStickDeadzoneRaw = 7000.0f;
inline constexpr float kGameStickMaxRaw = 32767.0f;

StickCurve ParseStickCurve(std::string_view text) noexcept;
const char* StickCurveName(StickCurve curve) noexcept;

IconTheme ParseIconTheme(std::string_view text) noexcept;
const char* IconThemeName(IconTheme theme) noexcept;

const char* SmartContextName(SmartContext ctx) noexcept;

/** Applies the selected left-stick response curve to normalized magnitude m in [0, 1]. */
float ApplyStickCurve(float mag, StickCurve curve) noexcept;

/**
 * Pre-compensates Xbox 360's +-7000 (21.4%) stick deadzone ONLY for touch-synthesized axes so
 * XenonPad::NormalizeStickAxis (0x8290AA58) receives exact linear output with zero dead spot.
 */
int16_t ApplyGameDeadzonePrecomp(float v, bool compensate) noexcept;

/** True when a button QTE anim_id encodes a CW/CCW stick rotation (anim 5..22). */
bool IsStickRotateAnim(int32_t anim_id) noexcept;

/** True when anim_id rotates clockwise (CW); false for counter-clockwise (CCW). */
bool IsStickRotateCw(int32_t anim_id) noexcept;

/** Converts a verified game btn_id (0..11) to its XInput bitmask (or 0 if analog/trigger). */
uint16_t GameBtnIdToPadMask(int32_t btn_id) noexcept;

/** Maps a verified game btn_id (0..11) to its canonical touch Control ID (empty if LS/RS/DPad). */
std::string_view GameBtnIdToControlId(int32_t btn_id) noexcept;

/** Per-button smart morph descriptor computed once per frame (zero heap allocations). */
struct SmartButtonMeta {
  bool show_hold_ring = false;
  uint8_t hold_tiers = 0;         // 0 = generic, 1..3 = tier notches (e.g. WEB_BLAST_1..3)
  bool pulse_ready = false;       // Flurry/Counter/Bounce/Slam/Branch cue
  bool uppercut_slide_ok = false; // X -> A atomic slide unlocked
  bool dual_suit_ring = false;    // TOTAL_SUIT_CONTROL mid-combo L3 glow
  std::string_view badge;         // Optional concise morph badge ("BOUNCE", "CRUSH", "GRIND", "THROW", "SAVE", "STEALTH")
};

struct SmartContextInputs {
  wos::hooks::GameUiMode ui_mode = wos::hooks::GameUiMode::kGameplay;
  wos::hooks::GuestSnapshot snapshot{};
  bool physical_controller_connected = false;
  bool overlay_hidden = false;
  bool port_options_open = false;
  bool smart_morph = true;
  bool special_wheel_enabled = true;
  IconTheme icon_theme = IconTheme::kAutoSuit;
  bool suit_override_valid = false;
  bool suit_override_black = false;
  int64_t now_ms = 0;
};

/** Stateful hysteresis tracker (200 ms debounced exit for combat/airborne/wall; 0 ms enter). */
class SmartContextResolver {
 public:
  static constexpr int64_t kExitDebounceMs = 200;

  void Reset() noexcept;
  SmartContext Resolve(const SmartContextInputs& in) noexcept;
  bool ResolveUseSymbioteIcons(const SmartContextInputs& in) const noexcept;
  bool IsSpecialWheelAvailable(const SmartContextInputs& in) const noexcept;
  bool IsSpecialSlotUnlocked(int sector /*0=X,1=Y,2=B*/, bool symbiote,
                             const wos::hooks::UnlockedAbilities& ab) const noexcept;
  bool IsUppercutSlideEnabled(const wos::hooks::UnlockedAbilities& ab) const noexcept;
  bool ShouldSuppressAutoSprint(const SmartContextInputs& in, SmartContext ctx) const noexcept;
  SmartButtonMeta DescribeButton(std::string_view control_id, SmartContext ctx,
                                 const SmartContextInputs& in) const noexcept;

 private:
  SmartContext RawClassify(const SmartContextInputs& in) const noexcept;
  static bool IsImmediateEnter(SmartContext ctx) noexcept;
  static bool NeedsExitDebounce(SmartContext from, SmartContext to) noexcept;

  SmartContext current_ = SmartContext::kHidden;
  SmartContext pending_ = SmartContext::kHidden;
  int64_t pending_since_ms_ = 0;
  bool initialized_ = false;
};

}  // namespace wos::touch
