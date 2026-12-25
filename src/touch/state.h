// Pointer events in, Xbox 360 pad state out. The UI thread calls the Pointer* functions with pixel
// coordinates; the title thread calls Read. A mutex separates the two, so Read never blocks for long
// and the UI thread never waits on the game.

#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "hooks/game_state_model.h"
#include "touch/layout.h"

namespace wos::touch {

/** Which input the player reached for last: shapes the glyphs and wording of the contextual UI. */
enum class InputModality : uint8_t {
  kTouch = 0,
  kController = 1,
};

/** Native button-prompt family selected for the connected physical controller. */
enum class ControllerPromptSet : uint8_t {
  kXbox360 = 0,
  // Reserved for a future native PlayStation sheet; the renderer currently ships only Xbox 360
  // originals + generated Touch replacement sheets, so controller_mode selects kXbox360 for PS pads.
  kPlayStation = 1,
};

struct PadState {
  uint16_t buttons = 0;
  uint8_t left_trigger = 0;
  uint8_t right_trigger = 0;
  int16_t thumb_lx = 0;
  int16_t thumb_ly = 0;
  int16_t thumb_rx = 0;
  int16_t thumb_ry = 0;
};

/** Contextual pill button rendered in non-gameplay states (Start Screen, Menu, Cutscene). */
struct UiPill {
  std::string id;
  std::string label;
  std::string icon;
  uint16_t button = 0;
  uint8_t left_trigger = 0;
  uint8_t right_trigger = 0;
  float nx = 0.0f;  // Normalized center x [0, 1]
  float ny = 0.0f;  // Normalized center y [0, 1]
  float nw = 0.0f;  // Normalized width [0, 1]
  float nh = 0.0f;  // Normalized height [0, 1]
  bool pressed = false;
  bool is_dpad = false;
  float press_flash = 0.0f;  // 0..1 active glow & bounce decay after press/release
};

/** What the overlay draws: every control in pixels with its live state. */
struct DrawItem {
  const Control* control = nullptr;
  float x = 0.0f;
  float y = 0.0f;
  float radius = 0.0f;
  bool pressed = false;
  bool active = false;        /**< Latched/sustained state (Web Swing attached, Sense active, etc.). */
  float press_flash = 0.0f;   // 0..1 active glow & bounce decay after press/release
  float hold_progress = 0.0f; /**< 0..1 ring progress for timed holds (swing/sense/ally). */
  float opacity = 1.0f;       /**< Effective opacity multiplier (per-button * context/idle). */
  float knob_dx = 0.0f;       /**< Stick: knob offset from the center, in pixels. */
  float knob_dy = 0.0f;
  bool floating = false;      /**< Stick: x and y are where the finger landed. */
  bool stick_visible = true;  /**< Respects StickMode::kAuto (hidden until touched). */
  bool is_primary = false;    /**< Draws crimson/symbiote accent arc plate. */
  bool is_prompt = false;     /**< Draws warm amber contextual prompt plate. */
  bool is_qte_target = false; /**< Live gameplay QTE spotlight: full opacity, pulsing halo & badge. */
  std::string_view qte_label; /**< Action badge shown on is_qte_target (e.g. "WEB-ZIP", "WEB SHOT"). */
  std::string_view icon_name; /**< Dynamic context/suit icon name in wos_touch_atlas. */
};

struct DrawList {
  std::vector<DrawItem> items;
  std::vector<UiPill> ui_pills;
  wos::hooks::GameUiMode ui_mode = wos::hooks::GameUiMode::kGameplay;
  GameplayContext gameplay_context = GameplayContext::kDefault;
  InputModality modality = InputModality::kTouch;
  StickMode stick_mode = StickMode::kAuto;
  bool is_black_suit = false;
  bool is_carrying_prop = false;
  bool is_locked_on = false;
  bool is_swinging = false;
  bool spider_sense_active = false;
  bool special_open = false;
  int special_hover_sector = -1;  // 0 = Attack (LB+X), 1 = Strike (LB+Y), 2 = Shot/Grab (LB+B)
  bool allies_open = false;
  bool can_summon = false;
  bool ally_active = false;
  bool qte_active = false;
  bool qte_in_cutscene = false;  // True when an interactive QTE overrides cs=1/1 (e.g. save civilians).
  int32_t qte_button_id = -1;
  std::string_view qte_label;
  bool story_choice_active = false;
  float idle_dim = 1.0f;
  float auto_hide_alpha = 1.0f;  // 1.0 = visible, fades to 0.0 after auto_hide_seconds idle.
  bool idle_hidden = false;
  bool cutscene_hud_visible = false;
  float cutscene_hud_alpha = 0.0f;
  float width = 0.0f;   /**< The window size the items are in. */
  float height = 0.0f;
  float opacity = 0.85f;
  bool labels = false;
  float scale = 1.0f;
};

class ControlState {
 public:
  // Stick travel below this fraction of the radius reads as zero.
  static constexpr float kStickDeadzone = 0.18f;
  static constexpr int64_t kCutsceneRevealMs = 3000;
  static constexpr int64_t kPressFlashMs = 190;

