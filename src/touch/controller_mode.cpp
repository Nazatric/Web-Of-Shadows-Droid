#include "touch/controller_mode.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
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
#include "touch/log.h"

namespace wos::touch {

bool IsRejectedControllerDeviceName(std::string_view name) noexcept {
  if (name.empty()) {
    return false;
  }
  while (!name.empty() && (name.front() == ' ' || name.front() == '\t')) {
    name.remove_prefix(1);
  }
  while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) {
    name.remove_suffix(1);
  }
  std::string lowered;
  lowered.reserve(name.size());
  for (const char ch : name) {
    lowered += static_cast<char>((ch >= 'A' && ch <= 'Z') ? (ch - 'A' + 'a') : ch);
  }
  // Reject only our own virtual touch/bridge drivers and known non-gamepad Android HID / OEM
  // internal uinput daemon devices. Never reject real controllers whose descriptor mentions
  // "touchpad" (e.g. DualShock 4 / DualSense Wireless Controller Touchpad) or generic OEM
  // gamepad labels containing "virtual" (e.g. GameSir G8 Virtual Gamepad).
  return lowered == "touch" || lowered == "touch controls" ||
         lowered == "android controller bridge" ||
         lowered.find("touchscreen") != std::string::npos ||
         lowered.find("touch screen") != std::string::npos ||
         lowered.find("accelerometer") != std::string::npos ||
         lowered.find("gyroscope") != std::string::npos ||
         lowered.find("magnetometer") != std::string::npos ||
         lowered.find("proximity") != std::string::npos ||
         lowered.find("light sensor") != std::string::npos ||
         lowered.find("fingerprint") != std::string::npos ||
         lowered.find("uinput-fpc") != std::string::npos ||
         lowered.find("uinput_fpc") != std::string::npos ||
         lowered.find("uinput-fp") != std::string::npos ||
         lowered.find("uinput-xiaomi") != std::string::npos ||
         lowered.find("uinput_xiaomi") != std::string::npos ||
         lowered.find("uinput-goodix") != std::string::npos ||
         lowered.find("uinput-gf") != std::string::npos ||
         lowered.find("uinput-silead") != std::string::npos ||
         lowered.find("uinput-chipone") != std::string::npos ||
         lowered.find("uinput-fortsense") != std::string::npos ||
         lowered.find("uinput-jiiov") != std::string::npos ||
         lowered.find("uinput-egis") != std::string::npos ||
         lowered.find("uinput-elan") != std::string::npos ||
         lowered.find("uinput-synaptics") != std::string::npos ||
         lowered.find("uinput-nav") != std::string::npos ||
         lowered.find("uinput-sar") != std::string::npos ||
         lowered.find("uinput-hall") != std::string::npos ||
         lowered.find("uinput-pen") != std::string::npos ||
         lowered.find("uinput-stylus") != std::string::npos ||
         lowered.find("uinput-folio") != std::string::npos ||
         lowered.find("uinput-vivo") != std::string::npos ||
         lowered.find("uinput-oppo") != std::string::npos ||
         lowered.find("uinput-realme") != std::string::npos ||
         lowered.find("uinput-oneplus") != std::string::npos ||
         lowered.find("uinput-huawei") != std::string::npos ||
         lowered.find("uinput-honor") != std::string::npos ||
         lowered.find("uinput-qti") != std::string::npos ||
         lowered.find("uinput-msm") != std::string::npos ||
         lowered.find("uinput-mtk") != std::string::npos ||
         lowered.find("uinput-thermal") != std::string::npos ||
         lowered.find("uinput-battery") != std::string::npos ||
         lowered.find("uinput-pwrkey") != std::string::npos ||
         lowered.find("uinput-volkey") != std::string::npos ||
         lowered.find("goodix_fp") != std::string::npos ||
         lowered.find("silead_fp") != std::string::npos ||
         lowered.find("fpc1020") != std::string::npos ||
         lowered.find("xiaomi_touch") != std::string::npos ||
         lowered.find("xiaomi-touch") != std::string::npos ||
         lowered.find("virtual keyboard") != std::string::npos ||
         lowered.find("virtual mouse") != std::string::npos;
}

