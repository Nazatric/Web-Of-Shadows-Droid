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

// An axis event only counts as live input when it is a clear stick move / trigger pull, not tiny
// sensor noise or stick drift. SDL3 stick axes use -32768..32767; triggers rest near negative full
// scale in SDL3 (or zero in SDL2-style mappings) and rise when pressed.
constexpr int32_t kLiveAxisThreshold = 16000;
constexpr int32_t kLiveTriggerThreshold = 8000;

bool IsSignificantAxisMotion(const SDL_GamepadAxisEvent& event) {
  const int32_t value = event.value;
  switch (static_cast<SDL_GamepadAxis>(event.axis)) {
    case SDL_GAMEPAD_AXIS_LEFTX:
    case SDL_GAMEPAD_AXIS_LEFTY:
    case SDL_GAMEPAD_AXIS_RIGHTX:
    case SDL_GAMEPAD_AXIS_RIGHTY:
      return value >= kLiveAxisThreshold || value <= -kLiveAxisThreshold;
    case SDL_GAMEPAD_AXIS_LEFT_TRIGGER:
    case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER:
      return value >= kLiveTriggerThreshold;
    default:
      return false;
  }
}

using SdlHasGamepadFn = bool (*)(void);
using SdlGetGamepadsFn = SDL_JoystickID* (*)(int*);
using SdlFreeFn = void (*)(void*);
using SdlAddEventWatchFn = bool (*)(SDL_EventFilter, void*);
using SdlRemoveEventWatchFn = void (*)(SDL_EventFilter, void*);
using SdlGetGamepadTypeForIDFn = SDL_GamepadType (*)(SDL_JoystickID);
using SdlGetGamepadNameForIDFn = const char* (*)(SDL_JoystickID);
using SdlGetGamepadVendorForIDFn = Uint16 (*)(SDL_JoystickID);
using SdlGetGamepadProductForIDFn = Uint16 (*)(SDL_JoystickID);
using SdlIsGamepadFn = bool (*)(SDL_JoystickID);
using SdlIsJoystickVirtualFn = bool (*)(SDL_JoystickID);
using SdlOpenGamepadFn = SDL_Gamepad* (*)(SDL_JoystickID);
using SdlCloseGamepadFn = void (*)(SDL_Gamepad*);

struct SdlMonitor {
  SdlHasGamepadFn has_gamepad = nullptr;
  SdlGetGamepadsFn get_gamepads = nullptr;
  SdlFreeFn free_memory = nullptr;
  SdlAddEventWatchFn add_watch = nullptr;
  SdlRemoveEventWatchFn remove_watch = nullptr;
  SdlGetGamepadTypeForIDFn get_type = nullptr;
  SdlGetGamepadNameForIDFn get_name = nullptr;
  SdlGetGamepadVendorForIDFn get_vendor = nullptr;
  SdlGetGamepadProductForIDFn get_product = nullptr;
  SdlIsGamepadFn is_gamepad = nullptr;
  SdlIsJoystickVirtualFn is_virtual = nullptr;
  SdlOpenGamepadFn open_gamepad = nullptr;
  SdlCloseGamepadFn close_gamepad = nullptr;
};

std::mutex g_mutex;
std::mutex g_lifecycle_mutex;
std::mutex g_publish_mutex;
SdlMonitor g_sdl;
std::vector<SDL_JoystickID> g_gamepads;
bool g_started = false;
bool g_watch_installed = false;
std::atomic<bool> g_active{false};
std::atomic<bool> g_loose_controller_active{false};
std::atomic<bool> g_controller_active{false};
std::atomic<int32_t> g_controller_sdl_type{0};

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

ControllerPromptSet PromptSetForGamepadType(SDL_GamepadType type) {
  // The renderer only ships the game's native Xbox 360 prompt set plus our generated Touch
  // replacement sheets; no PlayStation/DualSense prompt sheet exists yet. Keep the native Xbox 360
  // fallback for every pad (including PS3/PS4/PS5) rather than claiming PlayStation prompts.
  (void)type;
  return ControllerPromptSet::kXbox360;
}