  static int64_t NowMs();

  void SetLayout(const Layout& layout);
  Layout GetLayout() const;

  /** Enables or disables the pad. While disabled Read returns a neutral state. */
  void SetEnabled(bool enabled);

  /**
   * Anti-lockout gate: when true (e.g. kStartScreen, kMenu, kCutscene, or Port Options),
   * contextual menu/skip touch pills stay active even if gameplay touch controls are toggled OFF.
   */
  void SetUiTouchAllowed(bool allowed);
  bool UiTouchAllowed() const;

  /** Temporarily pauses pad output & pointer presses while dragging controls in the layout editor. */
  void SetEditingLayout(bool editing);

  /**
   * Hides all virtual touch controls and pills (visuals + hitboxes) when our native Port Options
   * menu is open, touch is disabled, or a boot/loading curtain is active.
   */
  void SetOverlayHidden(bool hidden);

  /**
   * Mirrors Settings().auto_hide: when true, hides combat-only controls on kMenu while keeping
   * menu navigation touch controls visible and clickable.
   */
  void SetAutoHideInMenus(bool auto_hide);

  /** Legacy pill-row visibility gate (prefer SetOverlayHidden). */
  void SetUiPillsVisible(bool visible);

  /**
   * When an interactive Options UI owns navigation (e.g. Main Menu OPTIONS or Quick Options),
   * ReadAt() suppresses navigation inputs to the guest while ReadUiNavPad() exposes them to UI.
   */
  void SetOptionsNavActive(bool active, bool consume_guest_nav);
  PadState ReadUiNavPad(int64_t now_ms = NowMs()) const;

  /** Normalized ImGui panel bounds [x0, y0, x1, y1] that consume taps instead of forwarding to game UI. */
  void SetUiBlockerRect(float nx0, float ny0, float nx1, float ny1);

  void SetStickDeadzone(float deadzone);
  float GetStickDeadzone() const;

  void SetCameraSensitivity(float sensitivity);
  float GetCameraSensitivity() const;

  void SetAutoSprint(bool enabled);
  bool GetAutoSprint() const;

  void SetStickMode(StickMode mode);
  StickMode GetStickMode() const;

  void SetInvertCameraY(bool invert);
  bool GetInvertCameraY() const;

  void SetIdleDimming(bool enabled);
  void SetAutoHideSeconds(int32_t seconds);
  int32_t GetAutoHideSeconds() const;
  void SetSwingBoostAssist(bool enabled);
  void SetHapticsEnabled(bool enabled);
  void SetHapticCallback(std::function<void(int)> cb);

  void SetPreviewContext(std::optional<GameplayContext> ctx);
  std::optional<GameplayContext> GetPreviewContext() const;

