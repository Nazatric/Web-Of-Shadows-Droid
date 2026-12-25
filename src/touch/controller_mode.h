// Detects real physical gamepads through SDL3's gamepad subsystem (not the virtual "touch" HID
// driver, Android sensors, or non-gamepad joysticks) and drives the automatic touch-off mode.

#pragma once

#include <cstdint>

#if defined(__ANDROID__) && defined(__has_include)
#if __has_include(<SDL3/SDL_gamepad.h>)
#include <SDL3/SDL_gamepad.h>
#define WOS_CONTROLLER_MODE_HAS_SDL_GAMEPAD 1
#endif
#endif

namespace wos::touch {

#if defined(WOS_CONTROLLER_MODE_HAS_SDL_GAMEPAD)
using PhysicalControllerSdlType = SDL_GamepadType;
#else
using PhysicalControllerSdlType = int32_t;
#endif

/** Installs the SDL3 event watch, syncs gamepads already connected at boot, and publishes state. */
void StartPhysicalControllerMonitor();

/** Removes the SDL3 event watch. Does not change the last published state. */
void StopPhysicalControllerMonitor();

/** Re-enumerates SDL3 gamepads (safe to call periodically when no controller is tracked yet). */
void SyncPhysicalControllerMonitor();

/** Reports activity from the Android JNI loose-gamepad bridge so SDL3 polls keep it active. */
void SetLooseGamepadConnected(bool connected);

/** Single thread-safe source of truth: true while a real physical gamepad is connected/active. */
bool IsPhysicalControllerActive() noexcept;

/** SDL_GamepadType of the active physical controller (unknown/0 when none is active). */
PhysicalControllerSdlType ActivePhysicalControllerType() noexcept;

}  // namespace wos::touch
