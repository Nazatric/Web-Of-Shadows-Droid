#include "touch/listener.h"

#include <rex/logging/log_category.h>

#include "hooks/game_state_model.h"
#include "touch/controls.h"
#include "wos/loose_gamepad.h"

namespace wos::touch {

namespace {

bool IsPointerType(rex::ui::UIEvent::Type type) { return type == rex::ui::UIEvent::Type::kTouch; }

}  // namespace

void TouchListener::OnUIEvent(const rex::ui::UIEvent& event) {
  using Type = rex::ui::UIEvent::Type;
  if (IsPointerType(event.GetType())) {
    if (controls_.PhysicalControllerConnected()) {
      return;  // Physical controller mode disables all touchscreen input.
    }
    const auto& touch = static_cast<const rex::ui::TouchEvent&>(event);
    switch (touch.GetAction()) {
      case rex::ui::TouchEvent::Action::kDown:
        controls_.PointerDown(touch.GetPointerID(), touch.GetX(), touch.GetY());
        break;
      case rex::ui::TouchEvent::Action::kMove:
        controls_.PointerMove(touch.GetPointerID(), touch.GetX(), touch.GetY());
        break;
      case rex::ui::TouchEvent::Action::kUp:
      case rex::ui::TouchEvent::Action::kCancel:
        controls_.PointerUp(touch.GetPointerID());
        break;
    }
    return;
  }
  // Fingers that leave with the window must not stay pressed.
  switch (event.GetType()) {
    case Type::kFocus:
    case Type::kMinimized:
    case Type::kClosing:
      controls_.ReleaseAll();
      wos::hid_bridge::LooseGamepad().ReleaseAll();
      if (event.GetType() != Type::kClosing && !controls_.PhysicalControllerConnected() &&
          controls_.UiMode() == wos::hooks::GameUiMode::kGameplay) {
        controls_.PulseButton(kStart, 120);
      }
      break;
    default:
      break;
  }
}

void TouchListener::OnInputEvent(rex::InputEvent& event) {
  switch (event.type) {
    // The UI system sends its resize InputEvent to the input system alone, never to the UI
    // listeners; the window size reaches the controls from the overlay's Draw, which reads it from
    // the UI system every frame. This stays for a driver that does route it here.
    case rex::InputEvent::Type::kResize:
      if (event.width > 0 && event.height > 0) {
        controls_.SetWindowSize(static_cast<float>(event.width), static_cast<float>(event.height));
      }
      break;
    case rex::InputEvent::Type::kFocusLost:
      controls_.ReleaseAll();
      wos::hid_bridge::LooseGamepad().ReleaseAll();
      if (!controls_.PhysicalControllerConnected() &&
          controls_.UiMode() == wos::hooks::GameUiMode::kGameplay) {
        controls_.PulseButton(kStart, 120);
      }
      break;
    default:
      break;
  }
}

}  // namespace wos::touch