  /** Trigger or inspect expanded radial special wheel / allies drawer (also callable by tests). */
  void SetSpecialWheelOpen(bool open);
  void SetAlliesOpen(bool open);
  void SetContextSuitOverride(std::optional<bool> black_suit);
  void SetSnapGrid(bool snap);
  bool GetSnapGrid() const;

  /** Returns active GameplayContext derived from live GuestSnapshot (or editor preview override). */
  GameplayContext ActiveGameplayContext() const;
  bool IsControlActiveInContext(std::string_view id, GameplayContext ctx) const;

  /** Moves/scales/configures controls from the Customize Layout editor with Undo support. */
  void PushUndo();
  bool Undo();
  bool CanUndo() const;
  void MoveControl(std::string_view id, float x, float y);
  void ScaleControl(std::string_view id, float radius);
  void SetControlOpacity(std::string_view id, float opacity);
  void SetControlVisible(std::string_view id, bool visible);
  void ResetControl(std::string_view id);
  void ResetAllControls();
  void MirrorActiveLayout();
  void MoveHudWidget(std::string_view id, float x, float y);
  void ScaleHudWidget(std::string_view id, float scale);
  void ResetHudWidget(std::string_view id);
  /** Android Back / edge-swipe back handler: kGameplay -> Pause (Start), kMenu -> Back (B). */
  void TriggerBackAction(int64_t now_ms = NowMs());

  /** Updates active UI mode & guest UI snapshot from guest-memory observer. */
  void SetUiContext(wos::hooks::GameUiMode mode, const wos::hooks::GuestSnapshot& snapshot,
                    int64_t now_ms = NowMs());
  wos::hooks::GameUiMode UiMode() const;

  /** Records that the player just touched the screen (switch glyphs to touch prompts). */
  void NotifyTouchInput(int64_t now_ms = NowMs());
  /** Records that a physical controller reported input (switch glyphs to controller prompts). */
  void NotifyControllerInput(int64_t now_ms = NowMs());
  InputModality Modality() const;

  /**
   * Sets whether at least one real physical gamepad is currently connected. While connected,
   * touch controls (visuals, hitboxes and the virtual pad output) stay completely disabled and
   * touch pointers are ignored in every UI mode, regardless of InputModality. Disconnecting the
   * last controller restores touch controls and touch prompts immediately.
   */
  void SetPhysicalControllerConnected(
      bool connected, std::string_view controller_name = {},
      std::string_view controller_type = {},
      ControllerPromptSet prompt_set = ControllerPromptSet::kXbox360,
      int32_t sdl_gamepad_type = 0, uint16_t vendor_id = 0, uint16_t product_id = 0);
  bool PhysicalControllerConnected() const;
  ControllerPromptSet PhysicalControllerPromptSet() const;
  int32_t PhysicalControllerSdlType() const;
  /** [texmods] prompt decision: never Touch prompts while a physical controller is connected. */
  bool WantsTouchPrompts(bool in_menu_ui) const;

  /** The window size in physical pixels, which the pointer coordinates are in. */
  void SetWindowSize(float width, float height);

  // UI thread. x and y in physical pixels.
  void PointerDown(uint32_t pointer_id, float x, float y, int64_t now_ms = NowMs());
  void PointerMove(uint32_t pointer_id, float x, float y, int64_t now_ms = NowMs());
  void PointerUp(uint32_t pointer_id, int64_t now_ms = NowMs());
  /** Releases every pointer, for a window that lost focus or a surface that was destroyed. */
  void ReleaseAll();

  /** Queues a brief synthetic button pulse (or zero-button release gap). */
  void PulseButton(uint16_t button, int64_t duration_ms = 110, int64_t now_ms = NowMs());
  /** Queues D-pad navigation steps + optional kA confirm pulse. */
  void QueueMenuAction(const wos::hooks::MenuTapAction& action, int64_t now_ms = NowMs());

  /** The id of the control or UI pill a pointer is on, empty for none. UI thread. */
  std::string PointerTarget(uint32_t pointer_id) const;

