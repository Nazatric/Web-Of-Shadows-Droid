// Detects real physical gamepads through SDL3's gamepad subsystem (not the virtual "touch" HID
// driver, Android sensors, or non-gamepad joysticks) and drives the automatic touch-off mode.

#pragma once

namespace wos::touch {

/** Installs the SDL3 event watch, syncs gamepads already connected at boot, and publishes state. */
void StartPhysicalControllerMonitor();

/** Removes the SDL3 event watch. Does not change the last published state. */
void StopPhysicalControllerMonitor();

}  // namespace wos::touch
