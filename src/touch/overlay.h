// The touch controls overlay: draws touch controls and contextual UI pills over the game, keeps
// presentation/guest aspect synced for unstretched Hor+ ultrawide fullscreen, and hosts the port's
// own full-screen Options menu (PLAY … EXIT, see docs/RE_UI_SYSTEM.md §11) whenever the player opens
// the guest's Options page, the main menu's OPTIONS row, or the gameplay gear button.

#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include <rex/ui/ui_event.h>
#include <rex/ui/ui_system.h>

#include "hooks/game_state_model.h"
#include "hooks/pause_menu_data.h"
#include "touch/atlas.h"
#include "touch/controls.h"
#include "touch/state.h"

struct ImGuiIO;

namespace wos::touch {

/** Overlay name, which also names its ui.bind.<name> setting. */
inline constexpr std::string_view kOverlayName = "touch";

class TouchOverlay final : public rex::ui::DialogBase {
 public:
  static std::unique_ptr<rex::ui::IDialog> Create(rex::ui::IUISystem& ui);
  ~TouchOverlay() override;

  bool Draw(ImGuiIO& io) override;
  bool NeedsContinuousPaint() const override;
  bool WantsExclusiveInput() const override { return false; }

 private:
  /** Top-level tabs of the WoS-City-style native Pause Hub. */
  enum class PauseHubTab : uint8_t {
    kMap = 0,
    kSkills,
    kAllies,
    kStatus,
    kSettings,
    kGame,
    kCount,
  };

  /** Sidebar sections of the native Web of Shadows options menu, in on-screen order. */
  enum class MenuSection : uint8_t {
    kGame = 0,
    kSaves,
    kDisplay,
    kGraphics,
    kAudio,
    kControls,
    kTweaks,
    kMods,
    kExit,
    kCount,
  };

  /** Which column owns the D-pad: the section list or the row pane. */
  enum class MenuFocus : uint8_t {
    kSidebar = 0,
    kPane = 1,
  };

  explicit TouchOverlay(rex::ui::IUISystem& ui) : ui_(&ui) {}

  void ApplyTouchSettings();
  void SyncAspectSettings(bool movie_playing);
  void DrawFpsHud(const ImGuiIO& io);
  void DrawShaderPrewarmHud(const ImGuiIO& io);
  void DrawControls(ImGuiIO& io, const DrawList& list, bool behind_windows = false);
  void DrawContextUi(ImGuiIO& io, const DrawList& list);
  void DrawOptionsHub(ImGuiIO& io, bool in_options_menu);
  void DrawPauseHub(ImGuiIO& io, const wos::hooks::GuestSnapshot& snapshot);
  void ClosePauseHub(bool resume_game);
  void CloseOptionsMenu();
  /** True while B / Escape / the pad's right face button is held. */
  bool BackHeld() const;
  /** One-frame rising edge on Y, the pause menu's port-menu entry. */
  bool PadOptionsEntryPressed();
  /** Hands navigation back to the guest, holding it off until the closing press is released. */
  void ReleaseGuestNav();
  void DrawSectionBody(MenuSection section, int& row_cursor, int nav_delta_x, bool nav_confirm,
                       bool is_focused);
  void DrawGameSection(int& row_cursor, int nav_delta_x, bool nav_confirm, bool is_focused);
  void DrawSavesSection(int& row_cursor, int nav_delta_x, bool nav_confirm, bool is_focused);
  void DrawDisplaySection(int& row_cursor, int nav_delta_x, bool nav_confirm, bool is_focused);
  void DrawGraphicsSection(int& row_cursor, int nav_delta_x, bool nav_confirm, bool is_focused);
  void DrawAudioSection(int& row_cursor, int nav_delta_x, bool nav_confirm, bool is_focused);
  void DrawControlsSection(int& row_cursor, int nav_delta_x, bool nav_confirm, bool is_focused);
  void DrawTweaksSection(int& row_cursor, int nav_delta_x, bool nav_confirm, bool is_focused);
  void DrawModsSection(int& row_cursor, int nav_delta_x, bool nav_confirm, bool is_focused);
  void DrawExitSection(int& row_cursor, int nav_delta_x, bool nav_confirm, bool is_focused);
  void DrawEditor(ImGuiIO& io, const DrawList& list, bool show_demo_backdrop);
  void DrawEditorBar(ImGuiIO& io);
  void DrawSpecialWheel(ImDrawList& dl, const DrawList& list, float alpha);
  void DrawQtePrompt(ImDrawList& dl, const DrawList& list, float alpha);
  void DrawStoryChoice(ImDrawList& dl, const DrawList& list, float alpha);
  void DrawAlliesDrawer(ImDrawList& dl, const DrawList& list, float alpha);

  struct NavInput {
    int delta_y = 0;
    int delta_x = 0;
    int tab_delta = 0;
    bool confirm = false;
    bool back = false;
  };
  NavInput PollOptionsNav(const ImGuiIO& io);

