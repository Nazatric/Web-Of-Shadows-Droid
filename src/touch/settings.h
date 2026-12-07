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
  REX_SETTING(rex::f64, camera_sensitivity, 1.0, "Right stick camera drag sensitivity",
              rex::Range{0.40, 2.50});
  REX_SETTING(bool, auto_sprint, true,
              "Auto-sprint (hold LB) when pushing left stick to outer rim");
  REX_SETTING(bool, labels, true, "Draw the action icons on the touch controls");
  REX_SETTING(std::string, layout, "",
              "Touch control layout as JSON, empty for the default; the overlay's editor writes it");
  REX_SETTING(bool, edit_mode, false, "Touch layout editor open", rex::kNoSave);
};

/** The one owner. Valid from the app's construction on. */
TouchSettings& Settings();

}  // namespace wos::touch
