// The touch.* settings. Registered by the app in OnConfigure, so the config file, the environment
// and the command line all apply to them.

#pragma once

#include <rex/setting.h>

#ifndef WOS_TOUCH_DEFAULT_ENABLED
#define WOS_TOUCH_DEFAULT_ENABLED 0
#endif

namespace wos::touch {

class TouchSettings final : public rex::SettingOwner {
 public:
  TouchSettings();

  REX_SETTING(bool, enabled, WOS_TOUCH_DEFAULT_ENABLED != 0, "Show the touch controls");
  REX_SETTING(bool, auto_hide, true,
              "Adapt touch controls to game state (Start Screen, Menu, Cutscene, Gameplay)");
  REX_SETTING(rex::f64, opacity, 0.78, "Touch control opacity", rex::Range{0.05, 1.0});
  REX_SETTING(rex::f64, scale, 1.0, "Touch control size multiplier", rex::Range{0.5, 2.5});
  REX_SETTING(rex::f64, deadzone, 0.18, "Thumbstick center deadzone", rex::Range{0.05, 0.40});
  REX_SETTING(rex::f64, camera_sensitivity, 1.0, "Touch camera swipe sensitivity",
              rex::Range{0.50, 4.00});
  REX_SETTING(bool, auto_sprint, true,
              "Auto-sprint (hold LB) when pushing left stick to outer rim");
  REX_SETTING(std::string, stick_mode, "auto",
              "Left stick visibility: auto (invisible until touch), faint, or fixed");
  REX_SETTING(bool, invert_camera_y, false, "Invert vertical camera swipe direction");
  REX_SETTING(bool, hud_relocate, true,
              "Relocate bottom HUD widgets out of thumb zones in Touch mode");
  REX_SETTING(bool, idle_dimming, true,
              "Gently dim secondary buttons during calm traversal");
  REX_SETTING(int32_t, auto_hide_seconds, 7,
              "Auto-hide idle gameplay touch controls after N seconds (0=OFF)",
              rex::Range{0, 60});
  REX_SETTING(bool, swing_boost_assist, true,
              "Slide from Swing toward Boost to trigger LS boost without releasing RT");
  REX_SETTING(bool, haptics, true,
              "Short haptic pulse on suit switch, web strike, and QTE hits");
  REX_SETTING(bool, left_handed, false, "Mirror gameplay touch layout for left-handed play");
  REX_SETTING(bool, snap_grid, true, "Snap buttons to a light grid in the Customize Layout editor");
  REX_SETTING(bool, labels, true, "Draw the action icons on the touch controls");
  REX_SETTING(std::string, layout, "",
              "Touch control layout as JSON, empty for the default; the overlay's editor writes it");
  REX_SETTING(bool, edit_mode, false, "Touch layout editor open", rex::kNoSave);
};

/** The one owner. Valid from the app's construction on. */
TouchSettings& Settings();

}  // namespace wos::touch
