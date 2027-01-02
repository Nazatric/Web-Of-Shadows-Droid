#include "touch/state.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "touch/controls.h"
#include "touch/layout.h"
#include "touch/log.h"

namespace wos::touch {

namespace {

// Index into the two-element stick table, not the ControlKind value.
constexpr int kLeftStick = 0;
constexpr int kRightStick = 1;

constexpr int64_t kTapConfirmMinPulseMs = 130;
constexpr int64_t kStartPulseMs = 150;
// A second press of the same pill must show the title at least one released poll, otherwise the
// title keeps seeing one long hold and ignores the repeat. The gap is both a wall-clock floor and
// one guaranteed read, so it survives the slowest UI polling seen on device (~7 Hz).
constexpr int64_t kRetapGapMs = 50;
constexpr int64_t kMenuStepHoldMs = 70;
constexpr int64_t kMenuStepGapMs = 45;
constexpr int64_t kMenuConfirmHoldMs = 160;
constexpr int64_t kSwingHoldThresholdMs = 180;
constexpr int64_t kSenseHoldThresholdMs = 250;
constexpr int64_t kIdleDimDelayMs = 4500;
constexpr int64_t kCamTapRecenterMs = 180;
constexpr size_t kMaxUndoDepth = 20;
constexpr size_t kMaxQueuedPulses = 24;

int StickIndex(const Control& c) {
  return c.kind == ControlKind::kLeftStick ? kLeftStick : kRightStick;
}

float Length(float x, float y) { return std::sqrt(x * x + y * y); }

// Clamps value into [lo, hi], or to the zone's centre when the zone is narrower than the pad.
float ClampedToZone(float value, float lo, float hi, float center) {
  if (lo > hi) {
    return center;
  }
  return std::clamp(value, lo, hi);
}

bool PillContains(const UiPill& p, float nx, float ny) {
  const float pad_x = p.is_dpad ? std::max(0.032f, p.nw * 0.72f) : std::max(0.028f, p.nw * 0.62f);
  const float pad_y = p.is_dpad ? std::max(0.048f, p.nh * 0.74f) : std::max(0.040f, p.nh * 0.74f);
  return std::fabs(nx - p.nx) <= pad_x && std::fabs(ny - p.ny) <= pad_y;
}

// Pointer resolution, throttled so a fast player cannot flood the log: it answers "where did that
// tap go?" for the next device run, which is what tells a missed hit-test from a dropped press.
void LogPointer(const char* direction, wos::hooks::GameUiMode mode, std::string_view target,
                int64_t now_ms) {
  static std::atomic<int64_t> last_down_ms{0};
  static std::atomic<int64_t> last_up_ms{0};
  const bool is_down = (direction && direction[0] == 'd');
  std::atomic<int64_t>& last_ms = is_down ? last_down_ms : last_up_ms;
  const int64_t previous = last_ms.load(std::memory_order_relaxed);
  if (now_ms - previous < 120) {
    return;
  }
  last_ms.store(now_ms, std::memory_order_relaxed);
  std::string message = "touch: pointer ";
  message += direction;
  message += " in ";
  message += wos::hooks::GameUiModeName(mode);
  message += " -> ";
  message += target.empty() ? std::string("nothing") : std::string(target);
  ReportDiag(message);
}

}  // namespace

int64_t ControlState::NowMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void ControlState::ClearActiveTouchesLocked() {
  active_.clear();
  ui_active_.clear();
  presses_.clear();
  press_reads_.clear();
  gameplay_latches_.clear();
  ui_latches_.clear();
  stick_by_control_.clear();
  sticks_ = {};
  last_cam_tap_ms_ = 0;
  cam_active_ = false;
  cam_pointer_id_ = UINT32_MAX;
  cam_vel_x_ = 0.0f;
  cam_vel_y_ = 0.0f;
  cam_pending_dx_ = 0.0f;
  cam_pending_dy_ = 0.0f;
  cam_smooth_rx_ = 0.0f;
  cam_smooth_ry_ = 0.0f;
  cam_last_read_ms_ = 0;
  cam_cycle_accum_x_ = 0.0f;
  special_hold_mode_ = false;
  special_hover_sector_ = -1;
  special_pointer_id_ = UINT32_MAX;
  minimap_pending_ = false;
  minimap_pointer_id_ = UINT32_MAX;
  minimap_max_travel_px_ = 0.0f;
  qte_alt_active_idx_ = 0;
}

void ControlState::PruneUiLatchesLocked(int64_t now_ms) const {
  std::erase_if(ui_latches_, [now_ms](const LatchedPill& l) {
    return !l.pointer_held && l.remaining_press_reads <= 0 && now_ms >= l.release_at_ms;
  });
}

void ControlState::TriggerPillLatchLocked(std::string id, uint16_t button, uint8_t lt, uint8_t rt,
                                          int64_t min_hold_ms, int64_t now_ms, int min_reads) {
  PruneUiLatchesLocked(now_ms);
  last_press_ms_[id] = now_ms;
  if (button == 0 && lt == 0 && rt == 0) {
    return;
  }
  int64_t gap_until = 0;
  int gap_reads = 0;
  for (auto it = ui_latches_.begin(); it != ui_latches_.end();) {
    if (!it->pointer_held && it->button == button && it->left_trigger == lt &&
        it->right_trigger == rt) {
      if (it->reads_emitted > 0) {
        gap_until = now_ms + kRetapGapMs;
        gap_reads = 1;
      }
      it = ui_latches_.erase(it);
    } else {
      ++it;
    }
  }
  const int64_t clamped_hold_ms = std::max<int64_t>(1, min_hold_ms);
  const int64_t start_ms = gap_until > now_ms ? gap_until : now_ms;
  ui_latches_.push_back(LatchedPill{
      .id = std::move(id),
      .button = button,
      .left_trigger = lt,
      .right_trigger = rt,
      .gap_until_ms = gap_until,
      .release_at_ms = start_ms + clamped_hold_ms,
      .min_hold_ms = clamped_hold_ms,
      .remaining_gap_reads = gap_reads,
      .remaining_press_reads = std::max(1, min_reads),
      .reads_emitted = 0,
      .pointer_held = true,
  });
}

float ControlState::ComputeFlashLocked(std::string_view id, bool pressed, int64_t now_ms) const {
  if (pressed) {
    return 1.0f;
  }
  const auto it = last_press_ms_.find(std::string(id));
  if (it == last_press_ms_.end()) {
    return 0.0f;
  }
  const int64_t elapsed = now_ms - it->second;
  if (elapsed < 0 || elapsed >= kPressFlashMs) {
    return 0.0f;
  }
  return 1.0f - static_cast<float>(elapsed) / static_cast<float>(kPressFlashMs);
}

void ControlState::PumpPulsesLocked(int64_t now_ms) const {
  while (!pulses_.empty() && now_ms >= pulse_end_ms_ &&
         (pulse_reads_ >= pulses_.front().min_reads ||
          (pulse_reads_ >= 1 && now_ms >= pulse_end_ms_ + 200))) {
    pulses_.pop_front();
    pulse_reads_ = 0;
    if (!pulses_.empty()) {
      pulse_end_ms_ += pulses_.front().duration_ms;
    } else {
      pulse_end_ms_ = 0;
    }
  }
}

void ControlState::QueuePulseLocked(uint16_t button, int64_t duration_ms, int64_t now_ms,
                                    int min_reads, uint8_t lt, uint8_t rt) {
  PumpPulsesLocked(now_ms);
  if (pulses_.size() >= kMaxQueuedPulses) {
    return;
  }
  const bool was_empty = pulses_.empty();
  pulses_.push_back(
      TimedPulse{button, lt, rt, std::max<int64_t>(1, duration_ms), std::max(0, min_reads)});
  if (was_empty) {
    pulse_end_ms_ = now_ms + pulses_.front().duration_ms;
    pulse_reads_ = 0;
  }
}

void ControlState::QueueStoryChoiceLocked(int dpad_horizontal_steps, bool confirm,
                                          int64_t now_ms) {
  if (dpad_horizontal_steps != 0 || confirm) {
    pulses_.clear();
    pulse_end_ms_ = 0;
    pulse_reads_ = 0;
  }
  const int steps = std::clamp(std::abs(dpad_horizontal_steps), 0, 1);
  const uint16_t dir = dpad_horizontal_steps >= 0 ? kDPadRight : kDPadLeft;
  for (int i = 0; i < steps; ++i) {
    QueuePulseLocked(dir, 90, now_ms, 1);
    QueuePulseLocked(0, 55, now_ms, 1);
  }
  if (confirm) {
    QueuePulseLocked(kA, 130, now_ms, 2);
  }
}

void ControlState::SetLayout(const Layout& layout) {
  std::lock_guard lock(mutex_);
  layout_ = layout;
  // Positions changed under the fingers: start over rather than keep stale pointers.
  ClearActiveTouchesLocked();
}

Layout ControlState::GetLayout() const {
  std::lock_guard lock(mutex_);
  return layout_;
}

void ControlState::SetEnabled(bool enabled) {
  std::lock_guard lock(mutex_);
  enabled_ = enabled;
  if (!enabled_ && !ui_touch_allowed_) {
    ClearActiveTouchesLocked();
    pulses_.clear();
    pulse_end_ms_ = 0;
    pulse_reads_ = 0;
  }
}

void ControlState::SetUiTouchAllowed(bool allowed) {
  std::lock_guard lock(mutex_);
  ui_touch_allowed_ = allowed;
  if (!enabled_ && !ui_touch_allowed_) {
    ClearActiveTouchesLocked();
    pulses_.clear();
    pulse_end_ms_ = 0;
    pulse_reads_ = 0;
  }
}

bool ControlState::UiTouchAllowed() const {
  std::lock_guard lock(mutex_);
  return ui_touch_allowed_;
}

void ControlState::SetEditingLayout(bool editing) {
  std::lock_guard lock(mutex_);
  if (editing_layout_ != editing) {
    editing_layout_ = editing;
    ClearActiveTouchesLocked();
    pulses_.clear();
    pulse_end_ms_ = 0;
    pulse_reads_ = 0;
  }
}

void ControlState::SetOverlayHidden(bool hidden) {
  std::lock_guard lock(mutex_);
  if (overlay_hidden_ == hidden) {
    return;
  }
  overlay_hidden_ = hidden;
  if (hidden) {
    ClearActiveTouchesLocked();
    pulses_.clear();
    pulse_end_ms_ = 0;
    pulse_reads_ = 0;
    ui_latches_.clear();
  }
}

void ControlState::SetAutoHideInMenus(bool auto_hide) {
  std::lock_guard lock(mutex_);
  auto_hide_in_menus_ = auto_hide;
}

void ControlState::SetUiPillsVisible(bool visible) {
  std::lock_guard lock(mutex_);
  if (ui_pills_visible_ == visible) {
    return;
  }
  ui_pills_visible_ = visible;
  // A row that disappeared under a finger must not fire: drop the latches and pulses the hidden
  // pills had queued, so a tap on black screen leaves the title alone.
  if (!visible) {
    pulses_.clear();
    pulse_end_ms_ = 0;
    pulse_reads_ = 0;
    // Latches are released rather than popped mid-hold: clearing the pointers they hold is enough
    // for the next read to drop them.
    ui_latches_.clear();
    ui_active_.clear();
    presses_.clear();
    press_reads_.clear();
  }
}

void ControlState::SetOptionsNavActive(bool active, bool consume_guest_nav) {
  std::lock_guard lock(mutex_);
  options_nav_active_ = active;
  options_consume_guest_nav_ = active && consume_guest_nav;
}

void ControlState::SetUiBlockerRect(float nx0, float ny0, float nx1, float ny1) {
  std::lock_guard lock(mutex_);
  if (nx1 <= nx0 || ny1 <= ny0) {
    ui_blocker_ = Zone{};
    return;
  }
  ui_blocker_ = Zone{std::clamp(nx0, 0.0f, 1.0f), std::clamp(ny0, 0.0f, 1.0f),
                     std::clamp(nx1, 0.0f, 1.0f), std::clamp(ny1, 0.0f, 1.0f)};
}

void ControlState::SetStickDeadzone(float deadzone) {
  std::lock_guard lock(mutex_);
  stick_deadzone_ = std::clamp(deadzone, 0.02f, 0.40f);
}

float ControlState::GetStickDeadzone() const {
  std::lock_guard lock(mutex_);
  return stick_deadzone_;
}

void ControlState::SetCameraSensitivity(float sensitivity) {
  std::lock_guard lock(mutex_);
  camera_sensitivity_ = std::clamp(sensitivity, 0.50f, 4.00f);
}

float ControlState::GetCameraSensitivity() const {
  std::lock_guard lock(mutex_);
  return camera_sensitivity_;
}

void ControlState::SetAutoSprint(bool enabled) {
  std::lock_guard lock(mutex_);
  auto_sprint_ = enabled;
}

bool ControlState::GetAutoSprint() const {
  std::lock_guard lock(mutex_);
  return auto_sprint_;
}

void ControlState::SetStickMode(StickMode mode) {
  std::lock_guard lock(mutex_);
  stick_mode_ = mode;
}

StickMode ControlState::GetStickMode() const {
  std::lock_guard lock(mutex_);
  return stick_mode_;
}

void ControlState::SetInvertCameraY(bool invert) {
  std::lock_guard lock(mutex_);
  invert_camera_y_ = invert;
}

bool ControlState::GetInvertCameraY() const {
  std::lock_guard lock(mutex_);
  return invert_camera_y_;
}

void ControlState::SetIdleDimming(bool enabled) {
  std::lock_guard lock(mutex_);
  idle_dimming_ = enabled;
}

void ControlState::SetAutoHideSeconds(int32_t seconds) {
  std::lock_guard lock(mutex_);
  auto_hide_seconds_ = std::clamp(seconds, 0, 60);
}

int32_t ControlState::GetAutoHideSeconds() const {
  std::lock_guard lock(mutex_);
  return auto_hide_seconds_;
}

void ControlState::SetSwingBoostAssist(bool enabled) {
  std::lock_guard lock(mutex_);
  swing_boost_assist_ = enabled;
}

void ControlState::SetHapticsEnabled(bool enabled) {
  std::lock_guard lock(mutex_);
  haptics_enabled_ = enabled;
}

void ControlState::SetHapticCallback(std::function<void(int)> cb) {
  std::lock_guard lock(mutex_);
  haptic_cb_ = std::move(cb);
}

void ControlState::SetSmartMorph(bool enabled) {
  std::lock_guard lock(mutex_);
  smart_morph_ = enabled;
}

void ControlState::SetDeadzoneCompensate(bool enabled) {
  std::lock_guard lock(mutex_);
  deadzone_compensate_ = enabled;
}

void ControlState::SetStickCurve(StickCurve curve) {
  std::lock_guard lock(mutex_);
  stick_curve_ = curve;
}

void ControlState::SetSwingCameraSensitivity(float sensitivity) {
  std::lock_guard lock(mutex_);
  swing_camera_sensitivity_ = std::clamp(sensitivity, 0.50f, 2.00f);
}

void ControlState::SetDoubleTapRecenter(bool enabled) {
  std::lock_guard lock(mutex_);
  double_tap_recenter_ = enabled;
}

void ControlState::SetQteAssistHighlight(bool enabled) {
  std::lock_guard lock(mutex_);
  qte_assist_highlight_ = enabled;
}

void ControlState::SetQteChordButton(bool enabled) {
  std::lock_guard lock(mutex_);
  qte_chord_button_ = enabled;
}

void ControlState::SetQteStickAssist(bool enabled) {
  std::lock_guard lock(mutex_);
  qte_stick_assist_ = enabled;
}

void ControlState::SetSpecialWheelEnabled(bool enabled) {
  std::lock_guard lock(mutex_);
  special_wheel_enabled_ = enabled;
  if (!enabled) {
    special_open_ = false;
    special_hold_mode_ = false;
    special_hover_sector_ = -1;
  }
}

void ControlState::SetIconTheme(IconTheme theme) {
  std::lock_guard lock(mutex_);
  icon_theme_ = theme;
}

void ControlState::SetPortOptionsOpen(bool open) {
  std::lock_guard lock(mutex_);
  port_options_open_ = open;
}

void ControlState::SetDisplayDpi(float dpi) {
  std::lock_guard lock(mutex_);
  display_dpi_ = dpi > 0.0f ? dpi : 0.0f;
}

SmartContextInputs ControlState::BuildSmartInputsLocked(int64_t now_ms) const {
  SmartContextInputs in;
  in.ui_mode = ui_mode_;
  in.snapshot = guest_snapshot_;
  in.physical_controller_connected = physical_controller_connected_;
  in.overlay_hidden = overlay_hidden_;
  in.port_options_open = port_options_open_;
  in.smart_morph = smart_morph_;
  in.special_wheel_enabled = special_wheel_enabled_;
  in.icon_theme = icon_theme_;
  in.suit_override_valid = suit_override_.has_value();
  in.suit_override_black = suit_override_.value_or(false);
  in.now_ms = now_ms;
  return in;
}

SmartContext ControlState::ActiveSmartContext() const {
  std::lock_guard lock(mutex_);
  return last_smart_ctx_;
}

bool ControlState::ComputeDualQteGeometryLocked(float& p0x, float& p0y, float& p1x, float& p1y,
                                                float& bx, float& by, float& br) const {
  if (!guest_snapshot_.qte_is_dual_chord || guest_snapshot_.qte_prompt_count < 2) {
    return false;
  }
  const int32_t b0 = guest_snapshot_.qte_prompts[0].btn_id;
  const int32_t b1 = guest_snapshot_.qte_prompts[1].btn_id;
  const bool in_cs = guest_snapshot_.qte_in_cutscene ||
                     (preview_context_.has_value() && *preview_context_ == GameplayContext::kQte);
  if (in_cs) {
    // Doc 06 §4: Cutscene dual-button safe lower-third pair + center bridge node.
    p0x = layout_.left_handed ? 0.70f : 0.30f;
    p0y = 0.72f;
    p1x = layout_.left_handed ? 0.30f : 0.70f;
    p1y = 0.72f;
    bx = 0.50f;
    by = 0.76f;
    br = 0.068f;
    return true;
  }
  auto find_pos = [&](int32_t bid, float fb_x, float fb_y, float& ox, float& oy) {
    const std::string_view id = GameBtnIdToControlId(bid);
    if (!id.empty()) {
      if (const Control* c = layout_.Find(id)) {
        ox = c->x;
        oy = c->y;
        return;
      }
    }
    ox = fb_x;
    oy = fb_y;
  };
  find_pos(b0, 0.635f, 0.570f, p0x, p0y);
  find_pos(b1, 0.808f, 0.568f, p1x, p1y);
  bx = 0.5f * (p0x + p1x);
  by = 0.5f * (p0y + p1y);
  br = 0.065f;
  return true;
}

void ControlState::QueueQteTapOrMashLocked(uint16_t buttons, uint8_t lt, uint8_t rt, bool is_mash,
                                           bool is_dual_chord, int64_t now_ms) {
  if (is_mash) {
    // Clean DOWN -> 45 ms -> UP -> 45 ms edge so rapid taps never fuse into a continuous hold.
    QueuePulseLocked(buttons, 45, now_ms, 1, lt, rt);
    QueuePulseLocked(0, 45, now_ms, 1, 0, 0);
  } else if (is_dual_chord) {
    // Doc 01 §1 & Doc 03 §3: BOTH bits inside the SAME XINPUT_STATE packet for >= 100 ms (>= 3 reads)
    // guaranteeing ST[3]::CheckResult (0x82839D48) returns 3 (both simultaneous)!
    QueuePulseLocked(buttons, 100, now_ms, 3, lt, rt);
  } else {
    QueuePulseLocked(buttons, 120, now_ms, 1, lt, rt);
  }
}

void ControlState::SetPreviewContext(std::optional<GameplayContext> ctx) {
  std::lock_guard lock(mutex_);
  preview_context_ = ctx;
}

std::optional<GameplayContext> ControlState::GetPreviewContext() const {
  std::lock_guard lock(mutex_);
  return preview_context_;
}

void ControlState::SetSpecialWheelOpen(bool open) {
  std::lock_guard lock(mutex_);
  if (physical_controller_connected_) {
    open = false;
  }
  special_open_ = open;
  if (!open) {
    special_hover_sector_ = -1;
    special_hold_mode_ = false;
    special_pointer_id_ = UINT32_MAX;
  }
}

void ControlState::SetAlliesOpen(bool open) {
  std::lock_guard lock(mutex_);
  if (physical_controller_connected_) {
    open = false;
  }
  allies_open_ = open;
}

void ControlState::SetContextSuitOverride(std::optional<bool> black_suit) {
  std::lock_guard lock(mutex_);
  suit_override_ = black_suit;
}

void ControlState::SetSnapGrid(bool snap) {
  std::lock_guard lock(mutex_);
  snap_grid_ = snap;
}

bool ControlState::GetSnapGrid() const {
  std::lock_guard lock(mutex_);
  return snap_grid_;
}

void ControlState::EmitHapticLocked(int ms) const {
  if (haptics_enabled_ && haptic_cb_ && ms > 0) {
    haptic_cb_(ms);
  }
}

namespace {

std::string_view QteControlIdForButtonId(int32_t bid) noexcept {
  switch (bid) {
    case wos::hooks::guest_addrs::kGameBtnRT: return "swing";
    case wos::hooks::guest_addrs::kGameBtnLT: return "sense";
    case wos::hooks::guest_addrs::kGameBtnB:  return "shot";
    case wos::hooks::guest_addrs::kGameBtnX:  return "attack";
    case wos::hooks::guest_addrs::kGameBtnY:  return "strike";
    case wos::hooks::guest_addrs::kGameBtnA:  return "boost";
    case wos::hooks::guest_addrs::kGameBtnLB: return "climb";
    case wos::hooks::guest_addrs::kGameBtnRB: return "shield";
    default: return {};
  }
}

std::string_view QteDefaultLabelForButtonId(int32_t bid) noexcept {
  switch (bid) {
    case wos::hooks::guest_addrs::kGameBtnRT: return "WEB-ZIP";
    case wos::hooks::guest_addrs::kGameBtnLT: return "LOCK";
    case wos::hooks::guest_addrs::kGameBtnA:  return "JUMP";
    case wos::hooks::guest_addrs::kGameBtnB:  return "WEB SHOT";
    case wos::hooks::guest_addrs::kGameBtnY:  return "STRIKE";
    case wos::hooks::guest_addrs::kGameBtnX:  return "MASH";
    case wos::hooks::guest_addrs::kGameBtnLB: return "SPRINT";
    case wos::hooks::guest_addrs::kGameBtnRB: return "CLIMB";
    default: return "TAP";
  }
}

}  // namespace

GameplayContext ControlState::ActiveGameplayContextLocked() const {
  if (preview_context_.has_value()) {
    return *preview_context_;
  }
  if (guest_snapshot_.qte_active) {
    return GameplayContext::kQte;
  }
  if (guest_snapshot_.story_choice_active) {
    return GameplayContext::kStory;
  }
  if (allies_open_) {
    return GameplayContext::kAllies;
  }
  if (guest_snapshot_.is_wall_crawling) {
    return (guest_snapshot_.combo_count > 0 || guest_snapshot_.is_locked_on)
               ? GameplayContext::kWallCombat
               : GameplayContext::kWall;
  }
  if (guest_snapshot_.is_swinging) {
    return GameplayContext::kAirborne;
  }
  if (guest_snapshot_.combo_count > 0 || guest_snapshot_.is_locked_on) {
    return GameplayContext::kCombat;
  }
  return GameplayContext::kDefault;
}

GameplayContext ControlState::ActiveGameplayContext() const {
  std::lock_guard lock(mutex_);
  return ActiveGameplayContextLocked();
}

bool ControlState::IsControlVisibleInContextLocked(const Control& c, GameplayContext ctx) const {
  if (!c.visible) {
    return false;
  }
  GameplayContext eff_ctx = ctx;
  if (ctx == GameplayContext::kQte) {
    const bool isolated = preview_context_.has_value() || guest_snapshot_.qte_in_cutscene;
    if (c.id == "lstick") {
      for (uint8_t i = 0; i < guest_snapshot_.qte_prompt_count && i < 4; ++i) {
        if (guest_snapshot_.qte_prompts[i].btn_id == wos::hooks::guest_addrs::kGameBtnLS) {
          return true;
        }
      }
    }
    if (isolated) {
      // Cutscene QTE (cs=1/1): hide gameplay controls so only the large pulsing thumb-ready
      // cutscene QTE button(s) appear.
      return false;
    }
    // Active gameplay QTE/prompt (!qte_in_cutscene): NEVER hide normal gameplay controls (stick,
    // combat, traversal, pause)! Players must always be able to move, fight, and pause even if a
    // prompt or mission hint fires. Fall through to normal gameplay visibility; BuildDrawList
    // highlights the target button(s) with a pulsing gold ring.
    eff_ctx = guest_snapshot_.is_wall_crawling
                  ? ((guest_snapshot_.combo_count > 0 || guest_snapshot_.is_locked_on)
                         ? GameplayContext::kWallCombat
                         : GameplayContext::kWall)
                  : (guest_snapshot_.is_swinging
                         ? GameplayContext::kAirborne
                         : ((guest_snapshot_.combo_count > 0 || guest_snapshot_.is_locked_on)
                                ? GameplayContext::kCombat
                                : GameplayContext::kDefault));
  }
  if (eff_ctx == GameplayContext::kStory) {
    // Only Pause remains reachable during Story Choice prompts (plus the two choice circles).
    return c.id == "pause";
  }
  const bool live = !preview_context_.has_value() && guest_snapshot_.gameplay_state_valid;
  if (live) {
    // Hide unavailable/story-locked controls dynamically in Prelude & restricted states.
    if (c.id == "map" && !guest_snapshot_.map_unlocked) {
      return false;
    }
    if (c.id == "allies" && !guest_snapshot_.can_summon && !guest_snapshot_.ally_active &&
        !allies_open_) {
      return false;
    }
    if (c.id == "special" && !special_wheel_enabled_ && !special_open_) {
      return false;
    }
    if (c.id == "special" && guest_snapshot_.abilities.valid && !special_open_) {
      const bool sym =
          suit_override_.has_value() ? *suit_override_ : guest_snapshot_.is_black_suit;
      const bool any_sp = sym ? guest_snapshot_.abilities.HasAnyBlackSpecial()
                              : guest_snapshot_.abilities.HasAnyRedSpecial();
      if (!any_sp) {
        return false;
      }
    }
    if (c.id == "suit" && guest_snapshot_.is_suit_locked) {
      // Suit Switch (L3) works anytime in Web of Shadows — ground, swinging, airborne, and wall!
      // Only hide when explicitly story-locked.
      return false;
    }
  }
  if (c.id == "climb") {
    // Climb Web (LB) during active webline swinging (spidey_mode 3), OR Wall Sprint (LB) during
    // active wall-crawling / wall-sprinting (spidey_mode 2 || 7). NEVER during free-fall (mode 5)!
    return eff_ctx == GameplayContext::kAirborne || eff_ctx == GameplayContext::kWall ||
           eff_ctx == GameplayContext::kWallCombat;
  }
  if (c.id == "shield") {
    return eff_ctx == GameplayContext::kCombat || eff_ctx == GameplayContext::kDefault;
  }
  if (c.id == "dodge") {
    // Dodge (RB+A) on ground/combat/wall AND Air-Dash (RT Web-Zip) during airborne free-fall!
    // Hidden while actively swinging (where A already morphs into Boost) to avoid duplicates.
    if (guest_snapshot_.is_swinging || guest_snapshot_.spidey_mode == 3u) {
      return false;
    }
    return eff_ctx == GameplayContext::kCombat || eff_ctx == GameplayContext::kWallCombat ||
           eff_ctx == GameplayContext::kDefault || guest_snapshot_.is_airborne ||
           guest_snapshot_.spidey_mode == 5u;
  }
  if (c.id == "special") {
    return eff_ctx == GameplayContext::kCombat || eff_ctx == GameplayContext::kWallCombat ||
           eff_ctx == GameplayContext::kDefault;
  }
  if (c.id == "talk") {
    return eff_ctx == GameplayContext::kInteraction;
  }
  return true;
}

bool ControlState::IsControlActiveInContext(std::string_view id, GameplayContext ctx) const {
  std::lock_guard lock(mutex_);
  const Control* c = layout_.Find(id);
  return c != nullptr && IsControlVisibleInContextLocked(*c, ctx);
}

bool ControlState::ActiveSuitIsBlackLocked() const {
  return suit_override_.has_value() ? *suit_override_ : guest_snapshot_.is_black_suit;
}

std::string_view ControlState::DynamicIconForControlLocked(const Control& c,
                                                           GameplayContext ctx) const {
  const bool black = ActiveSuitIsBlackLocked();
  if (c.id == "suit") {
    return black ? "icon_suit_black" : "icon_suit_red";
  }
  if (c.id == "shot") {
    if (black && guest_snapshot_.near_vehicle &&
        (!guest_snapshot_.abilities.valid ||
         guest_snapshot_.abilities.Has(wos::hooks::UnlockedAbilities::kCarThrow))) {
      return "icon_car_throw";
    }
    if (guest_snapshot_.grab_civ_active || guest_snapshot_.save_civ_active) {
      return "icon_interact";
    }
    return black ? "icon_grab" : "icon_shot";
  }
  if (c.id == "boost") {
    return (ctx == GameplayContext::kAirborne || guest_snapshot_.is_swinging) ? "icon_boost"
                                                                             : "icon_jump";
  }
  if (c.id == "climb") {
    // LB is Wall Run / Wall Sprint in wall traversal (mode 2 crawl and mode 7 sprint);
    // the two-hand wall-cling glyph (icon_wall) is not the LB action.
    if (guest_snapshot_.spidey_mode == 2u || guest_snapshot_.spidey_mode == 7u ||
        ctx == GameplayContext::kWall || ctx == GameplayContext::kWallCombat) {
      return "icon_sprint";
    }
    return "icon_climb";
  }
  if (c.id == "swing") {
    return (ctx == GameplayContext::kAirborne || guest_snapshot_.is_swinging) ? "icon_swing"
                                                                             : "icon_zip";
  }
  if (c.id == "dodge") {
    return (guest_snapshot_.is_airborne || guest_snapshot_.spidey_mode == 5u) ? "icon_boost"
                                                                             : "icon_dodge";
  }
  if (c.id == "sense") {
    return guest_snapshot_.is_locked_on ? "icon_lock" : "icon_sense";
  }
  return c.sprite;
}

int ControlState::SpecialSectorAtLocked(float x, float y) const {
  const Control* sp = layout_.Find("special");
  if (!sp || width_ <= 0.0f || height_ <= 0.0f) {
    return -1;
  }
  const float min_dim = std::min(width_, height_);
  const float cx = sp->x * width_;
  const float cy = sp->y * height_;
  const float r = min_dim * 0.155f;
  const float hit_r = min_dim * 0.068f;
  // Exact left/down-left arc fan away from shield/attack buttons (must match DrawSpecialWheel).
  const float ox[3] = {-1.02f * r, -0.76f * r, 0.02f * r};
  const float oy[3] = {-0.10f * r, 0.72f * r, 0.98f * r};
  int best = -1;
  float best_d = hit_r;
  for (int i = 0; i < 3; ++i) {
    const float d = Length(x - (cx + ox[i]), y - (cy + oy[i]));
    if (d <= best_d) {
      best_d = d;
      best = i;
    }
  }
  return best;
}

void ControlState::SetUiContext(wos::hooks::GameUiMode mode,
                                const wos::hooks::GuestSnapshot& snapshot, int64_t now_ms) {
  std::lock_guard lock(mutex_);
  const bool prev_qte = guest_snapshot_.qte_active;
  guest_snapshot_ = snapshot;
  const bool movie_playing = wos::hooks::IsMoviePlaying(snapshot);
  if (mode != wos::hooks::GameUiMode::kCutscene || movie_playing) {
    cutscene_skip_pressed_ms_ = 0;
    cutscene_force_gameplay_override_ = false;
  } else if (cutscene_force_gameplay_override_ ||
             (cutscene_skip_pressed_ms_ != 0 && (now_ms - cutscene_skip_pressed_ms_) >= 1000)) {
    if (!cutscene_force_gameplay_override_) {
      ReportDiag("touch: non-movie Skip stayed in cutscene >=1s -> forcing gameplay controls");
    }
    cutscene_force_gameplay_override_ = true;
    mode = wos::hooks::GameUiMode::kGameplay;
  }
  if (mode == wos::hooks::GameUiMode::kGameplay &&
      (last_gameplay_action_ms_ == 0 || snapshot.qte_active || snapshot.story_choice_active ||
       (prev_qte && !snapshot.qte_active))) {
    last_gameplay_action_ms_ = now_ms;
  }
  if (mode != ui_mode_) {
    ui_mode_ = mode;
    if (mode == wos::hooks::GameUiMode::kGameplay) {
      last_gameplay_action_ms_ = now_ms;
    }
    // Presses and pills are kept across the transition on purpose. Every menu tap that is accepted
    // changes the UI mode, and clearing here used to drop the very press the title had not sampled
    // yet, so players had to tap several times for one choice. Only a new window size or layout,
    // which moves the controls under the fingers, discards active touches.
    if (mode != wos::hooks::GameUiMode::kCutscene) {
      cutscene_controls_until_ms_ = 0;
    }
    // Discard stale D-pad navigation queues if we left menu/start mode.
    if (mode == wos::hooks::GameUiMode::kGameplay || mode == wos::hooks::GameUiMode::kCutscene) {
      PumpPulsesLocked(now_ms);
    }
  }
}

wos::hooks::GameUiMode ControlState::UiMode() const {
  std::lock_guard lock(mutex_);
  return ui_mode_;
}

void ControlState::NotifyTouchInput(int64_t now_ms) {
  std::lock_guard lock(mutex_);
  last_touch_ms_ = now_ms;
  if (physical_controller_connected_) {
    return;
  }
  modality_ = InputModality::kTouch;
}

void ControlState::NotifyControllerInput(int64_t now_ms) {
  std::lock_guard lock(mutex_);
  last_controller_ms_ = now_ms;
  if (physical_controller_connected_) {
    modality_ = InputModality::kController;
    return;
  }
  // A hand resting on the screen wins: only switch to controller glyphs when the screen has been
  // quiet for a moment, so stick drift on a paired pad cannot flip the prompts mid-touch.
  if (modality_ == InputModality::kController || now_ms - last_touch_ms_ < 800) {
    return;
  }
  modality_ = InputModality::kController;
  ReportDiag("touch: input switched to controller prompts");
}

InputModality ControlState::Modality() const {
  std::lock_guard lock(mutex_);
  return modality_;
}

void ControlState::SetPhysicalControllerConnected(bool connected,
                                                  std::string_view controller_name,
                                                  std::string_view controller_type,
                                                  ControllerPromptSet prompt_set,
                                                  int32_t sdl_gamepad_type,
                                                  uint16_t vendor_id,
                                                  uint16_t product_id) {
  std::string message;
  bool changed = false;
  {
    std::lock_guard lock(mutex_);
    if (physical_controller_connected_ == connected) {
      if (connected) {
        // Same active state (for example a second pad or a replacement of the first): keep the
        // single source of truth's metadata/type in sync without emitting a duplicate transition.
        physical_controller_name_ = std::string(controller_name);
        physical_controller_type_ = std::string(controller_type);
        physical_controller_prompt_set_ = prompt_set;
        physical_controller_sdl_type_ = sdl_gamepad_type;
      }
      return;
    }
    physical_controller_connected_ = connected;
    if (connected) {
      physical_controller_name_ = std::string(controller_name);
      physical_controller_type_ = std::string(controller_type);
      physical_controller_prompt_set_ = prompt_set;
      physical_controller_sdl_type_ = sdl_gamepad_type;
      modality_ = InputModality::kController;
      last_controller_ms_ = NowMs();
      ClearActiveTouchesLocked();
      pulses_.clear();
      pulse_end_ms_ = 0;
      pulse_reads_ = 0;
      ui_latches_.clear();
      special_open_ = false;
      special_hold_mode_ = false;
      allies_open_ = false;
      char vid_pid[48];
      std::snprintf(vid_pid, sizeof(vid_pid), " vid=0x%04x pid=0x%04x",
                    static_cast<unsigned>(vendor_id), static_cast<unsigned>(product_id));
      message = "[input] physical controller connected: name='";
      message += controller_name.empty() ? "gamepad" : std::string(controller_name);
      message += "' type=";
      message += controller_type.empty() ? "unknown" : std::string(controller_type);
      message += vid_pid;
      message += " -> controller mode ON (touch hidden, native HUD restored, prompts=";
      message += prompt_set == ControllerPromptSet::kPlayStation
                     ? "PlayStation"
                     : "Xbox 360";
      message += ")";
    } else {
      physical_controller_name_.clear();
      physical_controller_type_.clear();
      physical_controller_prompt_set_ = ControllerPromptSet::kXbox360;
      physical_controller_sdl_type_ = 0;
      modality_ = InputModality::kTouch;
      last_touch_ms_ = NowMs();
      ClearActiveTouchesLocked();
      pulses_.clear();
      pulse_end_ms_ = 0;
      pulse_reads_ = 0;
      ui_latches_.clear();
      special_open_ = false;
      special_hold_mode_ = false;
      allies_open_ = false;
      message = "[input] all physical controllers disconnected -> controller mode OFF (touch & mobile HUD restored)";
    }
    changed = true;
  }
  if (changed) {
    ReportDiag(message);
  }
}

bool ControlState::PhysicalControllerConnected() const {
  std::lock_guard lock(mutex_);
  return physical_controller_connected_;
}

ControllerPromptSet ControlState::PhysicalControllerPromptSet() const {
  std::lock_guard lock(mutex_);
  return physical_controller_prompt_set_;
}

int32_t ControlState::PhysicalControllerSdlType() const {
  std::lock_guard lock(mutex_);
  return physical_controller_sdl_type_;
}

bool ControlState::WantsTouchPrompts(bool in_menu_ui) const {
  (void)in_menu_ui;
  std::lock_guard lock(mutex_);
  // When playing touch-only, ALL button icons, QTE prompts, upgrade icons, and in-game
  // descriptions reflect touch controls consistently (also eliminates menu<->gameplay prompt
  // eviction thrashing observed right before Mali-G720 crashes in runs 033/034).
  return !physical_controller_connected_ && modality_ == InputModality::kTouch;
}

bool ControlState::UseSymbioteIcons() const {
  std::lock_guard lock(mutex_);
  return smart_resolver_.ResolveUseSymbioteIcons(BuildSmartInputsLocked(NowMs()));
}

void ControlState::PulseButton(uint16_t button, int64_t duration_ms, int64_t now_ms) {
  std::lock_guard lock(mutex_);
  if (physical_controller_connected_ || (!enabled_ && !ui_touch_allowed_) || button == 0) {
    return;
  }
  QueuePulseLocked(button, duration_ms, now_ms);
}

void ControlState::QueueMenuAction(const wos::hooks::MenuTapAction& action, int64_t now_ms) {
  std::lock_guard lock(mutex_);
  if (physical_controller_connected_ || (!enabled_ && !ui_touch_allowed_)) {
    return;
  }
  // Replace any in-flight navigation queue with the latest tap target so rapid taps feel snappy.
  pulses_.clear();
  pulse_end_ms_ = 0;
  pulse_reads_ = 0;
  const int steps = std::clamp(std::abs(action.dpad_steps), 0, 8);
  const uint16_t dir = action.dpad_steps >= 0 ? kDPadDown : kDPadUp;
  for (int i = 0; i < steps; ++i) {
    QueuePulseLocked(dir, kMenuStepHoldMs, now_ms, 1);
    QueuePulseLocked(0, kMenuStepGapMs, now_ms, 1);
  }
  if (action.send_confirm) {
    QueuePulseLocked(kA, kMenuConfirmHoldMs, now_ms, 2);
  }
}

bool ControlState::PillsActiveLocked() const {
  if ((!enabled_ && !ui_touch_allowed_) || overlay_hidden_ || !ui_pills_visible_ ||
      editing_layout_ || physical_controller_connected_ ||
      modality_ == InputModality::kController) {
    return false;
  }
  return ui_mode_ == wos::hooks::GameUiMode::kStartScreen ||
         ui_mode_ == wos::hooks::GameUiMode::kMenu ||
         ui_mode_ == wos::hooks::GameUiMode::kCutscene;
}

bool ControlState::GameplayItemsActiveLocked() const {
  if (physical_controller_connected_) {
    return false;
  }
  if (editing_layout_) {
    return true;
  }
  if (!enabled_ || overlay_hidden_ || modality_ == InputModality::kController) {
    return false;
  }
  if (ui_mode_ == wos::hooks::GameUiMode::kGameplay) {
    return true;
  }
  if (ui_mode_ == wos::hooks::GameUiMode::kMenu && !auto_hide_in_menus_) {
    return true;
  }
  return false;
}

std::vector<UiPill> ControlState::BuildUiPillsLocked(int64_t now_ms) const {
  std::vector<UiPill> pills;
  auto add = [&](const char* id, const char* label, const char* icon, uint16_t button, float nx,
                 float ny, float nw, float nh, bool is_dpad = false) {
    UiPill p;
    p.id = id;
    p.label = label;
    p.icon = icon;
    p.button = button;
    p.nx = nx;
    p.ny = ny;
    p.nw = nw;
    p.nh = nh;
    p.is_dpad = is_dpad;
    pills.push_back(std::move(p));
  };

  auto add_trigger = [&](const char* id, const char* label, const char* icon, uint8_t lt,
                         uint8_t rt, float nx, float ny, float nw, float nh) {
    UiPill p;
    p.id = id;
    p.label = label;
    p.icon = icon;
    p.left_trigger = lt;
    p.right_trigger = rt;
    p.nx = nx;
    p.ny = ny;
    p.nw = nw;
    p.nh = nh;
    pills.push_back(std::move(p));
  };

  if (guest_snapshot_.story_choice_active) {
    // The story-choice overlay draws its own visible Red / Black / Confirm controls and handles
    // its own hitboxes in PointerDown; suppress Skip/Pause/menu pills so nothing false is shown.
    return pills;
  }

  switch (ui_mode_) {
    case wos::hooks::GameUiMode::kStartScreen:
      add("ui_start_prompt", "TAP ANYWHERE TO START", "touch_tap",
          static_cast<uint16_t>(kStart | kA), 0.50f, 0.86f, 0.42f, 0.095f);
      break;
    case wos::hooks::GameUiMode::kMenu: {
      // Directional hub: shifted slightly up to clear bottom NAVIGATE / Auto-Upgrade legend bar.
      add("ui_menu_dp_up", "", "dpad_element_north", kDPadUp, 0.115f, 0.604f, 0.056f, 0.104f, true);
      add("ui_menu_dp_down", "", "dpad_element_south", kDPadDown, 0.115f, 0.796f, 0.056f, 0.104f,
          true);
      add("ui_menu_dp_left", "", "dpad_element_west", kDPadLeft, 0.060f, 0.700f, 0.056f, 0.104f,
          true);
      add("ui_menu_dp_right", "", "dpad_element_east", kDPadRight, 0.170f, 0.700f, 0.056f, 0.104f,
          true);

      const bool in_pause_or_upgrades =
          guest_snapshot_.pause_widget_visible || guest_snapshot_.map_or_upgrade_visible;
      const bool show_tabs =
          in_pause_or_upgrades ||
          (!guest_snapshot_.main_menu_visible && !guest_snapshot_.dialog_visible);
      if (show_tabs) {
        add_trigger("ui_menu_tab_prev", "< Tab", "icon_prev", 255, 0,
                    0.105f, 0.085f, 0.135f, 0.078f);
        add_trigger("ui_menu_tab_next", "Tab >", "icon_next", 0, 255,
                    0.255f, 0.085f, 0.135f, 0.078f);
      }

      add("ui_menu_back", "Back", "icon_free_back", kB, 0.89f, 0.085f, 0.135f, 0.082f);
      if (in_pause_or_upgrades) {
        add("ui_menu_lb", "LB", "icon_prev", kLeftShoulder, 0.415f, 0.870f, 0.110f, 0.082f);
        add("ui_menu_rb", "RB", "icon_next", kRightShoulder, 0.545f, 0.870f, 0.110f, 0.082f);
        add("ui_menu_auto_upgrade", "Auto-Upg", "icon_free_save", kY, 0.715f, 0.870f, 0.155f,
            0.095f);
      } else if (guest_snapshot_.main_menu_visible && guest_snapshot_.main_menu_subpage == 0) {
        add("ui_menu_storage", "Storage", "icon_free_save", kY, 0.725f, 0.870f, 0.145f, 0.095f);
      }
      add("ui_menu_confirm", "Select", "touch_tap", kA, 0.89f, 0.870f, 0.145f, 0.095f);
      break;
    }
    case wos::hooks::GameUiMode::kCutscene: {
      // Visual == Hitbox invariant: only expose Skip / Pause pills while the cutscene HUD is
      // revealed (~3 seconds after a tap); a stray tap while hidden reveals them first.
      if (now_ms < cutscene_controls_until_ms_) {
        add("ui_cutscene_skip", "Skip", "icon_free_skip", static_cast<uint16_t>(kStart | kA),
            0.760f, 0.085f, 0.125f, 0.082f);
        add("ui_cutscene_pause", "Pause", "icon_free_pause", kStart, 0.900f, 0.085f, 0.130f,
            0.082f);
      }
      break;
    }
    case wos::hooks::GameUiMode::kLoading:
    case wos::hooks::GameUiMode::kUnknown:
    case wos::hooks::GameUiMode::kGameplay:
      break;
  }
  return pills;
}

float ControlState::HitRadius(const Control& c) const {
  const float min_dim = std::min(width_, height_);
  const float scaled = c.radius * min_dim * layout_.scale;
  const bool is_dpad = c.id.rfind("dp", 0) == 0;
  const float min_touch = (is_dpad ? 0.036f : 0.044f) * min_dim;
  return std::max({8.0f, scaled, min_touch});
}

const Control* ControlState::HitTest(float x, float y) const {
  const GameplayContext ctx = ActiveGameplayContextLocked();
  // Later controls win, so a small control drawn over a large one takes the touch.
  for (auto it = layout_.controls.rbegin(); it != layout_.controls.rend(); ++it) {
    if (!IsControlVisibleInContextLocked(*it, ctx)) {
      continue;
    }
    const float cx = it->x * width_;
    const float cy = it->y * height_;
    const float r = HitRadius(*it);
    const float dx = x - cx;
    const float dy = y - cy;
    if (dx * dx + dy * dy <= r * r) {
      return &*it;
    }
  }
  // Second pass: the zones of floating sticks. Circles went first, so a button inside a zone wins.
  for (auto it = layout_.controls.rbegin(); it != layout_.controls.rend(); ++it) {
    if (!IsControlVisibleInContextLocked(*it, ctx) || !it->floating || !it->IsStick() ||
        it->zone.Empty()) {
      continue;
    }
    if (it->zone.Contains(x / width_, y / height_)) {
      return &*it;
    }
  }
  return nullptr;
}

void ControlState::SetWindowSize(float width, float height) {
  std::lock_guard lock(mutex_);
  if (width_ == width && height_ == height) {
    return;
  }
  width_ = width;
  height_ = height;
  // The controls moved under the fingers in pixel terms: start over.
  ClearActiveTouchesLocked();
}

void ControlState::PointerDown(uint32_t pointer_id, float x, float y, int64_t now_ms) {
  std::lock_guard lock(mutex_);
  if (physical_controller_connected_) {
    return;
  }
  if ((!enabled_ && !ui_touch_allowed_) || editing_layout_ || pointer_id == UINT32_MAX ||
      width_ <= 0.0f || height_ <= 0.0f) {
    return;
  }
  // When gameplay touch is OFF, ignore gameplay-mode pointers completely (menus/cutscenes still work).
  if (!enabled_ && ui_mode_ == wos::hooks::GameUiMode::kGameplay) {
    return;
  }

  last_touch_ms_ = now_ms;
  const bool was_controller = (modality_ == InputModality::kController);
  if (was_controller) {
    modality_ = InputModality::kTouch;
    ReportDiag("touch: input switched to touch prompts");
  }

  const float nx = std::clamp(x / width_, 0.0f, 1.0f);
  const float ny = std::clamp(y / height_, 0.0f, 1.0f);
  if (!ui_blocker_.Empty() && ui_blocker_.Contains(nx, ny)) {
    UiPointer blocked;
    blocked.down_x = x;
    blocked.down_y = y;
    blocked.last_step_x = x;
    blocked.last_step_y = y;
    blocked.blocked_by_overlay = true;
    ui_active_.emplace(pointer_id, std::move(blocked));
    return;
  }

  if (overlay_hidden_) {
    LogPointer("down", ui_mode_, "(ignored: overlay hidden)", now_ms);
    return;
  }

  if (was_controller) {
    // Touch controls were auto-hidden while the physical controller was active; this touch brings
    // them back visibly without firing a blind click on a button that was not drawn yet.
    LogPointer("down", ui_mode_, "(woke touch controls from controller)", now_ms);
    return;
  }

  // Choose-a-Path RVB overlay is a gameplay context even when generic dialog_visible makes the
  // guest UI mode kMenu/kCutscene. Handle its visible Red/Black/Confirm hitboxes BEFORE pill routing
  // so the old Skip/Pause-only menu row can never swallow the choice.
  if (guest_snapshot_.story_choice_active) {
    const float min_dim = std::min(width_, height_);
    const float ry = 0.68f * height_;
    const float sr = 0.120f * min_dim;
    const wos::hooks::MenuTapAction action =
        wos::hooks::ResolveStoryChoiceTapAction(guest_snapshot_, nx, ny);
    bool confirmed_hit = action.send_confirm;
    if (!confirmed_hit && nx >= 0.38f && nx <= 0.62f && ny >= 0.815f && ny <= 0.925f) {
      confirmed_hit = true;
    }
    int hsteps = action.dpad_horizontal_steps;
    if (hsteps == 0 && !confirmed_hit) {
      if (Length(x - 0.325f * width_, y - ry) <= sr) {
        hsteps = guest_snapshot_.rvb_selected_black ? -1 : 0;
      } else if (Length(x - 0.675f * width_, y - ry) <= sr) {
        hsteps = guest_snapshot_.rvb_selected_black ? 0 : 1;
      }
    }
    if (hsteps != 0 || confirmed_hit) {
      QueueStoryChoiceLocked(hsteps, confirmed_hit, now_ms);
      EmitHapticLocked(22);
      LogPointer("down", ui_mode_,
                 confirmed_hit ? "story_choice_confirm"
                               : (hsteps < 0 ? "story_choice_red" : "story_choice_black"),
                 now_ms);
    } else {
      LogPointer("down", ui_mode_, "story_choice_miss", now_ms);
    }
    return;
  }

  if (ui_mode_ != wos::hooks::GameUiMode::kGameplay) {
    if (ui_mode_ == wos::hooks::GameUiMode::kUnknown ||
        ui_mode_ == wos::hooks::GameUiMode::kLoading) {
      LogPointer("down", ui_mode_, "(ignored: no UI in this mode)", now_ms);
      return;
    }
    if (!ui_pills_visible_) {
      // Nothing is drawn, so nothing may be hit.
      LogPointer("down", ui_mode_, "(ignored: pad hidden)", now_ms);
      return;
    }
    ui_active_.erase(pointer_id);
    UiPointer ptr;
    ptr.down_x = x;
    ptr.down_y = y;
    ptr.last_step_x = x;
    ptr.last_step_y = y;
    const auto pills = BuildUiPillsLocked(now_ms);
    const UiPill* best_pill = nullptr;
    float best_dist2 = 1e9f;
      for (const UiPill& p : pills) {
        if (PillContains(p, nx, ny)) {
          const float dx = nx - p.nx;
          const float dy = ny - p.ny;
          const float d2 = dx * dx + dy * dy;
          if (d2 < best_dist2) {
            best_dist2 = d2;
            best_pill = &p;
          }
        }
      }
      if (best_pill == nullptr && ui_mode_ == wos::hooks::GameUiMode::kMenu) {
        // Continuous circular D-pad hub with zero dead zones between the 4 directional arrows.
        const float dp_cx = 0.115f * width_;
        const float dp_cy = 0.700f * height_;
        const float dp_hit_r = std::max(54.0f, height_ * 0.145f) * 1.25f;
        const float dx = x - dp_cx;
        const float dy = y - dp_cy;
        if (dx * dx + dy * dy <= dp_hit_r * dp_hit_r) {
          const char* target_id = std::fabs(dx) >= std::fabs(dy)
                                      ? (dx >= 0.0f ? "ui_menu_dp_right" : "ui_menu_dp_left")
                                      : (dy >= 0.0f ? "ui_menu_dp_down" : "ui_menu_dp_up");
          for (const UiPill& p : pills) {
            if (p.id == target_id) {
              best_pill = &p;
              break;
            }
          }
        }
      }
    if (best_pill != nullptr) {
      ptr.pill_id = best_pill->id;
      ptr.pill_button = best_pill->button;
      ptr.pill_lt = best_pill->left_trigger;
      ptr.pill_rt = best_pill->right_trigger;
      ++presses_[best_pill->id];
      const int64_t hold_ms =
          best_pill->button == kStart ? kStartPulseMs : kTapConfirmMinPulseMs;
      TriggerPillLatchLocked(best_pill->id, best_pill->button, best_pill->left_trigger,
                             best_pill->right_trigger, hold_ms, now_ms, 1);
      if (ui_mode_ == wos::hooks::GameUiMode::kCutscene) {
        cutscene_controls_until_ms_ = now_ms + kCutsceneRevealMs;
        if (best_pill->id == "ui_cutscene_skip" &&
            !wos::hooks::IsMoviePlaying(guest_snapshot_) && cutscene_skip_pressed_ms_ == 0) {
          cutscene_skip_pressed_ms_ = now_ms;
        }
      }
    } else if (ui_mode_ == wos::hooks::GameUiMode::kStartScreen) {
      ptr.pill_id = "ui_start_prompt";
      ptr.pill_button = static_cast<uint16_t>(kStart | kA);
      ++presses_[ptr.pill_id];
      TriggerPillLatchLocked("ui_start_prompt", static_cast<uint16_t>(kStart | kA), 0, 0,
                             kStartPulseMs, now_ms, 1);
    } else if (ui_mode_ == wos::hooks::GameUiMode::kCutscene) {
      // Tapping outside Skip/Pause reveals cutscene controls cleanly without skipping.
      cutscene_controls_until_ms_ = now_ms + kCutsceneRevealMs;
      ptr.pill_id = "cutscene_reveal";
    }
    LogPointer("down", ui_mode_,
               ptr.pill_id.empty() ? std::string_view{} : std::string_view{ptr.pill_id}, now_ms);
    ui_active_.emplace(pointer_id, std::move(ptr));
    return;
  }

  if (const auto old_it = active_.find(pointer_id); old_it != active_.end()) {
    // Never leak a held press count if a platform reuses/collides a pointer ID without an up event.
    const Active old = old_it->second;
    active_.erase(old_it);
    if (old.stick) {
      if (const Control* c = layout_.Find(old.control)) {
        sticks_[static_cast<size_t>(StickIndex(*c))] = {};
      }
      stick_by_control_.erase(old.control);
    } else {
      auto p = presses_.find(old.control);
      if (p != presses_.end() && --p->second <= 0) {
        presses_.erase(p);
        press_reads_.erase(old.control);
      }
    }
  }
  last_gameplay_action_ms_ = now_ms;
  const GameplayContext ctx = ActiveGameplayContextLocked();

  // If the radial Special Wheel is open in tap-mode, picking an unlocked sector fires LB + X/Y/B atomically.
  if (special_open_ && !special_hold_mode_) {
    const int sec = SpecialSectorAtLocked(x, y);
    special_open_ = false;
    special_hover_sector_ = -1;
    if (sec >= 0) {
      const bool sym = ActiveSuitIsBlackLocked();
      if (smart_resolver_.IsSpecialSlotUnlocked(sec, sym, guest_snapshot_.abilities)) {
        const uint16_t face = (sec == 0) ? kX : (sec == 1 ? kY : kB);
        QueuePulseLocked(static_cast<uint16_t>(kLeftShoulder | face), 160, now_ms, 3);
        EmitHapticLocked(18);
        LogPointer("down", ui_mode_,
                   sec == 0 ? "special_x" : (sec == 1 ? "special_y" : "special_b"), now_ms);
        return;
      }
    }
  }

  // Temporary Right Stick QTE Halo (ST[0/1/2/4/7] — btn_id == 10, works completely independently of
  // drag-anywhere camera and Left Stick!).
  bool has_rs_qte = false;
  bool has_dpad_qte = false;
  int32_t dpad_qte_anim = 0;
  for (uint8_t i = 0; i < guest_snapshot_.qte_prompt_count && i < 4; ++i) {
    const int32_t bid = guest_snapshot_.qte_prompts[i].btn_id;
    if (bid == wos::hooks::guest_addrs::kGameBtnRS) {
      has_rs_qte = true;
    } else if (bid == wos::hooks::guest_addrs::kGameBtnDPad ||
               bid == wos::hooks::guest_addrs::kGameBtnDPadAlias) {
      has_dpad_qte = true;
      dpad_qte_anim = guest_snapshot_.qte_prompts[i].anim_id;
    }
  }
  if (guest_snapshot_.qte_active && has_rs_qte) {
    const float rs_cx = (layout_.left_handed ? 0.20f : 0.80f) * width_;
    const float rs_cy = 0.66f * height_;
    const float rs_r = 0.135f * std::min(width_, height_);
    if (Length(x - rs_cx, y - rs_cy) <= rs_r * 1.25f) {
      Active a;
      a.control = "qte_rstick";
      a.stick = true;
      a.qte_rs_halo = true;
      a.center_x = rs_cx;
      a.center_y = rs_cy;
      a.radius = rs_r;
      a.down_x = x;
      a.down_y = y;
      a.down_ms = now_ms;
      active_.emplace(pointer_id, a);
      stick_by_control_["qte_rstick"] = static_cast<int>(pointer_id);
      last_press_ms_["qte_rstick"] = now_ms;
      float rdx = (x - rs_cx) / rs_r;
      float rdy = (y - rs_cy) / rs_r;
      const float rlen = Length(rdx, rdy);
      if (rlen > 1.0f) { rdx /= rlen; rdy /= rlen; }
      sticks_[kRightStick] = {rdx, rdy};
      LogPointer("down", ui_mode_, "qte_rstick", now_ms);
      return;
    }
  }
  // Temporary 4-way D-Pad QTE mini-pad (btn_id == 8 / 11).
  if (guest_snapshot_.qte_active && has_dpad_qte) {
    const float dp_cx = 0.50f * width_;
    const float dp_cy = 0.72f * height_;
    const float dp_r = 0.115f * std::min(width_, height_);
    const float dx = x - dp_cx;
    const float dy = y - dp_cy;
    if (dx * dx + dy * dy <= dp_r * dp_r) {
      uint16_t dbtn = kDPadDown;
      if (std::fabs(dx) >= std::fabs(dy)) {
        dbtn = dx >= 0.0f ? kDPadRight : kDPadLeft;
      } else {
        dbtn = dy >= 0.0f ? kDPadDown : kDPadUp;
      }
      if (dpad_qte_anim == wos::hooks::guest_addrs::kQteAnimUp && std::hypot(dx, dy) < dp_r * 0.35f) dbtn = kDPadUp;
      if (dpad_qte_anim == wos::hooks::guest_addrs::kQteAnimDown && std::hypot(dx, dy) < dp_r * 0.35f) dbtn = kDPadDown;
      if (dpad_qte_anim == wos::hooks::guest_addrs::kQteAnimLeft && std::hypot(dx, dy) < dp_r * 0.35f) dbtn = kDPadLeft;
      if (dpad_qte_anim == wos::hooks::guest_addrs::kQteAnimRight && std::hypot(dx, dy) < dp_r * 0.35f) dbtn = kDPadRight;
      QueueQteTapOrMashLocked(dbtn, 0, 0, guest_snapshot_.qte_is_mash, false, now_ms);
      EmitHapticLocked(16);
      last_press_ms_["qte_dpad"] = now_ms;
      LogPointer("down", ui_mode_, "qte_dpad", now_ms);
      return;
    }
  }

  // ST[3] Simultaneous 2-Button QTE Chord Bridge (1-thumb tap sets BOTH bits in SAME PadState!).
  if (guest_snapshot_.qte_active && guest_snapshot_.qte_is_dual_chord &&
      guest_snapshot_.qte_prompt_count >= 2) {
    float p0x, p0y, p1x, p1y, bx, by, br;
    if (ComputeDualQteGeometryLocked(p0x, p0y, p1x, p1y, bx, by, br)) {
      const float min_dim = std::min(width_, height_);
      if (qte_chord_button_ &&
          Length(x - bx * width_, y - by * height_) <= br * min_dim * 1.15f) {
        uint16_t mask = 0;
        uint8_t lt = 0, rt = 0;
        for (int i = 0; i < 2; ++i) {
          const int32_t bid = guest_snapshot_.qte_prompts[i].btn_id;
          if (bid == wos::hooks::guest_addrs::kGameBtnLT) lt = 255;
          else if (bid == wos::hooks::guest_addrs::kGameBtnRT) rt = 255;
          else mask |= GameBtnIdToPadMask(bid);
        }
        QueueQteTapOrMashLocked(mask, lt, rt, false, true, now_ms);
        EmitHapticLocked(22);
        last_press_ms_["qte_chord"] = now_ms;
        LogPointer("down", ui_mode_, "qte_chord_bridge", now_ms);
        return;
      }
      // In cutscene dual-button mode, also hit-test each symmetrical lower-third button directly.
      if (guest_snapshot_.qte_in_cutscene) {
        const float qr = 0.088f * min_dim * 1.25f;
        for (int i = 0; i < 2; ++i) {
          const float px = (i == 0 ? p0x : p1x) * width_;
          const float py = (i == 0 ? p0y : p1y) * height_;
          if (Length(x - px, y - py) <= qr) {
            const int32_t bid = guest_snapshot_.qte_prompts[i].btn_id;
            uint16_t mask = GameBtnIdToPadMask(bid);
            uint8_t lt = (bid == wos::hooks::guest_addrs::kGameBtnLT) ? 255 : 0;
            uint8_t rt = (bid == wos::hooks::guest_addrs::kGameBtnRT) ? 255 : 0;
            QueueQteTapOrMashLocked(mask, lt, rt, guest_snapshot_.qte_is_mash, false, now_ms);
            if (guest_snapshot_.qte_is_alternating) {
              qte_alt_active_idx_ = 1 - i;
            }
            EmitHapticLocked(18);
            last_press_ms_[i == 0 ? "qte_p0" : "qte_p1"] = now_ms;
            return;
          }
        }
      }
    }
  }

  // Isolated QTE prompt mode (cutscene single prompt or unmapped button): large thumb-ready button.
  const bool qte_isolated =
      ctx == GameplayContext::kQte && guest_snapshot_.qte_active &&
      !guest_snapshot_.qte_is_dual_chord && !has_rs_qte && !has_dpad_qte &&
      guest_snapshot_.qte_in_cutscene;
  if (qte_isolated) {
    const float qx = (layout_.left_handed ? 0.18f : 0.82f) * width_;
    const float qy = 0.65f * height_;
    const float qr = 0.145f * std::min(width_, height_);
    const float dx = x - qx;
    const float dy = y - qy;
    if (dx * dx + dy * dy <= qr * qr) {
      const int32_t bid = guest_snapshot_.qte_button_id;
      uint16_t btn = GameBtnIdToPadMask(bid);
      uint8_t lt = (bid == wos::hooks::guest_addrs::kGameBtnLT) ? 255 : 0;
      uint8_t rt = (bid == wos::hooks::guest_addrs::kGameBtnRT) ? 255 : 0;
      if (btn == 0 && lt == 0 && rt == 0) btn = kX;
      QueueQteTapOrMashLocked(btn, lt, rt, guest_snapshot_.qte_is_mash, false, now_ms);
      EmitHapticLocked(20);
      last_press_ms_["qte_prompt"] = now_ms;
      LogPointer("down", ui_mode_, "qte_prompt", now_ms);
      return;
    }
  }

  // Story Choice mode: Red (left) vs Black (right) moral fork buttons.
  if (ctx == GameplayContext::kStory && guest_snapshot_.story_choice_active) {
    const float ry = 0.68f * height_;
    const float sr = 0.125f * std::min(width_, height_);
    if (Length(x - 0.325f * width_, y - ry) <= sr) {
      QueuePulseLocked(kA, 150, now_ms, 1);
      EmitHapticLocked(22);
      return;
    }
    if (Length(x - 0.675f * width_, y - ry) <= sr) {
      QueuePulseLocked(kX, 150, now_ms, 1);
      EmitHapticLocked(22);
      return;
    }
  }

  // Tap on circular minimap pauses the game (kStart), dynamically synced to layout_.hud_minimap
  // (Top-Left default, clears left stick completely; old bottom-left corner never pauses!).
  if (!minimap_pending_ && stick_by_control_.count("lstick") == 0) {
    const float mm_cx = layout_.hud_minimap.x * width_;
    const float mm_cy = layout_.hud_minimap.y * height_;
    const float mm_r =
        std::clamp(0.115f * layout_.hud_minimap.scale, 0.06f, 0.18f) * std::min(width_, height_);
    if (Length(x - mm_cx, y - mm_cy) <= mm_r) {
      minimap_pending_ = true;
      minimap_pointer_id_ = pointer_id;
      minimap_down_x_ = x;
      minimap_down_y_ = y;
      minimap_down_ms_ = now_ms;
      minimap_max_travel_px_ = 0.0f;
      LogPointer("down", ui_mode_, "minimap_pause", now_ms);
      return;
    }
  }

  const Control* hit = HitTest(x, y);
  if (!hit) {
    // True native right-side camera swipe anywhere outside buttons and the left stick zone.
    if (!cam_active_ && x >= width_ * 0.35f) {
      cam_active_ = true;
      cam_pointer_id_ = pointer_id;
      cam_down_x_ = x;
      cam_down_y_ = y;
      cam_down_ms_ = now_ms;
      cam_max_travel_px_ = 0.0f;
      cam_prev_x_ = x;
      cam_prev_y_ = y;
      cam_cycle_accum_x_ = 0.0f;
      cam_pending_dx_ = 0.0f;
      cam_pending_dy_ = 0.0f;
      cam_smooth_rx_ = 0.0f;
      cam_smooth_ry_ = 0.0f;
      cam_last_read_ms_ = 0;
      cam_vel_x_ = 0.0f;
      cam_vel_y_ = 0.0f;
      cam_last_move_ms_ = now_ms;
      LogPointer("down", ui_mode_, "camera", now_ms);
      return;
    }
    LogPointer("down", ui_mode_, "(miss)", now_ms);
    return;
  }
  // A stick takes one pointer at a time; a second finger on it is ignored.
  if (hit->IsStick() && stick_by_control_.count(hit->id)) {
    LogPointer("down", ui_mode_, hit->id, now_ms);
    return;
  }
  if (hit->id == "special") {
    special_open_ = true;
    special_hold_mode_ = true;
    special_pointer_id_ = pointer_id;
    special_last_x_ = x;
    special_last_y_ = y;
    special_hover_sector_ = -1;
    last_press_ms_["special"] = now_ms;
    LogPointer("down", ui_mode_, "special", now_ms);
    return;
  }
  if (hit->id == "allies") {
    // One-thumb Allies gesture (Doc 02 §3): tap = Summon/Focus (D-Pad Down),
    // swipe L/R = Cycle (D-Pad L/R), swipe Up (when active) = Dismiss (D-Pad Up).
    Active a;
    a.control = hit->id;
    a.allies_gesture = true;
    a.center_x = hit->x * width_;
    a.center_y = hit->y * height_;
    a.radius = HitRadius(*hit);
    a.down_x = x;
    a.down_y = y;
    a.down_ms = now_ms;
    active_.emplace(pointer_id, a);
    last_press_ms_["allies"] = now_ms;
    LogPointer("down", ui_mode_, "allies", now_ms);
    return;
  }
  if (hit->id == "dodge") {
    // Atomic Evade / Air-Evade (REA/13: RB + A + current left stick in SAME PadState).
    // Expire any stale already-read pulse so dodge/dash fires immediately.
    if (!pulses_.empty() && now_ms >= pulse_end_ms_ && pulse_reads_ >= 1) {
      pulses_.pop_front();
      pulse_reads_ = 0;
      pulse_end_ms_ = pulses_.empty() ? 0 : now_ms + pulses_.front().duration_ms;
    }
    const bool air = (guest_snapshot_.is_airborne || guest_snapshot_.spidey_mode == 5u) &&
                     !guest_snapshot_.is_swinging;
    QueuePulseLocked(static_cast<uint16_t>(kRightShoulder | kA), 140, now_ms, 3);
    EmitHapticLocked(14);
    last_press_ms_["dodge"] = now_ms;
    LogPointer("down", ui_mode_, air ? "air_dash" : "dodge", now_ms);
    return;
  }
  if (hit->id == "suit" || hit->id == "strike") {
    EmitHapticLocked(hit->id == "suit" ? 20 : 14);
  }
  Active a;
  a.control = hit->id;
  a.stick = hit->IsStick();
  a.center_x = hit->x * width_;
  a.center_y = hit->y * height_;
  a.radius = HitRadius(*hit);
  a.down_x = x;
  a.down_y = y;
  a.down_ms = now_ms;
  a.max_travel_px = 0.0f;
  if (hit->floating && hit->IsStick() && stick_mode_ != StickMode::kFixed) {
    // The pad appears under the finger, kept a radius inside the zone.
    a.center_x = ClampedToZone(x, hit->zone.x0 * width_ + a.radius, hit->zone.x1 * width_ - a.radius,
                               hit->x * width_);
    a.center_y = ClampedToZone(y, hit->zone.y0 * height_ + a.radius, hit->zone.y1 * height_ - a.radius,
                               hit->y * height_);
  }
  active_.emplace(pointer_id, a);
  last_press_ms_[hit->id] = now_ms;
  LogPointer("down", ui_mode_, hit->id, now_ms);
  if (a.stick) {
    stick_by_control_[hit->id] = static_cast<int>(pointer_id);
  } else {
    std::erase_if(gameplay_latches_,
                  [&](const GameplayLatch& l) { return l.id == hit->id; });
    auto& count = presses_[hit->id];
    if (count == 0) {
      press_reads_[hit->id] = 0;
    }
    ++count;
  }
}

void ControlState::PointerMove(uint32_t pointer_id, float x, float y, int64_t now_ms) {
  std::lock_guard lock(mutex_);
  if (physical_controller_connected_ || editing_layout_) {
    return;
  }
  if (ui_mode_ == wos::hooks::GameUiMode::kMenu) {
    const auto uit = ui_active_.find(pointer_id);
    if (uit == ui_active_.end() || uit->second.blocked_by_overlay || !uit->second.pill_id.empty()) {
      return;
    }
    UiPointer& ptr = uit->second;
    const float threshold = std::max(28.0f, 0.055f * std::min(width_, height_));
    const float dx = x - ptr.last_step_x;
    const float dy = y - ptr.last_step_y;
    if (std::fabs(dx) >= threshold || std::fabs(dy) >= threshold) {
      ptr.swiped = true;
      uint16_t dir = 0;
      if (std::fabs(dy) >= std::fabs(dx)) {
        dir = dy > 0.0f ? kDPadDown : kDPadUp;
      } else {
        dir = dx > 0.0f ? kDPadRight : kDPadLeft;
      }
      QueuePulseLocked(dir, kMenuStepHoldMs, now_ms);
      QueuePulseLocked(0, kMenuStepGapMs, now_ms);
      ptr.last_step_x = x;
      ptr.last_step_y = y;
    }
    return;
  }

  if (ui_mode_ == wos::hooks::GameUiMode::kGameplay && minimap_pending_ &&
      pointer_id == minimap_pointer_id_) {
    const float travel = Length(x - minimap_down_x_, y - minimap_down_y_);
    minimap_max_travel_px_ = std::max(minimap_max_travel_px_, travel);
    // Any intentional drag (> 10 px) hands off seamlessly to the floating left stick.
    if (travel > 10.0f && stick_by_control_.count("lstick") == 0) {
      minimap_pending_ = false;
      minimap_pointer_id_ = UINT32_MAX;
      if (const Control* stick = layout_.Find("lstick"); stick && stick->visible) {
        Active a;
        a.control = stick->id;
        a.stick = true;
        a.radius = HitRadius(*stick);
        a.down_x = minimap_down_x_;
        a.down_y = minimap_down_y_;
        a.down_ms = minimap_down_ms_;
        a.center_x = stick->floating && stick_mode_ != StickMode::kFixed
                         ? minimap_down_x_
                         : stick->x * width_;
        a.center_y = stick->floating && stick_mode_ != StickMode::kFixed
                         ? minimap_down_y_
                         : stick->y * height_;
        a.max_travel_px = travel;
        active_.emplace(pointer_id, a);
        stick_by_control_[stick->id] = static_cast<int>(pointer_id);
        float sdx = (x - a.center_x) / a.radius;
        float sdy = (y - a.center_y) / a.radius;
        const float slen = Length(sdx, sdy);
        if (slen > 1.0f) {
          sdx /= slen;
          sdy /= slen;
        }
        sticks_[kLeftStick] = {sdx, sdy};
      }
    }
    return;
  }

  if (ui_mode_ == wos::hooks::GameUiMode::kGameplay && special_hold_mode_ &&
      pointer_id == special_pointer_id_) {
    special_last_x_ = x;
    special_last_y_ = y;
    special_hover_sector_ = SpecialSectorAtLocked(x, y);
    last_gameplay_action_ms_ = now_ms;
    return;
  }

  if (ui_mode_ == wos::hooks::GameUiMode::kGameplay && cam_active_ &&
      pointer_id == cam_pointer_id_) {
    const float dx = x - cam_prev_x_;
    const float dy = y - cam_prev_y_;
    cam_prev_x_ = x;
    cam_prev_y_ = y;
    cam_max_travel_px_ = std::max(cam_max_travel_px_, Length(x - cam_down_x_, y - cam_down_y_));
    last_gameplay_action_ms_ = now_ms;

    // DPI-normalized delta scale (fallback min(w, h) when platform DPI unavailable, Doc 04 §4).
    const float min_dim = std::max(1.0f, std::min(width_, height_));
    const float dpi_norm = display_dpi_ > 0.0f ? (160.0f / display_dpi_) : (720.0f / min_dim);

    // While Target-Locked (LT held), horizontal flick emits a 120 ms RS target-switch pulse.
    if (guest_snapshot_.is_locked_on) {
      cam_cycle_accum_x_ += dx * dpi_norm;
      const float step_dp = 32.0f;
      if (std::fabs(cam_cycle_accum_x_) >= step_dp) {
        const float dir = cam_cycle_accum_x_ > 0.0f ? 1.0f : -1.0f;
        cam_vel_x_ = dir;
        cam_vel_y_ = 0.0f;
        cam_pending_dx_ = dir * 120.0f;
        cam_pending_dy_ = 0.0f;
        cam_cycle_accum_x_ = 0.0f;
        cam_last_move_ms_ = now_ms;
      }
      return;
    }

    // Context-aware sensitivity multiplier: standard, swinging, car-throw (0.80x damped).
    const bool is_car_aim =
        guest_snapshot_.is_carrying_prop || (last_smart_ctx_ == SmartContext::kVehicleCar);
    const float base_sens = guest_snapshot_.is_swinging ? swing_camera_sensitivity_
                                                        : camera_sensitivity_;
    const float ctx_mult = is_car_aim ? 0.80f : 1.0f;
    const float sens = std::clamp(base_sens * ctx_mult, 0.40f, 4.00f);
    const float y_sign = invert_camera_y_ ? -1.0f : 1.0f;
    const float dt_ms = std::clamp(static_cast<float>(now_ms - cam_last_move_ms_), 4.0f, 50.0f);
    const float dpx = dx * dpi_norm;
    const float dpy = (dy * y_sign) * dpi_norm;
      const float mag_dp = Length(dpx, dpy);
      if (mag_dp >= 0.35f) {
        // 1:1 slow aiming; gentle flick boost capped at 1.65x for crisp 180-degree turns.
        const float speed = mag_dp / dt_ms;  // dp/ms
        const float flick_boost = std::clamp(1.0f + std::max(0.0f, speed - 0.55f) * 0.45f, 1.0f, 1.65f);
        const float scaled_dx = dpx * sens * flick_boost;
        const float scaled_dy = dpy * sens * flick_boost;
        // Reversing swipe direction immediately cancels opposite residual backlog (crisp response!).
        if (cam_pending_dx_ * scaled_dx < 0.0f) cam_pending_dx_ = 0.0f;
        if (cam_pending_dy_ * scaled_dy < 0.0f) cam_pending_dy_ = 0.0f;
        const float max_backlog = 260.0f * sens;
        cam_pending_dx_ = std::clamp(cam_pending_dx_ + scaled_dx, -max_backlog, max_backlog);
        cam_pending_dy_ = std::clamp(cam_pending_dy_ + scaled_dy, -max_backlog, max_backlog);
        cam_vel_x_ = std::clamp(scaled_dx / 12.0f, -1.0f, 1.0f);
        cam_vel_y_ = std::clamp(scaled_dy / 12.0f, -1.0f, 1.0f);
        cam_last_move_ms_ = now_ms;
      }
    return;
  }

  const auto it = active_.find(pointer_id);
  if (it == active_.end()) {
    return;
  }
  Active& a = it->second;
  last_gameplay_action_ms_ = now_ms;
  if (a.allies_gesture) {
    if (!a.allies_swiped) {
      const float dx = x - a.down_x;
      const float dy = y - a.down_y;
      const float swipe_px = std::max(28.0f, 0.045f * std::min(width_, height_));
      if (std::fabs(dx) >= swipe_px || std::fabs(dy) >= swipe_px) {
        a.allies_swiped = true;
        if (std::fabs(dx) >= std::fabs(dy)) {
          QueuePulseLocked(dx < 0.0f ? kDPadLeft : kDPadRight, 90, now_ms, 2);
          EmitHapticLocked(12);
        } else if (dy < 0.0f && guest_snapshot_.ally_active) {
          QueuePulseLocked(kDPadUp, 110, now_ms, 2);
          EmitHapticLocked(16);
        }
      }
    }
    return;
  }
  if (!a.stick) {
    // One-thumb Uppercut slide (X -> A): emits atomic kX|kA together for 100 ms when unlocked!
    if (a.control == "attack" && !a.uppercut_fired &&
        smart_resolver_.IsUppercutSlideEnabled(guest_snapshot_.abilities)) {
      if (const Control* boost = layout_.Find("boost")) {
        const float bx = boost->x * width_;
        const float by = boost->y * height_;
        const float br = HitRadius(*boost);
        if (Length(x - bx, y - by) <= br * 1.25f) {
          a.uppercut_fired = true;
          QueuePulseLocked(static_cast<uint16_t>(kX | kA), 100, now_ms, 3);
          EmitHapticLocked(18);
          LogPointer("move", ui_mode_, "uppercut_chord", now_ms);
        }
      }
    }
    // Optional Swing Boost Assist: while holding Swing (RT), sliding thumb toward Boost seamlessly
    // latches LS boost without releasing RT swing.
    if (swing_boost_assist_ && a.control == "swing") {
      if (const Control* boost = layout_.Find("boost")) {
        const float bx = boost->x * width_;
        const float by = boost->y * height_;
        const float br = HitRadius(*boost);
        const float dist_from_swing = Length(x - a.center_x, y - a.center_y);
        const float dist_to_boost = Length(x - bx, y - by);
        const float vx = bx - a.center_x;
        const float vy = by - a.center_y;
        const float vlen = Length(vx, vy);
        const float dot = (vlen > 1.0f && dist_from_swing > 1.0f)
                              ? ((x - a.center_x) * vx + (y - a.center_y) * vy) /
                                    (dist_from_swing * vlen)
                              : 0.0f;
        a.swing_boost_active = (dist_to_boost <= br * 1.55f) ||
                               (dist_from_swing >= a.radius * 0.70f && dot >= 0.45f);
      }
    }
    return;
  }
  a.max_travel_px = std::max(a.max_travel_px, std::hypot(x - a.down_x, y - a.down_y));
  if (a.qte_rs_halo) {
    float rdx = (x - a.center_x) / a.radius;
    float rdy = (y - a.center_y) / a.radius;
    const float rlen = Length(rdx, rdy);
    if (qte_stick_assist_ && rlen >= 0.45f) {
      for (uint8_t i = 0; i < guest_snapshot_.qte_prompt_count && i < 4; ++i) {
        if (guest_snapshot_.qte_prompts[i].btn_id == wos::hooks::guest_addrs::kGameBtnRS &&
            IsStickRotateAnim(guest_snapshot_.qte_prompts[i].anim_id)) {
          const float angle = std::atan2(rdy, rdx);
          qte_rs_orbit_angle_ = angle;
          sticks_[kRightStick] = {std::cos(angle), std::sin(angle)};
          return;
        }
      }
    }
    if (rlen > 1.0f) { rdx /= rlen; rdy /= rlen; }
    sticks_[kRightStick] = {rdx, rdy};
    return;
  }
  const Control* c = layout_.Find(a.control);
  if (!c) {
    return;
  }
  const int index = StickIndex(*c);
  float dx = (x - a.center_x) / a.radius;
  float dy = (y - a.center_y) / a.radius;
  const float clamped_len = Length(dx, dy);
  // Keep floating stick origin anchored rock-solid where the thumb landed (no sliding base that
  // flips movement direction when easing back toward center!). Clamp cleanly to the unit circle.
  if (index == kLeftStick && qte_stick_assist_ && clamped_len >= 0.45f) {
    for (uint8_t i = 0; i < guest_snapshot_.qte_prompt_count && i < 4; ++i) {
      if (guest_snapshot_.qte_prompts[i].btn_id == wos::hooks::guest_addrs::kGameBtnLS &&
          IsStickRotateAnim(guest_snapshot_.qte_prompts[i].anim_id)) {
        // Track actual thumb angle directly so the stick ALWAYS goes where the thumb points.
        const float angle = std::atan2(dy, dx);
        qte_ls_orbit_angle_ = angle;
        sticks_[kLeftStick] = {std::cos(angle), std::sin(angle)};
        return;
      }
    }
  }
  if (clamped_len > 1.0f) {
    dx /= clamped_len;
    dy /= clamped_len;
  }
  sticks_[static_cast<size_t>(index)] = {dx, dy};
}

void ControlState::PointerUp(uint32_t pointer_id, int64_t now_ms) {
  std::lock_guard lock(mutex_);
  if (physical_controller_connected_) {
    return;
  }
  if (const auto uit = ui_active_.find(pointer_id); uit != ui_active_.end()) {
    const UiPointer ptr = uit->second;
    ui_active_.erase(uit);
    if (ptr.blocked_by_overlay) {
      return;
    }
    if (!ptr.pill_id.empty()) {
      auto p = presses_.find(ptr.pill_id);
      if (p != presses_.end() && --p->second <= 0) {
        presses_.erase(p);
      }
      for (LatchedPill& l : ui_latches_) {
        if (l.id == ptr.pill_id && l.pointer_held) {
          l.pointer_held = false;
          break;
        }
      }
      PruneUiLatchesLocked(now_ms);
      if (ptr.pill_button != 0) {
        last_press_ms_[ptr.pill_id] = now_ms;
      }
      if (ui_mode_ == wos::hooks::GameUiMode::kCutscene) {
        cutscene_controls_until_ms_ = now_ms + kCutsceneRevealMs;
      }
      return;
    }
    if (width_ <= 0.0f || height_ <= 0.0f) {
      return;
    }
    const float nx = std::clamp(ptr.down_x / width_, 0.0f, 1.0f);
    const float ny = std::clamp(ptr.down_y / height_, 0.0f, 1.0f);
    if (ui_mode_ == wos::hooks::GameUiMode::kStartScreen) {
      QueuePulseLocked(kStart, kStartPulseMs, now_ms, 1);
    } else if (ui_mode_ == wos::hooks::GameUiMode::kMenu && !ptr.swiped) {
      const wos::hooks::MenuTapAction action = wos::hooks::ResolveMenuTapAction(guest_snapshot_, nx, ny);
      if (action.dpad_steps != 0 || action.send_confirm) {
        pulses_.clear();
        pulse_end_ms_ = 0;
        pulse_reads_ = 0;
        const int steps = std::clamp(std::abs(action.dpad_steps), 0, 8);
        const uint16_t dir = action.dpad_steps >= 0 ? kDPadDown : kDPadUp;
        for (int i = 0; i < steps; ++i) {
          QueuePulseLocked(dir, kMenuStepHoldMs, now_ms, 1);
          QueuePulseLocked(0, kMenuStepGapMs, now_ms, 1);
        }
        if (action.send_confirm) {
          QueuePulseLocked(kA, kMenuConfirmHoldMs, now_ms, 1);
        }
      }
    }
    return;
  }

  if (minimap_pending_ && pointer_id == minimap_pointer_id_) {
    const int64_t held_ms = now_ms - minimap_down_ms_;
    const float tap_tol = 10.0f;
    minimap_pending_ = false;
    minimap_pointer_id_ = UINT32_MAX;
    if (held_ms < 180 && minimap_max_travel_px_ <= tap_tol &&
        ui_mode_ == wos::hooks::GameUiMode::kGameplay) {
      QueuePulseLocked(kStart, 120, now_ms, 2);
      EmitHapticLocked(14);
      LogPointer("up", ui_mode_, "minimap_pause", now_ms);
    }
    return;
  }

  if (special_hold_mode_ && pointer_id == special_pointer_id_) {
    const int sec = SpecialSectorAtLocked(special_last_x_, special_last_y_);
    const int chosen = special_hover_sector_ >= 0 ? special_hover_sector_ : sec;
    special_hold_mode_ = false;
    special_pointer_id_ = UINT32_MAX;
    special_open_ = false;
    special_hover_sector_ = -1;
    if (chosen >= 0) {
      const bool sym = ActiveSuitIsBlackLocked();
      if (smart_resolver_.IsSpecialSlotUnlocked(chosen, sym, guest_snapshot_.abilities)) {
        // Smooth hold-and-slide radial: releasing on an unlocked sector fires LB + X/Y/B atomically.
        const uint16_t face = (chosen == 0) ? kX : (chosen == 1 ? kY : kB);
        QueuePulseLocked(static_cast<uint16_t>(kLeftShoulder | face), 160, now_ms, 3);
        EmitHapticLocked(18);
      }
    }
    return;
  }

  if (cam_active_ && pointer_id == cam_pointer_id_) {
    const int64_t held_ms = now_ms - cam_down_ms_;
    const float tap_tol = std::max(10.0f, 0.018f * std::min(width_, height_));
    const bool is_quick_tap = (held_ms < kCamTapRecenterMs && cam_max_travel_px_ < tap_tol);
    cam_active_ = false;
    cam_pointer_id_ = UINT32_MAX;
    cam_vel_x_ = 0.0f;
    cam_vel_y_ = 0.0f;
    cam_pending_dx_ = 0.0f;
    cam_pending_dy_ = 0.0f;
    cam_smooth_rx_ = 0.0f;
    cam_smooth_ry_ = 0.0f;
    cam_last_read_ms_ = 0;
    cam_last_release_ms_ = now_ms;
    cam_cycle_accum_x_ = 0.0f;
    if (is_quick_tap && double_tap_recenter_ && ui_mode_ == wos::hooks::GameUiMode::kGameplay) {
      if (last_cam_tap_ms_ != 0 && (now_ms - last_cam_tap_ms_) <= 340) {
        // Double-tap empty sky recenters camera (R3, Doc 04 §4).
        last_cam_tap_ms_ = 0;
        QueuePulseLocked(kRightThumb, 110, now_ms, 2);
        EmitHapticLocked(12);
        LogPointer("up", ui_mode_, "camera_double_tap_recenter", now_ms);
      } else {
        last_cam_tap_ms_ = now_ms;
        LogPointer("up", ui_mode_, "camera", now_ms);
      }
    } else {
      LogPointer("up", ui_mode_, "camera", now_ms);
    }
    return;
  }

  const auto it = active_.find(pointer_id);
  if (it == active_.end()) {
    return;
  }
  const Active a = it->second;
  active_.erase(it);
  last_press_ms_[a.control] = now_ms;
  LogPointer("up", ui_mode_, a.control, now_ms);
  if (a.allies_gesture) {
    if (!a.allies_swiped) {
      // Tap Allies pill = Summon / Focus (D-Pad Down).
      QueuePulseLocked(kDPadDown, 110, now_ms, 2);
      EmitHapticLocked(14);
    }
    return;
  }
  if (a.qte_rs_halo) {
    sticks_[kRightStick] = {};
    stick_by_control_.erase("qte_rstick");
    return;
  }
  if (a.stick) {
    const Control* c = layout_.Find(a.control);
    if (c) {
      sticks_[static_cast<size_t>(StickIndex(*c))] = {};
    }
    stick_by_control_.erase(a.control);
  } else {
    auto p = presses_.find(a.control);
    if (p != presses_.end() && --p->second <= 0) {
      presses_.erase(p);
      auto r = press_reads_.find(a.control);
      const int reads = r != press_reads_.end() ? r->second : 0;
      if (r != press_reads_.end()) {
        press_reads_.erase(r);
      }
      if (reads == 0) {
        if (const Control* c = layout_.Find(a.control)) {
          // A finger can lift between two title polls: keep the button asserted for one more read
          // so a tap is never lost. Mode changes no longer clear this (SetUiContext keeps presses),
          // which was the main reason a choice sometimes needed several taps.
          gameplay_latches_.push_back(GameplayLatch{
              .id = a.control,
              .button = c->button,
              .remaining_reads = 1,
          });
        }
      }
    }
  }
}

void ControlState::ReleaseAll() {
  std::lock_guard lock(mutex_);
  ClearActiveTouchesLocked();
  pulses_.clear();
  pulse_end_ms_ = 0;
  pulse_reads_ = 0;
}

std::string ControlState::PointerTarget(uint32_t pointer_id) const {
  std::lock_guard lock(mutex_);
  if (cam_active_ && pointer_id == cam_pointer_id_) {
    return "camera";
  }
  if (const auto uit = ui_active_.find(pointer_id); uit != ui_active_.end()) {
    return uit->second.pill_id;
  }
  const auto it = active_.find(pointer_id);
  return it == active_.end() ? std::string{} : it->second.control;
}

PadState ControlState::ComputeUiNavPadLocked(int64_t now_ms) const {
  PadState out;
  PruneUiLatchesLocked(now_ms);
  for (const LatchedPill& l : ui_latches_) {
    if (l.remaining_gap_reads > 0 || now_ms < l.gap_until_ms) {
      continue;
    }
    out.buttons = static_cast<uint16_t>(out.buttons | l.button);
    out.left_trigger = std::max(out.left_trigger, l.left_trigger);
    out.right_trigger = std::max(out.right_trigger, l.right_trigger);
  }
  for (const auto& [pid, ptr] : ui_active_) {
    (void)pid;
    if (!ptr.blocked_by_overlay && !ptr.pill_id.empty()) {
      out.buttons = static_cast<uint16_t>(out.buttons | ptr.pill_button);
      out.left_trigger = std::max(out.left_trigger, ptr.pill_lt);
      out.right_trigger = std::max(out.right_trigger, ptr.pill_rt);
    }
  }
  return out;
}

PadState ControlState::ReadUiNavPad(int64_t now_ms) const {
  std::lock_guard lock(mutex_);
  if (physical_controller_connected_ || (!enabled_ && !ui_touch_allowed_) || editing_layout_) {
    return PadState{};
  }
  return ComputeUiNavPadLocked(now_ms);
}

PadState ControlState::ReadAt(int64_t now_ms) const {
  std::lock_guard lock(mutex_);
  PadState out;
  if (physical_controller_connected_ || (!enabled_ && !ui_touch_allowed_) || editing_layout_) {
    return out;
  }
  if (!enabled_ && ui_mode_ == wos::hooks::GameUiMode::kGameplay) {
    return out;
  }
  if (options_nav_active_ && options_consume_guest_nav_) {
    // Options UI owns navigation; do not leak D-pad/stick/face inputs into background game menus.
    return out;
  }
  PumpPulsesLocked(now_ms);
  if (!pulses_.empty()) {
    out.buttons = static_cast<uint16_t>(out.buttons | pulses_.front().buttons);
    out.left_trigger = std::max(out.left_trigger, pulses_.front().left_trigger);
    out.right_trigger = std::max(out.right_trigger, pulses_.front().right_trigger);
    ++pulse_reads_;
  }
  if (ui_mode_ != wos::hooks::GameUiMode::kGameplay) {
    PruneUiLatchesLocked(now_ms);
    for (LatchedPill& l : ui_latches_) {
      if (l.remaining_gap_reads > 0 || now_ms < l.gap_until_ms) {
        if (l.remaining_gap_reads > 0) {
          --l.remaining_gap_reads;
        }
        continue;
      }
      out.buttons = static_cast<uint16_t>(out.buttons | l.button);
      out.left_trigger = std::max(out.left_trigger, l.left_trigger);
      out.right_trigger = std::max(out.right_trigger, l.right_trigger);
      if (l.remaining_press_reads > 0) {
        --l.remaining_press_reads;
      }
      if (l.reads_emitted == 0) {
        l.release_at_ms = std::max(l.release_at_ms, now_ms + l.min_hold_ms);
      }
      ++l.reads_emitted;
    }
    return out;
  }
  auto apply_control = [&](std::string_view id) {
    const Control* c = layout_.Find(id);
    if (!c) {
      return;
    }
    if (c->kind == ControlKind::kLeftTrigger) {
      out.left_trigger = 255;
      return;
    }
    if (c->kind == ControlKind::kRightTrigger) {
      out.right_trigger = 255;
      return;
    }
    out.buttons = static_cast<uint16_t>(out.buttons | c->button);
  };
  for (const auto& [id, count] : presses_) {
    if (count <= 0) {
      continue;
    }
    ++press_reads_[id];
    apply_control(id);
  }
  for (const auto& [pid, a] : active_) {
    (void)pid;
    if (a.swing_boost_active) {
      // Boost is the Jump/Boost control (GAMEPAD_X / A). Never synthesize kLeftThumb here:
      // L3 is Suit Switch, so sliding Swing up/down while swinging toggled the suit.
      out.buttons = static_cast<uint16_t>(out.buttons | kA);
      break;
    }
  }
  std::erase_if(gameplay_latches_, [](const GameplayLatch& l) {
    return l.remaining_reads <= 0;
  });
  for (GameplayLatch& l : gameplay_latches_) {
    apply_control(l.id);
    if (l.remaining_reads > 0) {
      --l.remaining_reads;
    }
  }
  const float dz = std::clamp(stick_deadzone_, 0.01f, 0.90f);
  const bool comp = deadzone_compensate_;
  const StickCurve curve = stick_curve_;
  auto left_axis_pair = [&](float dx_in, float dy_in, int16_t& ox, int16_t& oy) {
    const float mag = Length(dx_in, dy_in);
    if (mag < dz) {
      ox = 0;
      oy = 0;
      return;
    }
    const float rescaled = std::clamp((mag - dz) / (1.0f - dz), 0.0f, 1.0f);
    const float curved = ApplyStickCurve(rescaled, curve);
    const float nx = (dx_in / mag) * curved;
    const float ny = (dy_in / mag) * curved;
    ox = ApplyGameDeadzonePrecomp(nx, comp);
    oy = ApplyGameDeadzonePrecomp(ny, comp);
  };
  left_axis_pair(sticks_[kLeftStick].dx, -sticks_[kLeftStick].dy, out.thumb_lx, out.thumb_ly);

  // Right Stick priority #1: active Right Stick QTE halo (ST[0/1/2/4/7]) — independent of camera!
  if (stick_by_control_.count("qte_rstick") != 0) {
    out.thumb_rx = ApplyGameDeadzonePrecomp(sticks_[kRightStick].dx, comp);
    out.thumb_ry = ApplyGameDeadzonePrecomp(-sticks_[kRightStick].dy, comp);
  } else if (cam_active_ || std::fabs(cam_pending_dx_) > 0.25f ||
             std::fabs(cam_pending_dy_) > 0.25f || std::fabs(cam_smooth_rx_) > 0.01f ||
             std::fabs(cam_smooth_ry_) > 0.01f) {
    // True native Android camera drag: DPI-normalized drain with instant direction reversal,
    // crisp ~6ms active smoothing, instant zero on release (zero drift), and +-7000 pre-comp!
    const float dt_ms =
        (cam_last_read_ms_ == 0 || now_ms <= cam_last_read_ms_)
            ? 16.0f
            : std::clamp(static_cast<float>(now_ms - cam_last_read_ms_), 4.0f, 50.0f);
    cam_last_read_ms_ = now_ms;
    float target_rx = 0.0f;
    float target_ry = 0.0f;
    if (guest_snapshot_.is_locked_on) {
      if (std::fabs(cam_pending_dx_) > 1.0f) {
        target_rx = std::copysign(1.0f, cam_pending_dx_);
        cam_pending_dx_ = std::copysign(std::max(0.0f, std::fabs(cam_pending_dx_) - dt_ms),
                                        cam_pending_dx_);
      } else {
        cam_pending_dx_ = 0.0f;
      }
      target_ry = 0.0f;
    } else {
      const float pdx = cam_pending_dx_;
      const float pdy = cam_pending_dy_;
      const float mag = Length(pdx, pdy);
      if (mag > 0.25f) {
        const float full_step_dp = 14.0f;
        const float take = std::min(mag, full_step_dp * (dt_ms / 16.0f));
        const float frac = std::clamp(take / std::max(1.0f, full_step_dp * (dt_ms / 16.0f)), 0.0f, 1.0f);
        target_rx = (pdx / mag) * frac;
        target_ry = -(pdy / mag) * frac;
        cam_pending_dx_ -= (pdx / mag) * take;
        cam_pending_dy_ -= (pdy / mag) * take;
        if (std::fabs(cam_pending_dx_) < 0.25f) cam_pending_dx_ = 0.0f;
        if (std::fabs(cam_pending_dy_) < 0.25f) cam_pending_dy_ = 0.0f;
      }
    }
    if (cam_smooth_rx_ * target_rx < 0.0f) cam_smooth_rx_ = 0.0f;
    if (cam_smooth_ry_ * target_ry < 0.0f) cam_smooth_ry_ = 0.0f;
    const float blend = cam_active_ ? (1.0f - std::exp(-dt_ms / 3.5f)) : 1.0f;
    cam_smooth_rx_ += (target_rx - cam_smooth_rx_) * blend;
    cam_smooth_ry_ += (target_ry - cam_smooth_ry_) * blend;
    if (!cam_active_ && std::fabs(cam_pending_dx_) < 0.25f && std::fabs(cam_smooth_rx_) < 0.015f) {
      cam_smooth_rx_ = 0.0f;
    }
    if (!cam_active_ && std::fabs(cam_pending_dy_) < 0.25f && std::fabs(cam_smooth_ry_) < 0.015f) {
      cam_smooth_ry_ = 0.0f;
    }
    out.thumb_rx = ApplyGameDeadzonePrecomp(cam_smooth_rx_, comp);
    out.thumb_ry = ApplyGameDeadzonePrecomp(cam_smooth_ry_, comp);
  }
  if (auto_sprint_ && ui_mode_ == wos::hooks::GameUiMode::kGameplay &&
      !smart_resolver_.ShouldSuppressAutoSprint(BuildSmartInputsLocked(now_ms), last_smart_ctx_)) {
    const float lx = sticks_[kLeftStick].dx;
    const float ly = sticks_[kLeftStick].dy;
    if (lx * lx + ly * ly >= 0.86f * 0.86f) {
      out.buttons = static_cast<uint16_t>(out.buttons | kLeftShoulder);
    }
  }
  return out;
}

DrawList ControlState::SnapshotAt(int64_t now_ms) const {
  std::lock_guard lock(mutex_);
  DrawList list;
  list.ui_mode = ui_mode_;
  const GameplayContext ctx = ActiveGameplayContextLocked();
  list.gameplay_context = ctx;
  list.modality = modality_;
  list.stick_mode = stick_mode_;
  const SmartContextInputs smart_in = BuildSmartInputsLocked(now_ms);
  const SmartContext smart_ctx = smart_resolver_.Resolve(smart_in);
  last_smart_ctx_ = smart_ctx;
  list.smart_context = smart_ctx;
  list.icon_theme = icon_theme_;
  list.use_symbiote_icons = smart_resolver_.ResolveUseSymbioteIcons(smart_in);
  list.is_black_suit =
      suit_override_.has_value() ? *suit_override_ : guest_snapshot_.is_black_suit;
  list.is_carrying_prop = guest_snapshot_.is_carrying_prop;
  list.is_locked_on = guest_snapshot_.is_locked_on;
  list.is_swinging = guest_snapshot_.is_swinging || (ctx == GameplayContext::kAirborne);
  list.spider_sense_active = guest_snapshot_.spider_sense_active;
  list.special_open = special_open_ && special_wheel_enabled_;
  list.special_hover_sector = special_hover_sector_;
  // Special wheel availability follows the ACTUAL active suit (not the cosmetic icon theme),
  // so all 3 Red or all 3 Black specials stay reachable even with a locked icon theme.
  for (int i = 0; i < 3; ++i) {
    list.special_slots_unlocked[i] = smart_resolver_.IsSpecialSlotUnlocked(
        i, list.is_black_suit, guest_snapshot_.abilities);
  }
  list.allies_open = allies_open_;
  list.can_summon = guest_snapshot_.can_summon;
  list.ally_active = guest_snapshot_.ally_active;
  list.qte_active = guest_snapshot_.qte_active || (ctx == GameplayContext::kQte);
  list.qte_is_dual_chord = guest_snapshot_.qte_is_dual_chord;
  list.qte_is_dual_stick = guest_snapshot_.qte_is_dual_stick;
  list.qte_is_alternating = guest_snapshot_.qte_is_alternating;
  list.qte_is_mash = guest_snapshot_.qte_is_mash;
  list.qte_x_rejected = guest_snapshot_.qte_x_rejected;
  list.qte_chord_button_enabled = qte_chord_button_;
  list.qte_assist_highlight = qte_assist_highlight_;
  list.qte_prompt_count = guest_snapshot_.qte_prompt_count;
  for (int i = 0; i < 4; ++i) {
    list.qte_prompts[i] = guest_snapshot_.qte_prompts[i];
  }
  list.qte_button_id =
      guest_snapshot_.qte_button_id >= 0 ? guest_snapshot_.qte_button_id : wos::hooks::guest_addrs::kGameBtnX;
  const std::string_view qte_target_id = QteControlIdForButtonId(list.qte_button_id);
  list.qte_in_cutscene =
      guest_snapshot_.qte_in_cutscene ||
      (preview_context_.has_value() && *preview_context_ == GameplayContext::kQte);
  list.qte_label = (guest_snapshot_.qte_label && guest_snapshot_.qte_label[0] != '\0')
                       ? std::string_view(guest_snapshot_.qte_label)
                       : QteDefaultLabelForButtonId(list.qte_button_id);
  list.story_choice_active =
      guest_snapshot_.story_choice_active || (ctx == GameplayContext::kStory);
  list.story_selected_black = guest_snapshot_.rvb_selected_black;
  list.story_confirmed = guest_snapshot_.rvb_confirmed;
  // Populate Dual QTE chord bridge & temporary RS/D-Pad/LS-rotate halos when active.
  if (list.qte_active && list.qte_is_dual_chord && list.qte_prompt_count >= 2) {
    (void)ComputeDualQteGeometryLocked(list.qte_p0_nx, list.qte_p0_ny, list.qte_p1_nx,
                                       list.qte_p1_ny, list.qte_bridge_nx, list.qte_bridge_ny,
                                       list.qte_bridge_nr);
  }
  if (list.qte_active) {
    for (uint8_t i = 0; i < list.qte_prompt_count && i < 4; ++i) {
      const auto& qp = list.qte_prompts[i];
      if (qp.btn_id == wos::hooks::guest_addrs::kGameBtnRS) {
        list.rs_halo_active = true;
        list.rs_halo_nx = layout_.left_handed ? 0.20f : 0.80f;
        list.rs_halo_ny = 0.66f;
        list.rs_halo_nr = 0.135f;
        list.rs_qte_anim = qp.anim_id;
        list.rs_pressed = (stick_by_control_.count("qte_rstick") != 0);
        const float r_px = list.rs_halo_nr * std::min(width_, height_);
        list.rs_knob_dx = sticks_[kRightStick].dx * r_px;
        list.rs_knob_dy = sticks_[kRightStick].dy * r_px;
      } else if (qp.btn_id == wos::hooks::guest_addrs::kGameBtnLS &&
                 IsStickRotateAnim(qp.anim_id)) {
        list.ls_qte_rotate_active = true;
        list.ls_qte_anim = qp.anim_id;
      } else if (qp.btn_id == wos::hooks::guest_addrs::kGameBtnDPad ||
                 qp.btn_id == wos::hooks::guest_addrs::kGameBtnDPadAlias) {
        list.dpad_qte_active = true;
        list.dpad_qte_anim = qp.anim_id;
        list.dpad_qte_nx = 0.50f;
        list.dpad_qte_ny = 0.72f;
      }
    }
  }
  if (physical_controller_connected_) {
    // Controller mode: no touch QTE prompt, wheel, drawer, choice ring, tutorial/prompt icon or
    // cutscene reveal HUD may even be present in the snapshot, not merely skipped by draw loops.
    list.special_open = false;
    list.allies_open = false;
    list.qte_active = false;
    list.qte_in_cutscene = false;
    list.story_choice_active = false;
    list.qte_label = {};
    list.spider_sense_active = false;
    list.cutscene_hud_visible = false;
    list.cutscene_hud_alpha = 0.0f;
    list.idle_hidden = false;
  }
  list.width = width_;
  list.height = height_;
  list.opacity = layout_.opacity;
  list.labels = layout_.labels;
  list.scale = layout_.scale;

  // Smart idle dimming during calm traversal (wakes instantly on touch, combat, or editor).
  if (idle_dimming_ && !editing_layout_ && ctx == GameplayContext::kDefault &&
      active_.empty() && presses_.empty() && !list.qte_active &&
      now_ms - last_gameplay_action_ms_ > kIdleDimDelayMs) {
    const float t = std::min(1.0f, static_cast<float>(now_ms - last_gameplay_action_ms_ - kIdleDimDelayMs) / 900.0f);
    list.idle_dim = 1.0f - 0.35f * t;
  } else {
    list.idle_dim = 1.0f;
  }

  // Idle auto-hide (default 7s, 0 = OFF): fades gameplay touch controls to 0.0 over 350 ms.
  // Never hides during QTE, story choice, editor, held finger, camera drag, radial/allies, or menus.
  const bool can_auto_hide = auto_hide_seconds_ > 0 && !physical_controller_connected_ &&
                             ui_mode_ == wos::hooks::GameUiMode::kGameplay &&
                             !editing_layout_ && !list.qte_active && !list.story_choice_active &&
                             !special_open_ && !allies_open_ && active_.empty() &&
                             presses_.empty() && !cam_active_ && !minimap_pending_;
  if (can_auto_hide) {
    const int64_t hide_ms = static_cast<int64_t>(auto_hide_seconds_) * 1000LL;
    const int64_t idle_ms = now_ms - last_gameplay_action_ms_;
    if (idle_ms >= hide_ms) {
      const float fade = std::clamp(static_cast<float>(idle_ms - hide_ms) / 350.0f, 0.0f, 1.0f);
      list.auto_hide_alpha = 1.0f - fade;
      list.idle_hidden = (list.auto_hide_alpha <= 0.001f);
    } else {
      list.auto_hide_alpha = 1.0f;
      list.idle_hidden = false;
    }
  } else {
    list.auto_hide_alpha = 1.0f;
    list.idle_hidden = false;
  }

  if (ui_mode_ == wos::hooks::GameUiMode::kCutscene &&
      !wos::hooks::IsMoviePlaying(guest_snapshot_) && cutscene_skip_pressed_ms_ != 0 &&
      (now_ms - cutscene_skip_pressed_ms_) >= 1000) {
    if (!cutscene_force_gameplay_override_) {
      ReportDiag("touch: non-movie Skip stayed in cutscene >=1s -> forcing gameplay controls");
    }
    cutscene_force_gameplay_override_ = true;
    ui_mode_ = wos::hooks::GameUiMode::kGameplay;
    cutscene_controls_until_ms_ = 0;
  }
  PruneUiLatchesLocked(now_ms);
  const bool pills_active = PillsActiveLocked();
  list.ui_pills = pills_active ? BuildUiPillsLocked(now_ms) : std::vector<UiPill>{};
  for (UiPill& p : list.ui_pills) {
    bool is_pressed = presses_.count(p.id) != 0;
    if (!is_pressed) {
      for (const LatchedPill& l : ui_latches_) {
        if (l.id == p.id && l.remaining_gap_reads <= 0 && now_ms >= l.gap_until_ms &&
            (l.pointer_held || l.remaining_press_reads > 0 || now_ms < l.release_at_ms)) {
          is_pressed = true;
          break;
        }
      }
    }
    p.pressed = is_pressed;
    p.press_flash = ComputeFlashLocked(p.id, is_pressed, now_ms);
  }
  if (pills_active && ui_mode_ == wos::hooks::GameUiMode::kCutscene &&
      now_ms < cutscene_controls_until_ms_) {
    list.cutscene_hud_visible = true;
    const int64_t remaining = cutscene_controls_until_ms_ - now_ms;
    list.cutscene_hud_alpha =
        remaining < 600 ? std::clamp(static_cast<float>(remaining) / 600.0f, 0.0f, 1.0f) : 1.0f;
  }
  if (GameplayItemsActiveLocked()) {
    for (const Control& c : layout_.controls) {
      if (!IsControlVisibleInContextLocked(c, ctx)) {
        // Editor preview tabs (Default / Airborne / Wall / QTE / Story) MUST match exact live
        // context visibility — never dump hidden/other-context controls on top of Default or QTE!
        continue;
      }
      DrawItem item;
      item.control = &c;
      item.x = c.x * width_;
      item.y = c.y * height_;
      item.radius = HitRadius(c);
      item.pressed = presses_.count(c.id) != 0;
      item.opacity = c.opacity * (c.visible ? 1.0f : 0.28f);
      if (list.qte_active && !list.qte_in_cutscene) {
        bool matched_qte = false;
        for (uint8_t qi = 0; qi < list.qte_prompt_count && qi < 4; ++qi) {
          const auto& qp = list.qte_prompts[qi];
          if (GameBtnIdToControlId(qp.btn_id) == c.id) {
            matched_qte = true;
            item.is_qte_target = true;
            item.qte_anim_id = qp.anim_id;
            item.qte_x_rejected = qp.x_rejected;
            item.qte_is_mash = list.qte_is_mash;
            item.qte_is_chord_member = list.qte_is_dual_chord;
            item.qte_is_alternating = list.qte_is_alternating && (qi == qte_alt_active_idx_);
            item.qte_is_finisher = qp.is_finisher;
            item.qte_label = (qp.label && qp.label[0] != '\0') ? std::string_view(qp.label)
                                                               : list.qte_label;
            item.opacity = 1.0f;
            break;
          }
        }
        if (!matched_qte && !qte_target_id.empty() && c.id == qte_target_id) {
          matched_qte = true;
          item.is_qte_target = true;
          item.qte_is_mash = list.qte_is_mash;
          item.qte_x_rejected = list.qte_x_rejected;
          item.qte_label = list.qte_label;
          item.opacity = 1.0f;
        }
        if (!matched_qte) {
          item.opacity *= 0.85f;
        }
      }
      {
        const SmartButtonMeta sm = smart_resolver_.DescribeButton(c.id, smart_ctx, smart_in);
        item.show_hold_ring = sm.show_hold_ring;
        item.hold_tiers = sm.hold_tiers;
        item.pulse_ready = sm.pulse_ready;
        item.dual_suit_ring = sm.dual_suit_ring;
        item.morph_badge = sm.badge;
      }
      item.is_primary =
          (ctx == GameplayContext::kAirborne ? c.id == "swing" : c.id == "attack");
      item.is_prompt = (c.id == "talk");
      item.icon_name = DynamicIconForControlLocked(c, ctx);
      if (!item.pressed) {
        for (const GameplayLatch& l : gameplay_latches_) {
          if (l.id == c.id && l.remaining_reads > 0) {
            item.pressed = true;
            break;
          }
        }
      }
      if (c.id == "swing" || c.id == "sense") {
        const int64_t threshold = (c.id == "swing") ? kSwingHoldThresholdMs : kSenseHoldThresholdMs;
        for (const auto& [pid, a] : active_) {
          (void)pid;
          if (a.control == c.id) {
            const int64_t held = std::max<int64_t>(0, now_ms - a.down_ms);
            item.hold_progress = std::clamp(static_cast<float>(held) / static_cast<float>(threshold), 0.0f, 1.0f);
            item.active = held >= threshold;
            break;
          }
        }
      }
      if (c.id == "special" && special_open_) {
        item.active = true;
      }
      if (c.id == "allies" && (allies_open_ || guest_snapshot_.ally_active)) {
        item.active = true;
      }
      if (c.id == "sense" && guest_snapshot_.is_locked_on) {
        item.active = true;
      }
      if (c.id == "swing" && guest_snapshot_.is_swinging) {
        item.active = true;
      }
      if (c.IsStick()) {
        const StickValue v = sticks_[static_cast<size_t>(StickIndex(c))];
        item.knob_dx = v.dx * item.radius;
        item.knob_dy = v.dy * item.radius;
        item.pressed = stick_by_control_.count(c.id) != 0;
        item.floating = c.floating && stick_mode_ != StickMode::kFixed;
        item.stick_visible = editing_layout_ || item.pressed || stick_mode_ != StickMode::kAuto;
        if (stick_mode_ == StickMode::kFaint && !item.pressed && !editing_layout_) {
          item.opacity *= 0.42f;
        }
        if (const auto active = stick_by_control_.find(c.id); active != stick_by_control_.end()) {
          if (const auto finger = active_.find(static_cast<uint32_t>(active->second));
              finger != active_.end()) {
            item.x = finger->second.center_x;
            item.y = finger->second.center_y;
          }
        }
      }
      item.press_flash = ComputeFlashLocked(c.id, item.pressed, now_ms);
      list.items.push_back(item);
    }
  }
  return list;
}

bool ControlState::HasActiveAnimation(int64_t now_ms) const {
  std::lock_guard lock(mutex_);
  if (ui_mode_ == wos::hooks::GameUiMode::kCutscene && now_ms < cutscene_controls_until_ms_) {
    return true;
  }
  if (!active_.empty() || !ui_active_.empty() || !presses_.empty()) {
    return true;
  }
  for (const auto& [id, ts] : last_press_ms_) {
    (void)id;
    if (now_ms >= ts && now_ms - ts < kPressFlashMs) {
      return true;
    }
  }
  if (auto_hide_seconds_ > 0 && ui_mode_ == wos::hooks::GameUiMode::kGameplay &&
      !editing_layout_ && active_.empty() && presses_.empty()) {
    const int64_t hide_ms = static_cast<int64_t>(auto_hide_seconds_) * 1000LL;
    const int64_t idle_ms = now_ms - last_gameplay_action_ms_;
    if (idle_ms >= hide_ms && idle_ms <= hide_ms + 450) {
      return true;
    }
  }
  return false;
}

void ControlState::PushUndo() {
  std::lock_guard lock(mutex_);
  if (undo_stack_.size() >= kMaxUndoDepth) {
    undo_stack_.erase(undo_stack_.begin());
  }
  undo_stack_.push_back(layout_);
}

bool ControlState::Undo() {
  std::lock_guard lock(mutex_);
  if (undo_stack_.empty()) {
    return false;
  }
  layout_ = std::move(undo_stack_.back());
  undo_stack_.pop_back();
  return true;
}

bool ControlState::CanUndo() const {
  std::lock_guard lock(mutex_);
  return !undo_stack_.empty();
}

void ControlState::MoveControl(std::string_view id, float x, float y) {
  std::lock_guard lock(mutex_);
  if (Control* c = layout_.Find(id)) {
    const float nx = snap_grid_ ? SnapCoord(x, 0.015f) : x;
    const float ny = snap_grid_ ? SnapCoord(y, 0.020f) : y;
    c->x = std::clamp(nx, 0.03f, 0.97f);
    c->y = std::clamp(ny, 0.05f, 0.95f);
  }
}

void ControlState::ScaleControl(std::string_view id, float radius) {
  std::lock_guard lock(mutex_);
  if (Control* c = layout_.Find(id)) {
    c->radius = std::clamp(radius, 0.02f, 0.35f);
  }
}

void ControlState::SetControlOpacity(std::string_view id, float opacity) {
  std::lock_guard lock(mutex_);
  if (Control* c = layout_.Find(id)) {
    c->opacity = std::clamp(opacity, 0.20f, 1.0f);
  }
}

void ControlState::SetControlVisible(std::string_view id, bool visible) {
  std::lock_guard lock(mutex_);
  if (Control* c = layout_.Find(id)) {
    c->visible = visible;
  }
}

void ControlState::ResetControl(std::string_view id) {
  std::lock_guard lock(mutex_);
  const Layout fresh = DefaultLayout();
  if (const Control* src = fresh.Find(id)) {
    if (Control* dst = layout_.Find(id)) {
      *dst = *src;
    }
  }
}

void ControlState::ResetAllControls() {
  std::lock_guard lock(mutex_);
  layout_ = DefaultLayout();
}

void ControlState::MirrorActiveLayout() {
  std::lock_guard lock(mutex_);
  MirrorLayout(layout_);
}

namespace {
HudWidgetLayout* FindHudWidgetMutable(Layout& layout, std::string_view id) noexcept {
  if (id == "hud_minimap") return &layout.hud_minimap;
  if (id == "hud_health") return &layout.hud_health;
  if (id == "hud_boss_bar") return &layout.hud_boss_bar;
  if (id == "hud_fps") return &layout.hud_fps;
  return nullptr;
}
}  // namespace

void ControlState::MoveHudWidget(std::string_view id, float x, float y) {
  std::lock_guard lock(mutex_);
  if (HudWidgetLayout* hw = FindHudWidgetMutable(layout_, id)) {
    const float nx = snap_grid_ ? SnapCoord(x, 0.015f) : x;
    const float ny = snap_grid_ ? SnapCoord(y, 0.020f) : y;
    const float max_x = (id == "hud_health") ? 0.795f : 0.95f;
    const float max_y = (id == "hud_health") ? 0.870f : 0.95f;
    hw->x = std::clamp(nx, 0.05f, max_x);
    hw->y = std::clamp(ny, 0.05f, max_y);
  }
}

void ControlState::ScaleHudWidget(std::string_view id, float scale) {
  std::lock_guard lock(mutex_);
  if (HudWidgetLayout* hw = FindHudWidgetMutable(layout_, id)) {
    hw->scale = std::clamp(scale, 0.60f, 1.50f);
  }
}

void ControlState::ResetHudWidget(std::string_view id) {
  std::lock_guard lock(mutex_);
  const Layout fresh = DefaultLayout();
  if (id == "hud_minimap") {
    layout_.hud_minimap = fresh.hud_minimap;
  } else if (id == "hud_health") {
    layout_.hud_health = fresh.hud_health;
  } else if (id == "hud_boss_bar") {
    layout_.hud_boss_bar = fresh.hud_boss_bar;
  } else if (id == "hud_fps") {
    layout_.hud_fps = fresh.hud_fps;
  }
}

void ControlState::TriggerBackAction(int64_t now_ms) {
  std::lock_guard lock(mutex_);
  if (physical_controller_connected_) {
    return;
  }
  if (ui_mode_ == wos::hooks::GameUiMode::kGameplay) {
    last_gameplay_action_ms_ = now_ms;
    QueuePulseLocked(kStart, 120, now_ms, 2);
  } else if (ui_mode_ == wos::hooks::GameUiMode::kMenu) {
    QueuePulseLocked(kB, 120, now_ms, 2);
  }
}

ControlState& Controls() {
  // Constructed on first use, which is from the app's Init on the main thread, and never
  // destroyed before the process exits: the driver and the listener may still hold a reference.
  static ControlState* const state = new ControlState();
  return *state;
}

}  // namespace wos::touch