void ResolveSdlSymbols() {
  // On Android, libSDL3.so loaded by rexhid-sdl3 / rexui-sdl3 may reside in a local linker
  // namespace instead of RTLD_DEFAULT. Prefer an already-loaded libSDL3.so handle and fall back
  // to RTLD_DEFAULT so we always resolve SDL3's real symbols.
  void* sdl_handle = dlopen("libSDL3.so", RTLD_NOLOAD | RTLD_LAZY);
  if (sdl_handle == nullptr) {
    sdl_handle = RTLD_DEFAULT;
  }
  const auto load = [sdl_handle](const char* name) -> void* {
    void* sym = dlsym(sdl_handle, name);
    if (sym == nullptr && sdl_handle != RTLD_DEFAULT) {
      sym = dlsym(RTLD_DEFAULT, name);
    }
    return sym;
  };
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
  g_sdl.get_vendor =
      reinterpret_cast<SdlGetGamepadVendorForIDFn>(load("SDL_GetGamepadVendorForID"));
  g_sdl.get_product =
      reinterpret_cast<SdlGetGamepadProductForIDFn>(load("SDL_GetGamepadProductForID"));
  g_sdl.is_gamepad =
      reinterpret_cast<SdlIsGamepadFn>(load("SDL_IsGamepad"));
  g_sdl.is_virtual =
      reinterpret_cast<SdlIsJoystickVirtualFn>(load("SDL_IsJoystickVirtual"));
  g_sdl.open_gamepad =
      reinterpret_cast<SdlOpenGamepadFn>(load("SDL_OpenGamepad"));
  g_sdl.close_gamepad =
      reinterpret_cast<SdlCloseGamepadFn>(load("SDL_CloseGamepad"));
}

bool IsRejectedDeviceName(const char* name) {
  if (name == nullptr) {
    return false;
  }
  std::string lowered;
  for (const char* c = name; *c != '\0'; ++c) {
    lowered += static_cast<char>((*c >= 'A' && *c <= 'Z') ? (*c - 'A' + 'a') : *c);
  }
  // The virtual touch HID driver names itself "touch"; Android sensors/accelerometers and generic
  // virtual pads must never masquerade as a physical controller.
  return lowered == "touch" || lowered.find("virtual") != std::string::npos ||
         lowered.find("touch") != std::string::npos ||
         lowered.find("sensor") != std::string::npos ||
         lowered.find("accelerometer") != std::string::npos ||
         lowered.find("gyroscope") != std::string::npos;
}

bool IsVirtualJoystick(SDL_JoystickID id) {
  SdlIsJoystickVirtualFn is_virtual = nullptr;
  SdlGetGamepadNameForIDFn get_name = nullptr;
  {
    std::lock_guard lock(g_mutex);
    is_virtual = g_sdl.is_virtual;
    get_name = g_sdl.get_name;
  }
  if (is_virtual != nullptr && is_virtual(id)) {
    return true;
  }
  if (get_name != nullptr) {
    return IsRejectedDeviceName(get_name(id));
  }
  return false;
}

bool IsVerifiedPhysicalGamepad(SDL_JoystickID id) {
  SdlIsGamepadFn is_gamepad = nullptr;
  SdlOpenGamepadFn open_gamepad = nullptr;
  SdlCloseGamepadFn close_gamepad = nullptr;
  {
    std::lock_guard lock(g_mutex);
    is_gamepad = g_sdl.is_gamepad;
    open_gamepad = g_sdl.open_gamepad;
    close_gamepad = g_sdl.close_gamepad;
  }
  if (is_gamepad != nullptr) {
    if (!is_gamepad(id)) {
      return false;
    }
  } else if (open_gamepad != nullptr) {
    // Fallback for an SDL build without SDL_IsGamepad: only an instance SDL can open as a gamepad
    // qualifies.
    SDL_Gamepad* const pad = open_gamepad(id);
    if (pad == nullptr) {
      return false;
    }
    if (close_gamepad != nullptr) {
      close_gamepad(pad);
    }
  }
  return !IsVirtualJoystick(id);
}

bool InsertGamepadLocked(SDL_JoystickID id) {
  std::lock_guard lock(g_mutex);
  const auto it = std::lower_bound(g_gamepads.begin(), g_gamepads.end(), id);
  if (it != g_gamepads.end() && *it == id) {
    return false;
  }
  g_gamepads.insert(it, id);
  return true;
}

