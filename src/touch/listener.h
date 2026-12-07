// Window events to touch state. Registered with the UI system by the app in OnInit; the SDK's
// SDL3 driver emits a TouchEvent for every finger down, move, up and cancel, with the window size
// in physical pixels known from the resize events.

#pragma once

#include <rex/input_keys.h>
#include <rex/ui/ui_event.h>

#include "touch/controls.h"
#include "touch/state.h"

namespace wos::touch {

class TouchListener final : public rex::ui::IUIEventListener {
 public:
  void OnUIEvent(const rex::ui::UIEvent& event) override;
  void OnInputEvent(rex::InputEvent& event) override;

 private:
  wos::touch::ControlState& controls_ = wos::touch::Controls();
};

}  // namespace wos::touch
