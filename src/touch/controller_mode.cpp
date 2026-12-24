#include "touch/controller_mode.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

#if defined(__ANDROID__) && defined(__has_include)
#if __has_include(<SDL3/SDL_events.h>) && __has_include(<SDL3/SDL_gamepad.h>)
#include <dlfcn.h>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_gamepad.h>
#define WOS_HAVE_SDL3_CONTROLLER_MONITOR 1
#endif
#endif

#include "touch/controls.h"

namespace wos::touch {

namespace {

#if defined(WOS_HAVE_SDL3_CONTROLLER_MONITOR)

using SdlHasGamepadFn = bool (*)(void);
using SdlGetGamepadsFn = SDL_JoystickID* (*)(int*);
using SdlFreeFn = void (*)(void*);
using SdlAddEventWatchFn = bool (*)(SDL_EventFilter, void*);
using SdlRemoveEventWatchFn = void (*)(SDL_EventFilter, void*);
using SdlGetGamepadTypeForIDFn = SDL_GamepadType (*)(SDL_JoystickID);
using SdlGetGamepadNameForIDFn = const char* (*)(SDL_JoystickID);
using SdlIsGamepadFn = bool (*)(SDL_JoystickID);
using SdlIsJoystickVirtualFn = bool (*)(SDL_JoystickID);

struct SdlMonitor {
  SdlHasGamepadFn has_gamepad = nullptr;
  SdlGetGamepadsFn get_gamepads = nullptr;
  SdlFreeFn free_memory = nullptr;
  SdlAddEventWatchFn add_watch = nullptr;
  SdlRemoveEventWatchFn remove_watch = nullptr;
  SdlGetGamepadTypeForIDFn get_type = nullptr;
  SdlGetGamepadNameForIDFn get_name = nullptr;
  SdlIsGamepadFn is_gamepad = nullptr;
  SdlIsJoystickVirtualFn is_virtual = nullptr;
};

std::mutex g_mutex;
std::mutex g_lifecycle_mutex;
SdlMonitor g_sdl;
std::vector<SDL_JoystickID> g_gamepads;
bool g_started = false;
bool g_watch_installed = false;
std::atomic<bool> g_active{false};

const char* GamepadTypeLabel(SDL_GamepadType type) {
  switch (type) {
    case SDL_GAMEPAD_TYPE_XBOX360:
      return "Xbox 360";
    case SDL_GAMEPAD_TYPE_XBOXONE:
      return "Xbox One";
    case SDL_GAMEPAD_TYPE_PS3:
      return "PlayStation 3";
    case SDL_GAMEPAD_TYPE_PS4:
      return "PlayStation 4";
    case SDL_GAMEPAD_TYPE_PS5:
      return "PlayStation 5";
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
      return "Nintendo Switch Pro";
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
      return "Nintendo Switch Joy-Con";
    case SDL_GAMEPAD_TYPE_STANDARD:
      return "Standard gamepad";
    default:
      return "Gamepad";
  }
}

void ResolveSdlSymbols() {
  const auto load = [](const char* name) { return dlsym(RTLD_DEFAULT, name); };
  std::lock_guard lock(g_mutex);
  g_sdl.has_gamepad =
      reinterpret_cast<SdlHasGamepadFn>(load("SDL_HasGamepad"));
  g_sdl.get_gamepads =
      reinterpret_cast<SdlGetGamepadsFn>(load("SDL_GetGamepads"));
  g_sdl.free_memory = reinterpret_cast<SdlFreeFn>(load("SDL_free"));
  g_sdl.add_watch =
      reinterpret_cast<SdlAddEventWatchFn>(load("SDL_AddEventWatch"));
  g_sdl.remove_watch =
      reinterpret_cast<SdlRemoveEventWatchFn>(load("SDL_RemoveEventWatch"));
  g_sdl.get_type =
      reinterpret_cast<SdlGetGamepadTypeForIDFn>(load("SDL_GetGamepadTypeForID"));
  g_sdl.get_name =
      reinterpret_cast<SdlGetGamepadNameForIDFn>(load("SDL_GetGamepadNameForID"));
  g_sdl.is_gamepad =
      reinterpret_cast<SdlIsGamepadFn>(load("SDL_IsGamepad"));
  g_sdl.is_virtual =
      reinterpret_cast<SdlIsJoystickVirtualFn>(load("SDL_IsJoystickVirtual"));
}

bool IsVirtualJoystick(SDL_JoystickID id) {
  SdlIsJoystickVirtualFn is_virtual = nullptr;
  SdlGetGamepadNameForIDFn get_name = nullptr;
  {
    std::lock_guard lock(g_mutex);
    is_virtual = g_sdl.is_virtual;
    get_name = g_sdl.get_name;
  }
  if (is_virtual != nullptr) {
    return is_virtual(id);
  }
  // Older SDL without SDL_IsJoystickVirtual: the touch HID driver's virtual pad names itself
  // "touch"; never let it masquerade as a physical controller.
  if (get_name != nullptr) {
    const char* const name = get_name(id);
    if (name != nullptr) {
      std::string lowered;
      for (const char* c = name; *c != '\0'; ++c) {
        lowered += static_cast<char>(
            (*c >= 'A' && *c <= 'Z') ? (*c - 'A' + 'a') : *c);
      }
      if (lowered == "touch" || lowered.find("virtual") != std::string::npos) {
        return true;
      }
    }
  }
  return false;
}

void PublishState() {
  SdlGetGamepadTypeForIDFn get_type = nullptr;
  SdlGetGamepadNameForIDFn get_name = nullptr;
  SDL_JoystickID first = 0;
  size_t count = 0;
  {
    std::lock_guard lock(g_mutex);
    count = g_gamepads.size();
    if (count > 0) {
      first = g_gamepads.front();
    }
    get_type = g_sdl.get_type;
    get_name = g_sdl.get_name;
  }
  if (count == 0) {
    Controls().SetPhysicalControllerConnected(false);
    return;
  }
  const SDL_GamepadType type = get_type ? get_type(first) : SDL_GAMEPAD_TYPE_UNKNOWN;
  const char* const name = get_name ? get_name(first) : nullptr;
  // Only the native Xbox 360 prompt sheet set exists in the renderer today. This is the hook
  // where SDL_GetGamepadType() can pick a console-specific sheet if more sets are added; for now
  // every gamepad falls back to the console's native Xbox 360 prompts (never Touch while plugged).
  std::string info = GamepadTypeLabel(type);
  if (name != nullptr && name[0] != '\0') {
    info += " \"";
    info += name;
    info += "\"";
  }
  if (count > 1) {
    info += " (+";
    info += std::to_string(count - 1);
    info += " more)";
  }
  Controls().SetPhysicalControllerConnected(true, info);
}

void SyncFromSdl() {
  SdlMonitor sdl;
  {
    std::lock_guard lock(g_mutex);
    sdl = g_sdl;
  }
  std::vector<SDL_JoystickID> ids;
  const bool has_gamepad = sdl.has_gamepad ? sdl.has_gamepad() : false;
  if (has_gamepad && sdl.get_gamepads != nullptr) {
    int count = 0;
    SDL_JoystickID* const list = sdl.get_gamepads(&count);
    if (list != nullptr) {
      for (int i = 0; i < count; ++i) {
        const SDL_JoystickID id = list[i];
        if (sdl.is_gamepad != nullptr && !sdl.is_gamepad(id)) {
          continue;
        }
        if (IsVirtualJoystick(id)) {
          continue;
        }
        ids.push_back(id);
      }
      if (sdl.free_memory != nullptr) {
        sdl.free_memory(list);
      } else {
        std::free(list);
      }
    }
  }
  std::sort(ids.begin(), ids.end());
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  {
    std::lock_guard lock(g_mutex);
    g_gamepads = std::move(ids);
  }
  PublishState();
}

bool SdlControllerEventWatch(void* /*userdata*/, SDL_Event* event) {
  if (event == nullptr || !g_active.load(std::memory_order_acquire)) {
    return true;
  }
  if (event->type == SDL_EVENT_GAMEPAD_ADDED) {
    const SDL_JoystickID id = event->gdevice.which;
    SdlIsGamepadFn is_gamepad = nullptr;
    {
      std::lock_guard lock(g_mutex);
      is_gamepad = g_sdl.is_gamepad;
    }
    if (is_gamepad != nullptr && !is_gamepad(id)) {
      return true;
    }
    if (IsVirtualJoystick(id)) {
      return true;
    }
    {
      std::lock_guard lock(g_mutex);
      const auto it = std::lower_bound(g_gamepads.begin(), g_gamepads.end(), id);
      if (it == g_gamepads.end() || *it != id) {
        g_gamepads.insert(it, id);
      }
    }
    PublishState();
  } else if (event->type == SDL_EVENT_GAMEPAD_REMOVED) {
    const SDL_JoystickID id = event->gdevice.which;
    bool removed = false;
    {
      std::lock_guard lock(g_mutex);
      const auto it = std::lower_bound(g_gamepads.begin(), g_gamepads.end(), id);
      if (it != g_gamepads.end() && *it == id) {
        g_gamepads.erase(it);
        removed = true;
      }
    }
    if (removed) {
      PublishState();
    }
  } else if (event->type == SDL_EVENT_DID_ENTER_FOREGROUND ||
             event->type == SDL_EVENT_WINDOW_RESTORED ||
             event->type == SDL_EVENT_WINDOW_SHOWN) {
    // A controller may have been plugged or unplugged while Android had the app backgrounded.
    SyncFromSdl();
  }
  return true;
}

#endif  // WOS_HAVE_SDL3_CONTROLLER_MONITOR

}  // namespace

void StartPhysicalControllerMonitor() {
#if defined(WOS_HAVE_SDL3_CONTROLLER_MONITOR)
  std::lock_guard lifecycle_lock(g_lifecycle_mutex);
  if (g_started) {
    return;
  }
  ResolveSdlSymbols();
  g_active.store(true, std::memory_order_release);
  SdlAddEventWatchFn add_watch = nullptr;
  {
    std::lock_guard lock(g_mutex);
    add_watch = g_sdl.add_watch;
  }
  const bool installed = add_watch != nullptr && add_watch(&SdlControllerEventWatch, nullptr);
  {
    std::lock_guard lock(g_mutex);
    g_watch_installed = installed;
  }
  g_started = true;
  SyncFromSdl();
#else
  // Host builds do not link SDL3; the Android app loads it and resolves the symbols at runtime.
#endif
}

void StopPhysicalControllerMonitor() {
#if defined(WOS_HAVE_SDL3_CONTROLLER_MONITOR)
  std::lock_guard lifecycle_lock(g_lifecycle_mutex);
  if (!g_started) {
    return;
  }
  g_active.store(false, std::memory_order_release);
  SdlRemoveEventWatchFn remove_watch = nullptr;
  bool installed = false;
  {
    std::lock_guard lock(g_mutex);
    remove_watch = g_sdl.remove_watch;
    installed = g_watch_installed;
    g_watch_installed = false;
    g_gamepads.clear();
  }
  if (installed && remove_watch != nullptr) {
    remove_watch(&SdlControllerEventWatch, nullptr);
  }
  g_started = false;
#endif
}

}  // namespace wos::touch