  rex::ui::IUISystem* ui_;
  wos::touch::ControlState& controls_ = wos::touch::Controls();
  wos::touch::Atlas atlas_;      // Kenney sprite texture for untouched menu pills
  wos::touch::Atlas wos_atlas_;  // High-DPI vector Spider-Man gameplay atlas
  std::string applied_layout_;
  bool layout_initialized_ = false;
  bool size_logged_ = false;  // the window size is logged once, the first frame it is known

  // Cached last synced aspect policy so CVars & guest .rdata aren't rewritten every frame.
  bool aspect_initialized_ = false;
  bool last_letterbox_ = true;
  std::string last_present_aspect_;

  bool was_in_options_ = false;
  bool restart_needed_ = false;
  // Our menu's own open flag: the pause menu, the main menu row and the gear all set it, and Back
  // clears it. Nothing about the guest's pause tab opens the menu on its own.
  bool options_open_ = false;
  bool pause_hub_open_ = false;
  bool pause_dismissed_ = false;  // True after "Original pause menu" or Resume until unpause.
  bool pause_hub_was_open_ = false;
  int64_t pause_hub_last_seen_ms_ = 0;
  int64_t pause_data_last_poll_ms_ = 0;
  wos::hooks::PauseMenuSnapshot pause_data_{};
  PauseHubTab pause_hub_tab_ = PauseHubTab::kMap;
  float pause_nav_hi_pos_ = 0.0f;  // Animated top nav highlight tile index.
  float pause_list_hi_y_ = 0.0f;   // Animated left menu list highlight index.
  int pause_map_sel_ = 0;          // 0=Resume, 1=Show me, 2=Whole city, 3=Original pause
  int pause_map_selected_marker_ = -1;
  float pause_map_cam_x_ = 0.0f;
  float pause_map_cam_z_ = 0.0f;
  float pause_map_target_x_ = 0.0f;
  float pause_map_target_z_ = 0.0f;
  float pause_map_zoom_ = 1.0f;
  float pause_map_target_zoom_ = 1.0f;
  bool pause_map_dragging_ = false;
  bool pause_map_initialized_ = false;
  int pause_skill_suit_ = 0;       // 0=Red, 1=Black
  int pause_skill_cat_ = 0;        // SkillCategory index
  int pause_skill_sel_idx_ = -1;   // UpgradeMgr item index
  int pause_ally_sel_ = 0;
  int pause_game_sel_ = 0;
  int pause_game_confirm_ = 0;     // 0 none, 1 restart, 2 quit
  int64_t pause_game_confirm_deadline_ms_ = 0;
  bool pause_prev_x_down_ = false;
  bool pause_prev_start_down_ = false;
  bool pause_visible_prev_ = false;
  // Last frame the guest still wanted the menu up, so one-frame flag drops never flash the artwork.
  int64_t options_last_seen_ms_ = 0;
  int64_t recovery_pill_until_ms_ = 0;  // Tap-to-enable recovery pill when touch is OFF in gameplay.
  int64_t shader_prewarm_finished_ms_ = 0;  // Auto-hide timestamp after shader precompile finishes.
  int32_t last_pause_tab_ = -1;
  bool prev_entry_down_ = false;      // Y, the pause menu entry, for its rising edge
  bool swallow_until_release_ = false;  // the press that closed the menu must not reach the guest
  MenuSection active_section_ = MenuSection::kGame;
  MenuFocus focus_ = MenuFocus::kSidebar;
  bool section_changed_ = false;
  bool close_requested_ = false;
  int exit_confirm_ = 0;  // 0 none, 1 restart, 2 quit
  int64_t exit_confirm_deadline_ms_ = 0;
  int selected_row_ = 0;
  int row_count_ = 1;
  uint16_t prev_nav_mask_ = 0;
  int64_t next_nav_repeat_ms_ = 0;
  uint16_t held_nav_mask_ = 0;
  int64_t last_pointer_ms_ = 0;  // last frame the mouse/touch moved, for the legend bar

  std::string selected_;  // control under the editor's size slider
  std::string dragging_;  // control being moved
  float drag_origin_x_ = 0.0f;
  float drag_origin_y_ = 0.0f;
  bool editor_was_open_ = false;
  bool editor_global_mode_ = false;
  float editor_bar_x_ = -1.0f;  // Normalized center X; < 0 initializes to bottom-center.
  float editor_bar_y_ = -1.0f;  // Normalized top Y; < 0 initializes to bottom-center.
  bool editor_bar_dragging_ = false;
  float editor_bar_drag_ox_ = 0.0f;
  float editor_bar_drag_oy_ = 0.0f;
  Layout editor_backup_{};
  GameplayContext editor_preview_ctx_ = GameplayContext::kDefault;
};

}  // namespace wos::touch