bool IsRejectedControllerDevice(std::string_view name, uint16_t vendor_id,
                                uint16_t product_id) noexcept {
  // Known dummy OEM virtual uinput VID/PID pairs (verified on Xiaomi/Adreno 735 logs:
  // name='uinput-xiaomi' vid=0x0666 pid=0x0888 falsely reported as SOURCE_GAMEPAD).
  if (vendor_id == 0x0666u && product_id == 0x0888u) {
    return true;
  }
  return IsRejectedControllerDeviceName(name);
}

namespace {

#if defined(WOS_HAVE_SDL3_CONTROLLER_MONITOR)

// An axis event only counts as live input when it is a clear stick move / trigger pull, not tiny
// sensor noise or stick drift. SDL3 stick axes use -32768..32767; triggers rest near negative full
// scale in SDL3 (or zero in SDL2-style mappings) and rise when pressed.
constexpr int32_t kLiveAxisThreshold = 16000;
constexpr int32_t kLiveTriggerThreshold = 8000;
constexpr int kMinRawJoystickButtons = 4;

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
using SdlGetJoysticksFn = SDL_JoystickID* (*)(int*);
using SdlFreeFn = void (*)(void*);
using SdlAddEventWatchFn = bool (*)(SDL_EventFilter, void*);
using SdlRemoveEventWatchFn = void (*)(SDL_EventFilter, void*);
using SdlGetGamepadTypeForIDFn = SDL_GamepadType (*)(SDL_JoystickID);
using SdlGetGamepadNameForIDFn = const char* (*)(SDL_JoystickID);
using SdlGetGamepadVendorForIDFn = Uint16 (*)(SDL_JoystickID);
using SdlGetGamepadProductForIDFn = Uint16 (*)(SDL_JoystickID);
using SdlGetJoystickNameForIDFn = const char* (*)(SDL_JoystickID);
using SdlGetJoystickVendorForIDFn = Uint16 (*)(SDL_JoystickID);
using SdlGetJoystickProductForIDFn = Uint16 (*)(SDL_JoystickID);
using SdlGetJoystickTypeForIDFn = SDL_JoystickType (*)(SDL_JoystickID);
using SdlIsGamepadFn = bool (*)(SDL_JoystickID);
using SdlIsJoystickVirtualFn = bool (*)(SDL_JoystickID);
using SdlOpenGamepadFn = SDL_Gamepad* (*)(SDL_JoystickID);
using SdlCloseGamepadFn = void (*)(SDL_Gamepad*);
using SdlOpenJoystickFn = SDL_Joystick* (*)(SDL_JoystickID);
using SdlGetNumJoystickButtonsFn = int (*)(SDL_Joystick*);
using SdlCloseJoystickFn = void (*)(SDL_Joystick*);

struct SdlMonitor {
  SdlHasGamepadFn has_gamepad = nullptr;
  SdlGetGamepadsFn get_gamepads = nullptr;
  SdlGetJoysticksFn get_joysticks = nullptr;
  SdlFreeFn free_memory = nullptr;
  SdlAddEventWatchFn add_watch = nullptr;
  SdlRemoveEventWatchFn remove_watch = nullptr;
  SdlGetGamepadTypeForIDFn get_type = nullptr;
  SdlGetGamepadNameForIDFn get_name = nullptr;
  SdlGetGamepadVendorForIDFn get_vendor = nullptr;
  SdlGetGamepadProductForIDFn get_product = nullptr;
  SdlGetJoystickNameForIDFn get_joy_name = nullptr;
  SdlGetJoystickVendorForIDFn get_joy_vendor = nullptr;
  SdlGetJoystickProductForIDFn get_joy_product = nullptr;
  SdlGetJoystickTypeForIDFn get_joy_type = nullptr;
  SdlIsGamepadFn is_gamepad = nullptr;
  SdlIsJoystickVirtualFn is_virtual = nullptr;
  SdlOpenGamepadFn open_gamepad = nullptr;
  SdlCloseGamepadFn close_gamepad = nullptr;
  SdlOpenJoystickFn open_joystick = nullptr;
  SdlGetNumJoystickButtonsFn get_num_joy_buttons = nullptr;
  SdlCloseJoystickFn close_joystick = nullptr;
};

std::mutex g_mutex;
std::mutex g_lifecycle_mutex;
std::mutex g_publish_mutex;
SdlMonitor g_sdl;
std::vector<SDL_JoystickID> g_gamepads;
std::string g_android_gamepad_name;
uint16_t g_android_gamepad_vid = 0;
uint16_t g_android_gamepad_pid = 0;
bool g_started = false;
bool g_watch_installed = false;
bool g_symbol_log_done = false;
bool g_missing_symbol_logged = false;
std::atomic<bool> g_active{false};
std::atomic<bool> g_android_gamepad_active{false};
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

void* OpenLoadedSdlHandle(std::string& out_source) {
  // On Android, CMake postfixes the SDL3 shared library with the build type (e.g. libSDL3rd.so
  // for RelWithDebInfo, libSDL3d.so for Debug), and MainActivity loads it via System.loadLibrary.
  // Check the directory holding libmain.so first (matching device.cpp), then bare SONAMEs, then
  // RTLD_DEFAULT so we always resolve SDL3's actual symbols.
  std::string dir;
  Dl_info info{};
  if (dladdr(reinterpret_cast<void*>(&OpenLoadedSdlHandle), &info) != 0 &&
      info.dli_fname != nullptr) {
    const std::string self(info.dli_fname);
    const auto slash = self.find_last_of('/');
    if (slash != std::string::npos) {
      dir = self.substr(0, slash + 1);
    }
  }
  constexpr const char* kCandidates[] = {"libSDL3.so", "libSDL3rd.so", "libSDL3d.so"};
  for (const char* name : kCandidates) {
    if (!dir.empty()) {
      const std::string full = dir + name;
      if (void* handle = dlopen(full.c_str(), RTLD_NOLOAD | RTLD_LAZY)) {
        if (dlsym(handle, "SDL_GetGamepads") != nullptr ||
            dlsym(handle, "SDL_GetJoysticks") != nullptr) {
          out_source = full;
          return handle;
        }
        dlclose(handle);
      }
    }
    if (void* handle = dlopen(name, RTLD_NOLOAD | RTLD_LAZY)) {
      if (dlsym(handle, "SDL_GetGamepads") != nullptr ||
          dlsym(handle, "SDL_GetJoysticks") != nullptr) {
        out_source = name;
        return handle;
      }
      dlclose(handle);
    }
  }
  out_source = "RTLD_DEFAULT";
  return RTLD_DEFAULT;
}

void ResolveSdlSymbols() {
  std::string source;
  void* sdl_handle = OpenLoadedSdlHandle(source);
  const auto load = [sdl_handle](const char* name) -> void* {
    void* sym = dlsym(sdl_handle, name);
    if (sym == nullptr && sdl_handle != RTLD_DEFAULT) {
      sym = dlsym(RTLD_DEFAULT, name);
    }
    return sym;
  };
  bool resolved_any = false;
  bool log_found = false;
  bool log_missing = false;
  SdlMonitor snap;
  {
    std::lock_guard lock(g_mutex);
    g_sdl.has_gamepad = reinterpret_cast<SdlHasGamepadFn>(load("SDL_HasGamepad"));
    g_sdl.get_gamepads = reinterpret_cast<SdlGetGamepadsFn>(load("SDL_GetGamepads"));
    g_sdl.get_joysticks = reinterpret_cast<SdlGetJoysticksFn>(load("SDL_GetJoysticks"));
    g_sdl.free_memory = reinterpret_cast<SdlFreeFn>(load("SDL_free"));
    g_sdl.add_watch = reinterpret_cast<SdlAddEventWatchFn>(load("SDL_AddEventWatch"));
    g_sdl.remove_watch = reinterpret_cast<SdlRemoveEventWatchFn>(load("SDL_RemoveEventWatch"));
    g_sdl.get_type = reinterpret_cast<SdlGetGamepadTypeForIDFn>(load("SDL_GetGamepadTypeForID"));
    g_sdl.get_name = reinterpret_cast<SdlGetGamepadNameForIDFn>(load("SDL_GetGamepadNameForID"));
    g_sdl.get_vendor =
        reinterpret_cast<SdlGetGamepadVendorForIDFn>(load("SDL_GetGamepadVendorForID"));
    g_sdl.get_product =
        reinterpret_cast<SdlGetGamepadProductForIDFn>(load("SDL_GetGamepadProductForID"));
    g_sdl.get_joy_name =
        reinterpret_cast<SdlGetJoystickNameForIDFn>(load("SDL_GetJoystickNameForID"));
    g_sdl.get_joy_vendor =
        reinterpret_cast<SdlGetJoystickVendorForIDFn>(load("SDL_GetJoystickVendorForID"));
    g_sdl.get_joy_product =
        reinterpret_cast<SdlGetJoystickProductForIDFn>(load("SDL_GetJoystickProductForID"));
    g_sdl.get_joy_type =
        reinterpret_cast<SdlGetJoystickTypeForIDFn>(load("SDL_GetJoystickTypeForID"));
    g_sdl.is_gamepad = reinterpret_cast<SdlIsGamepadFn>(load("SDL_IsGamepad"));
    g_sdl.is_virtual = reinterpret_cast<SdlIsJoystickVirtualFn>(load("SDL_IsJoystickVirtual"));
    g_sdl.open_gamepad = reinterpret_cast<SdlOpenGamepadFn>(load("SDL_OpenGamepad"));
    g_sdl.close_gamepad = reinterpret_cast<SdlCloseGamepadFn>(load("SDL_CloseGamepad"));
    g_sdl.open_joystick = reinterpret_cast<SdlOpenJoystickFn>(load("SDL_OpenJoystick"));
    g_sdl.get_num_joy_buttons =
        reinterpret_cast<SdlGetNumJoystickButtonsFn>(load("SDL_GetNumJoystickButtons"));
    g_sdl.close_joystick = reinterpret_cast<SdlCloseJoystickFn>(load("SDL_CloseJoystick"));
    snap = g_sdl;
    resolved_any = (snap.get_gamepads != nullptr || snap.get_joysticks != nullptr);
    if (resolved_any && !g_symbol_log_done) {
      g_symbol_log_done = true;
      log_found = true;
    } else if (!resolved_any && !g_missing_symbol_logged) {
      g_missing_symbol_logged = true;
      log_missing = true;
    }
  }
  if (log_found) {
    ReportDiag(std::string("[input] SDL3 controller monitor resolved from '") + source +
               "' (gamepads=" + (snap.get_gamepads ? "1" : "0") +
               " joysticks=" + (snap.get_joysticks ? "1" : "0") +
               " watch=" + (snap.add_watch ? "1" : "0") +
               " is_virtual=" + (snap.is_virtual ? "1" : "0") + ")");
  } else if (log_missing) {
    ReportDiag("[input] SDL3 controller symbols unavailable (falling back to Android InputManager)");
  }
}

bool IsVirtualJoystick(SDL_JoystickID id) {
  SdlIsJoystickVirtualFn is_virtual = nullptr;
  SdlGetGamepadNameForIDFn get_name = nullptr;
  SdlGetGamepadVendorForIDFn get_vendor = nullptr;
  SdlGetGamepadProductForIDFn get_product = nullptr;
  SdlGetJoystickNameForIDFn get_joy_name = nullptr;
  SdlGetJoystickVendorForIDFn get_joy_vendor = nullptr;
  SdlGetJoystickProductForIDFn get_joy_product = nullptr;
  {
    std::lock_guard lock(g_mutex);
    is_virtual = g_sdl.is_virtual;
    get_name = g_sdl.get_name;
    get_vendor = g_sdl.get_vendor;
    get_product = g_sdl.get_product;
    get_joy_name = g_sdl.get_joy_name;
    get_joy_vendor = g_sdl.get_joy_vendor;
    get_joy_product = g_sdl.get_joy_product;
  }
  if (is_virtual != nullptr && is_virtual(id)) {
    return true;
  }
  const char* name = get_name ? get_name(id) : nullptr;
  if ((name == nullptr || name[0] == '\0') && get_joy_name != nullptr) {
    name = get_joy_name(id);
  }
  const uint16_t vid = get_vendor ? static_cast<uint16_t>(get_vendor(id))
                                  : (get_joy_vendor ? static_cast<uint16_t>(get_joy_vendor(id)) : 0u);
  const uint16_t pid =
      get_product ? static_cast<uint16_t>(get_product(id))
                  : (get_joy_product ? static_cast<uint16_t>(get_joy_product(id)) : 0u);
  if (IsRejectedControllerDevice(name != nullptr ? name : std::string_view{}, vid, pid)) {
    static std::string last_ignored;
    std::string key = std::string(name ? name : "") + ":" + std::to_string(vid) + ":" +
                      std::to_string(pid);
    bool should_log = false;
    {
      std::lock_guard lock(g_mutex);
      if (last_ignored != key) {
        last_ignored = std::move(key);
        should_log = true;
      }
    }
    if (should_log) {
      char buf[64];
      std::snprintf(buf, sizeof(buf), " vid=0x%04x pid=0x%04x", vid, pid);
      ReportDiag(std::string("[input] ignoring non-controller SDL device: name='") +
                 (name ? name : "") + "'" + buf);
    }
    return true;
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

bool IsVerifiedPhysicalJoystick(SDL_JoystickID id, bool from_button_or_hat_event) {
  if (IsVirtualJoystick(id)) {
    return false;
  }
  if (from_button_or_hat_event) {
    return true;
  }
  SdlGetJoystickTypeForIDFn get_joy_type = nullptr;
  SdlOpenJoystickFn open_joystick = nullptr;
  SdlGetNumJoystickButtonsFn get_num_buttons = nullptr;
  SdlCloseJoystickFn close_joystick = nullptr;
  {
    std::lock_guard lock(g_mutex);
    get_joy_type = g_sdl.get_joy_type;
    open_joystick = g_sdl.open_joystick;
    get_num_buttons = g_sdl.get_num_joy_buttons;
    close_joystick = g_sdl.close_joystick;
  }
  if (get_joy_type != nullptr && get_joy_type(id) == SDL_JOYSTICK_TYPE_GAMEPAD) {
    return true;
  }
  if (open_joystick != nullptr && get_num_buttons != nullptr && close_joystick != nullptr) {
    if (SDL_Joystick* const joy = open_joystick(id)) {
      const int buttons = get_num_buttons(joy);
      close_joystick(joy);
      return buttons >= kMinRawJoystickButtons;
    }
  }
  return false;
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
  SdlIsGamepadFn is_gamepad = nullptr;
  SdlGetGamepadTypeForIDFn get_type = nullptr;
  SdlGetGamepadNameForIDFn get_name = nullptr;
  SdlGetGamepadVendorForIDFn get_vendor = nullptr;
  SdlGetGamepadProductForIDFn get_product = nullptr;
  SdlGetJoystickNameForIDFn get_joy_name = nullptr;
  SdlGetJoystickVendorForIDFn get_joy_vendor = nullptr;
  SdlGetJoystickProductForIDFn get_joy_product = nullptr;
  SDL_JoystickID first = 0;
  size_t count = 0;
  std::string android_name;
  uint16_t android_vid = 0;
  uint16_t android_pid = 0;
  {
    std::lock_guard lock(g_mutex);
    count = g_gamepads.size();
    if (count > 0) {
      first = g_gamepads.front();
    }
    is_gamepad = g_sdl.is_gamepad;
    get_type = g_sdl.get_type;
    get_name = g_sdl.get_name;
    get_vendor = g_sdl.get_vendor;
    get_product = g_sdl.get_product;
    get_joy_name = g_sdl.get_joy_name;
    get_joy_vendor = g_sdl.get_joy_vendor;
    get_joy_product = g_sdl.get_joy_product;
    android_name = g_android_gamepad_name;
    android_vid = g_android_gamepad_vid;
    android_pid = g_android_gamepad_pid;
  }
  if (count == 0) {
    if (g_android_gamepad_active.load(std::memory_order_acquire)) {
      g_controller_active.store(true, std::memory_order_release);
      g_controller_sdl_type.store(0, std::memory_order_release);
      Controls().SetPhysicalControllerConnected(
          true, android_name.empty() ? "Android gamepad" : android_name, "Android gamepad",
          ControllerPromptSet::kXbox360, 0, android_vid, android_pid);
      return;
    }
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
  const bool mapped = (is_gamepad == nullptr) || is_gamepad(first);
  const SDL_GamepadType type =
      (mapped && get_type != nullptr) ? get_type(first) : SDL_GAMEPAD_TYPE_UNKNOWN;
  const char* raw_name = (mapped && get_name != nullptr) ? get_name(first) : nullptr;
  if ((raw_name == nullptr || raw_name[0] == '\0') && get_joy_name != nullptr) {
    raw_name = get_joy_name(first);
  }
  const uint16_t vendor_id =
      (mapped && get_vendor != nullptr)
          ? static_cast<uint16_t>(get_vendor(first))
          : (get_joy_vendor != nullptr ? static_cast<uint16_t>(get_joy_vendor(first)) : 0u);
  const uint16_t product_id =
      (mapped && get_product != nullptr)
          ? static_cast<uint16_t>(get_product(first))
          : (get_joy_product != nullptr ? static_cast<uint16_t>(get_joy_product(first)) : 0u);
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
  if (sdl.get_gamepads != nullptr) {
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
  // Fallback for real USB/Bluetooth controllers without a gamecontrollerdb mapping.
  if (sdl.get_joysticks != nullptr) {
    int count = 0;
    SDL_JoystickID* const list = sdl.get_joysticks(&count);
    if (list != nullptr) {
      for (int i = 0; i < count; ++i) {
        const SDL_JoystickID id = list[i];
        if (std::find(ids.begin(), ids.end(), id) != ids.end()) {
          continue;
        }
        if (sdl.is_gamepad != nullptr && sdl.is_gamepad(id)) {
          if (!IsVirtualJoystick(id)) {
            ids.push_back(id);
          }
          continue;
        }
        if (IsVerifiedPhysicalJoystick(id, false)) {
          ids.push_back(id);
        }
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
  } else if (event->type == SDL_EVENT_JOYSTICK_BUTTON_DOWN) {
    const SDL_JoystickID id = event->jbutton.which;
    if (event->jbutton.down && IsVerifiedPhysicalJoystick(id, true) && InsertGamepadLocked(id)) {
      PublishState();
    }
  } else if (event->type == SDL_EVENT_JOYSTICK_HAT_MOTION) {
    const SDL_JoystickID id = event->jhat.which;
    if (event->jhat.value != 0 && IsVerifiedPhysicalJoystick(id, true) && InsertGamepadLocked(id)) {
      PublishState();
    }
  } else if (event->type == SDL_EVENT_GAMEPAD_REMAPPED ||
             event->type == SDL_EVENT_JOYSTICK_ADDED ||
             event->type == SDL_EVENT_JOYSTICK_REMOVED ||
             event->type == SDL_EVENT_DID_ENTER_FOREGROUND ||
             event->type == SDL_EVENT_WINDOW_RESTORED ||
             event->type == SDL_EVENT_WINDOW_SHOWN) {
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
    need_symbols = ((g_sdl.get_gamepads == nullptr && g_sdl.get_joysticks == nullptr) ||
                    g_sdl.add_watch == nullptr);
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

void SetAndroidGamepadConnected(bool connected, std::string_view name, uint16_t vendor_id,
                                uint16_t product_id) {
#if defined(WOS_HAVE_SDL3_CONTROLLER_MONITOR)
  if (connected && IsRejectedControllerDevice(name, vendor_id, product_id)) {
    static std::string last_ignored;
    std::string key = std::string(name) + ":" + std::to_string(vendor_id) + ":" +
                      std::to_string(product_id);
    bool should_log = false;
    {
      std::lock_guard lock(g_mutex);
      if (last_ignored != key) {
        last_ignored = std::move(key);
        should_log = true;
      }
    }
    if (should_log) {
      char buf[64];
      std::snprintf(buf, sizeof(buf), " vid=0x%04x pid=0x%04x", vendor_id, product_id);
      ReportDiag(std::string("[input] ignoring non-controller Android device: name='") +
                 std::string(name) + "'" + buf);
    }
    connected = false;
  }
  bool changed = false;
  {
    std::lock_guard lock(g_mutex);
    const std::string new_name = connected ? std::string(name) : std::string();
    const uint16_t new_vid = connected ? vendor_id : 0u;
    const uint16_t new_pid = connected ? product_id : 0u;
    const bool prev = g_android_gamepad_active.exchange(connected, std::memory_order_acq_rel);
    if (prev != connected || g_android_gamepad_name != new_name ||
        g_android_gamepad_vid != new_vid || g_android_gamepad_pid != new_pid) {
      g_android_gamepad_name = new_name;
      g_android_gamepad_vid = new_vid;
      g_android_gamepad_pid = new_pid;
      changed = true;
    }
  }
  if (changed) {
    PublishState();
  }
#else
  (void)connected;
  (void)name;
  (void)vendor_id;
  (void)product_id;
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