  // Title thread.
  PadState Read() const { return ReadAt(NowMs()); }
  PadState ReadAt(int64_t now_ms) const;

  // UI thread, for the overlay.
  DrawList Snapshot() const { return SnapshotAt(NowMs()); }
  DrawList SnapshotAt(int64_t now_ms) const;
  bool HasActiveAnimation(int64_t now_ms = NowMs()) const;

  /** Controls editor mutation moved above. */

 private:
  struct Active {
    std::string control;
    bool stick = false;
    float center_x = 0.0f;
    float center_y = 0.0f;
    float radius = 0.0f;
    float down_x = 0.0f;
    float down_y = 0.0f;
    int64_t down_ms = 0;
    float max_travel_px = 0.0f;
    bool swing_boost_active = false;  // Sliding from Swing toward Boost latches LS alongside RT.
  };

  struct UiPointer {
    std::string pill_id;
    uint16_t pill_button = 0;
    uint8_t pill_lt = 0;
    uint8_t pill_rt = 0;
    float down_x = 0.0f;
    float down_y = 0.0f;
    float last_step_x = 0.0f;
    float last_step_y = 0.0f;
    bool swiped = false;
    bool blocked_by_overlay = false;
  };

  struct StickValue {
    float dx = 0.0f;
    float dy = 0.0f;
  };

  struct TimedPulse {
    uint16_t buttons = 0;
    uint8_t left_trigger = 0;
    uint8_t right_trigger = 0;
    int64_t duration_ms = 0;
    int min_reads = 1;
  };

  struct LatchedPill {
    std::string id;
    uint16_t button = 0;
    uint8_t left_trigger = 0;
    uint8_t right_trigger = 0;
    int64_t gap_until_ms = 0;
    int64_t release_at_ms = 0;
    int64_t min_hold_ms = 0;
    int remaining_gap_reads = 0;
    int remaining_press_reads = 1;
    int reads_emitted = 0;
    bool pointer_held = false;
  };

  struct GameplayLatch {
    std::string id;
    ControlKind kind = ControlKind::kButton;
    uint16_t button = 0;
    int remaining_reads = 1;
  };

  void ClearActiveTouchesLocked();
  void PumpPulsesLocked(int64_t now_ms) const;
  void PruneUiLatchesLocked(int64_t now_ms) const;
  void TriggerPillLatchLocked(std::string id, uint16_t button, uint8_t lt, uint8_t rt,
                              int64_t min_hold_ms, int64_t now_ms, int min_reads = 1);
  float ComputeFlashLocked(std::string_view id, bool pressed, int64_t now_ms) const;
  void QueuePulseLocked(uint16_t button, int64_t duration_ms, int64_t now_ms, int min_reads = 1,
                        uint8_t lt = 0, uint8_t rt = 0);
  PadState ComputeUiNavPadLocked(int64_t now_ms) const;
  std::vector<UiPill> BuildUiPillsLocked(int64_t now_ms) const;
  bool PillsActiveLocked() const;
  bool GameplayItemsActiveLocked() const;
  GameplayContext ActiveGameplayContextLocked() const;
  bool IsControlVisibleInContextLocked(const Control& c, GameplayContext ctx) const;
  std::string_view DynamicIconForControlLocked(const Control& c, GameplayContext ctx) const;
  void EmitHapticLocked(int ms) const;
  float HitRadius(const Control& c) const;
  const Control* HitTest(float x, float y) const;
  int SpecialSectorAtLocked(float x, float y) const;

