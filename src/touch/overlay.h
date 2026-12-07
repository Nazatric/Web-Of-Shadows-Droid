// The touch controls overlay: draws touch controls and contextual UI pills over the game, keeps
// presentation/guest aspect synced for unstretched Hor+ ultrawide fullscreen, and hosts the native
// Video & Touch Options hub whenever the player opens the in-game Options menu.

#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include <rex/ui/ui_event.h>
#include <rex/ui/ui_system.h>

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

  bool Draw(ImGuiIO& io) override;
  bool NeedsContinuousPaint() const override;
  bool WantsExclusiveInput() const override { return false; }

 private:
  enum class HubTab : uint8_t {
    kVideo = 0,
    kGame = 1,
    kTouch = 2,
  };

  explicit TouchOverlay(rex::ui::IUISystem& ui) : ui_(&ui) {}

  void ApplyTouchSettings();
  void SyncAspectSettings(bool movie_playing);
  void DrawFpsHud(const ImGuiIO& io);
  void DrawControls(ImGuiIO& io, const DrawList& list);
  void DrawContextUi(ImGuiIO& io, const DrawList& list);
  void DrawOptionsHub(ImGuiIO& io, bool in_options_menu);
  void DrawVideoTab(int& row_cursor, int nav_delta_x, bool nav_confirm, bool is_focused);
  void DrawGameTab(int& row_cursor, int nav_delta_x, bool nav_confirm, bool is_focused);
  void DrawTouchTab(int& row_cursor, int nav_delta_x, bool nav_confirm, bool is_focused);
  void DrawEditor(ImGuiIO& io, const DrawList& list);
  void DrawEditorBar(ImGuiIO& io);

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
  wos::touch::Atlas atlas_;  // the Kenney sprite texture, made on the first frame that draws
  std::string applied_layout_;
  bool layout_initialized_ = false;
  bool quick_options_open_ = false;
  bool size_logged_ = false;  // the window size is logged once, the first frame it is known

  // Cached last synced aspect policy so CVars & guest .rdata aren't rewritten every frame.
  bool aspect_initialized_ = false;
  bool last_letterbox_ = true;
  std::string last_present_aspect_;

  bool was_in_options_ = false;
  bool options_collapsed_ = false;
  bool restart_needed_ = false;
  HubTab active_tab_ = HubTab::kVideo;
  int selected_row_ = 0;
  int row_count_ = 1;
  uint16_t prev_nav_mask_ = 0;
  int64_t next_nav_repeat_ms_ = 0;
  uint16_t held_nav_mask_ = 0;

  std::string selected_;  // control under the editor's size slider
  std::string dragging_;  // control being moved
  float drag_origin_x_ = 0.0f;
  float drag_origin_y_ = 0.0f;
};

}  // namespace wos::touch