void PublishState() {
  std::lock_guard publish_lock(g_publish_mutex);
  SdlGetGamepadTypeForIDFn get_type = nullptr;
  SdlGetGamepadNameForIDFn get_name = nullptr;
  SdlGetGamepadVendorForIDFn get_vendor = nullptr;
  SdlGetGamepadProductForIDFn get_product = nullptr;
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
    get_vendor = g_sdl.get_vendor;
    get_product = g_sdl.get_product;
  }
  if (count == 0) {
    if (g_loose_controller_active.load(std::memory_order_acquire)) {
      g_controller_active.store(true, std::memory_order_release);
      g_controller_sdl_type.store(0, std::memory_order_release);
      Controls().SetPhysicalControllerConnected(true, "Android controller bridge",
                                                "Android gamepad",
                                                ControllerPromptSet::kXbox360, 0, 0, 0);
      return;
    }
    g_controller_active.store(false, std::memory_order_release);
    g_controller_sdl_type.store(0, std::memory_order_release);
    Controls().SetPhysicalControllerConnected(false);
    return;
  }
  const SDL_GamepadType type = get_type ? get_type(first) : SDL_GAMEPAD_TYPE_UNKNOWN;
  const char* const raw_name = get_name ? get_name(first) : nullptr;
  const uint16_t vendor_id = get_vendor ? static_cast<uint16_t>(get_vendor(first)) : 0u;
  const uint16_t product_id = get_product ? static_cast<uint16_t>(get_product(first)) : 0u;
  std::string name = (raw_name != nullptr && raw_name[0] != '\0') ? raw_name : "gamepad";
  if (count > 1) {
    name += " (+";
    name += std::to_string(count - 1);
    name += " more)";
  }
  const ControllerPromptSet prompt_set = PromptSetForGamepadType(type);
  g_controller_active.store(true, std::memory_order_release);
  g_controller_sdl_type.store(static_cast<int32_t>(type), std::memory_order_release);
  Controls().SetPhysicalControllerConnected(true, name, GamepadTypeLabel(type), prompt_set,
                                            static_cast<int32_t>(type), vendor_id, product_id);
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
    if (!IsVerifiedPhysicalGamepad(id)) {
      return true;
    }
    if (InsertGamepadLocked(id)) {
      PublishState();
    }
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
  } else if (event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
    // Live fallback for controllers whose ADDED event was missed (hotplug while backgrounded,
    // driver quirk) and for virtual pads that claim to be gamepads: only verified physical pads
    // count, and only when the monitor has not already tracked them.
    const SDL_JoystickID id = event->gbutton.which;
    if (event->gbutton.down && IsVerifiedPhysicalGamepad(id) && InsertGamepadLocked(id)) {
      PublishState();
    }
  } else if (event->type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
    const SDL_JoystickID id = event->gaxis.which;
    if (IsSignificantAxisMotion(event->gaxis) && IsVerifiedPhysicalGamepad(id) &&
        InsertGamepadLocked(id)) {
      PublishState();
    }
  } else if (event->type == SDL_EVENT_JOYSTICK_ADDED ||
             event->type == SDL_EVENT_JOYSTICK_REMOVED ||
             event->type == SDL_EVENT_DID_ENTER_FOREGROUND ||
             event->type == SDL_EVENT_WINDOW_RESTORED ||
             event->type == SDL_EVENT_WINDOW_SHOWN) {
    // Re-enumerate on joystick hotplug or foreground resume (covers controllers opened after boot
    // or mapped by SDL3 after the event watch was installed).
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

void SyncPhysicalControllerMonitor() {
#if defined(WOS_HAVE_SDL3_CONTROLLER_MONITOR)
  if (!g_active.load(std::memory_order_acquire)) {
    return;
  }
  bool need_symbols = false;
  bool need_watch = false;
  {
    std::lock_guard lock(g_mutex);
    need_symbols = (g_sdl.get_gamepads == nullptr || g_sdl.add_watch == nullptr);
    need_watch = !g_watch_installed;
  }
  if (need_symbols) {
    ResolveSdlSymbols();
  }
  if (need_watch) {
    SdlAddEventWatchFn add_watch = nullptr;
    {
      std::lock_guard lock(g_mutex);
      add_watch = g_sdl.add_watch;
    }
    if (add_watch != nullptr && add_watch(&SdlControllerEventWatch, nullptr)) {
      std::lock_guard lock(g_mutex);
      g_watch_installed = true;
    }
  }
  SyncFromSdl();
#endif
}

void SetLooseGamepadConnected(bool connected) {
#if defined(WOS_HAVE_SDL3_CONTROLLER_MONITOR)
  const bool prev = g_loose_controller_active.exchange(connected, std::memory_order_acq_rel);
  if (prev != connected) {
    PublishState();
  }
#else
  (void)connected;
#endif
}

bool IsPhysicalControllerActive() noexcept {
#if defined(WOS_HAVE_SDL3_CONTROLLER_MONITOR)
  return g_controller_active.load(std::memory_order_acquire);
#else
  return false;
#endif
}

PhysicalControllerSdlType ActivePhysicalControllerType() noexcept {
#if defined(WOS_HAVE_SDL3_CONTROLLER_MONITOR)
  return static_cast<PhysicalControllerSdlType>(
      g_controller_sdl_type.load(std::memory_order_acquire));
#else
  return 0;
#endif
}

}  // namespace wos::touch