  mutable std::mutex mutex_;
  Layout layout_ = DefaultLayout();
  std::vector<Layout> undo_stack_;
  float width_ = 0.0f;
  float height_ = 0.0f;
  bool enabled_ = true;
  bool physical_controller_connected_ = false;
  ControllerPromptSet physical_controller_prompt_set_ = ControllerPromptSet::kXbox360;
  int32_t physical_controller_sdl_type_ = 0;
  std::string physical_controller_name_;
  std::string physical_controller_type_;
  bool ui_touch_allowed_ = false;
  bool editing_layout_ = false;
  bool overlay_hidden_ = false;
  bool auto_hide_in_menus_ = true;
  /** The guest-UI pill row is on screen this frame; hidden rows are not hit-tested. */
  bool ui_pills_visible_ = true;
  bool options_nav_active_ = false;
  bool options_consume_guest_nav_ = false;
  bool auto_sprint_ = false;
  StickMode stick_mode_ = StickMode::kAuto;
  bool invert_camera_y_ = false;
  bool idle_dimming_ = true;
  int32_t auto_hide_seconds_ = 7;  // Default 7s idle auto-hide (0 = disabled).
  bool swing_boost_assist_ = true;
  bool haptics_enabled_ = true;
  bool snap_grid_ = true;
  std::function<void(int)> haptic_cb_;
  std::optional<GameplayContext> preview_context_;
  std::optional<bool> suit_override_;
  bool special_open_ = false;
  bool special_hold_mode_ = false;
  int special_hover_sector_ = -1;
  uint32_t special_pointer_id_ = UINT32_MAX;
  float special_last_x_ = 0.0f;
  float special_last_y_ = 0.0f;
  bool allies_open_ = false;
  int64_t last_gameplay_action_ms_ = 0;
  float stick_deadzone_ = kStickDeadzone;
  float camera_sensitivity_ = 1.0f;
  Zone ui_blocker_{};
  mutable wos::hooks::GameUiMode ui_mode_ = wos::hooks::GameUiMode::kGameplay;
  wos::hooks::GuestSnapshot guest_snapshot_{};
  InputModality modality_ = InputModality::kTouch;
  int64_t last_touch_ms_ = 0;
  int64_t last_controller_ms_ = 0;
  mutable int64_t cutscene_controls_until_ms_ = 0;
  int64_t cutscene_skip_pressed_ms_ = 0;
  mutable bool cutscene_force_gameplay_override_ = false;
  int64_t last_cam_tap_ms_ = 0;

  // Direct native screen-drag camera look (replaces virtual right joystick).
  bool cam_active_ = false;
  uint32_t cam_pointer_id_ = UINT32_MAX;
  float cam_down_x_ = 0.0f;
  float cam_down_y_ = 0.0f;
  int64_t cam_down_ms_ = 0;
  float cam_max_travel_px_ = 0.0f;
  float cam_prev_x_ = 0.0f;
  float cam_prev_y_ = 0.0f;
  float cam_cycle_accum_x_ = 0.0f;
  mutable float cam_pending_dx_ = 0.0f;
  mutable float cam_pending_dy_ = 0.0f;
  float cam_vel_x_ = 0.0f;
  float cam_vel_y_ = 0.0f;
  int64_t cam_last_move_ms_ = 0;

  // Minimap tap-to-pause tracker (bottom-left circular minimap -> kStart).
  bool minimap_pending_ = false;
  uint32_t minimap_pointer_id_ = UINT32_MAX;
  float minimap_down_x_ = 0.0f;
  float minimap_down_y_ = 0.0f;
  int64_t minimap_down_ms_ = 0;
  float minimap_max_travel_px_ = 0.0f;

  std::unordered_map<uint32_t, Active> active_;
  std::unordered_map<uint32_t, UiPointer> ui_active_;
  std::unordered_map<std::string, int> presses_;  // control/pill id -> pointers on it
  mutable std::unordered_map<std::string, int> press_reads_;
  mutable std::vector<GameplayLatch> gameplay_latches_;
  mutable std::vector<LatchedPill> ui_latches_;
  mutable std::unordered_map<std::string, int64_t> last_press_ms_;
  std::array<StickValue, 2> sticks_;              // [0] left, [1] right, unit circle
  std::unordered_map<std::string, int> stick_by_control_;

  mutable std::deque<TimedPulse> pulses_;
  mutable int64_t pulse_end_ms_ = 0;
  mutable int pulse_reads_ = 0;
};

}  // namespace wos::touch
