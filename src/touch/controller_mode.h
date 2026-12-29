// Detects real physical gamepads through SDL3's gamepad subsystem (not the virtual "touch" HID
// driver, Android sensors, or non-gamepad joysticks) and drives the automatic touch-off mode.

#pragma once

#include <cstdint>
#include <string_view>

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

/** True for virtual touch pads, phone sensors, and non-gamepad HID names (never real pads). */
bool IsRejectedControllerDeviceName(std::string_view name) noexcept;

/** True for rejected device names OR known dummy OEM virtual VID/PID pairs (e.g. uinput-xiaomi). */
bool IsRejectedControllerDevice(std::string_view name, uint16_t vendor_id,
                                uint16_t product_id) noexcept;

/** Installs the SDL3 event watch, syncs gamepads already connected at boot, and publishes state. */
void StartPhysicalControllerMonitor();

/** Removes the SDL3 event watch. Does not change the last published state. */
void StopPhysicalControllerMonitor();

/** Re-enumerates SDL3 gamepads (safe to call periodically when no controller is tracked yet). */
void SyncPhysicalControllerMonitor();

/** Reports a physical gamepad enumerated directly via Android InputManager. */
void SetAndroidGamepadConnected(bool connected, std::string_view name = {}, uint16_t vendor_id = 0,
                                uint16_t product_id = 0);

/** Reports activity from the Android JNI loose-gamepad bridge so SDL3 polls keep it active. */
void SetLooseGamepadConnected(bool connected);

/** Single thread-safe source of truth: true while a real physical gamepad is connected/active. */
bool IsPhysicalControllerActive() noexcept;

/** SDL_GamepadType of the active physical controller (unknown/0 when none is active). */
PhysicalControllerSdlType ActivePhysicalControllerType() noexcept;

}  // namespace wos::touch
