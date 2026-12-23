// Where the host keeps its files, per platform.
//
// Desktop: the SDK's defaults. app.root is the executable's folder when writable, else the user's
// config folder; the game is looked up in game/ next to the executable.
//
// Android: the activity (android/app/src/main/java/...) passes the folders the Java API knows as
// the two actions below, because no NDK call returns them: the WOB folder in shared storage, which
// the player reaches with a file manager (game/ and LOGS/ inside), and the game folder in it. The port writes them at the title layer
// in OnAction, under the player's config file, environment and command line.

#pragma once

#include <filesystem>
#include <optional>
#include <string>

namespace wos {

/** The command line actions the Java side passes on Android; accepted on every platform. */
inline constexpr std::string_view kActionHostRoot = "wos-host-root";
inline constexpr std::string_view kActionHostGame = "wos-host-game";
inline constexpr std::string_view kActionGpuDriverDir = "wos-gpu-driver-dir";
inline constexpr std::string_view kActionGpuDriverName = "wos-gpu-driver-name";
inline constexpr std::string_view kActionGpuDriverId = "wos-gpu-driver-id";
inline constexpr std::string_view kActionGpuDriverHook = "wos-gpu-driver-hook";
inline constexpr std::string_view kActionGpuDriverTmp = "wos-gpu-driver-tmp";
inline constexpr std::string_view kActionGpuDriverReady = "wos-gpu-driver-ready";
inline constexpr std::string_view kActionGpuInbox = "wos-gpu-inbox";
inline constexpr std::string_view kActionGpuRequest = "wos-gpu-request";
inline constexpr std::string_view kActionGpuCurrentLabel = "wos-gpu-current-label";

struct HostPaths {
  std::filesystem::path app_root;                 /**< The host's folder: config, saves, LOGS/. */
  std::optional<std::filesystem::path> game_root; /**< The game files, when the host names them. */
  std::string gpu_driver_dir;                     /**< Custom GPU driver folder (Android). */
  std::string gpu_driver_name;                    /**< Custom driver library soname. */
  std::string gpu_driver_id;                      /**< Custom driver identifier for cache keys. */
  std::string gpu_driver_hook;                    /**< nativeLibraryDir holding libadrenotools hooks. */
  std::string gpu_driver_tmp;                     /**< Writable temp folder for the driver loader. */
  std::string gpu_driver_ready;                   /**< Sentinel written after the first presented frame. */
  std::string gpu_inbox;                          /**< Shared drop folder for driver packages. */
  std::string gpu_request;                        /**< App-private pending selection request file. */
  std::string gpu_current_label;                  /**< Display name of the active custom driver. */
};

/** Fills the paths the actions gave: the host root always, the game root when present. */
HostPaths PathsFromActions(const std::optional<std::string>& root, const std::optional<std::string>& game);

/**
 * The game folder for a desktop build: game/ next to the executable when it exists.
 *
 * @return The path, or nullopt when there is none, in which case the SDK's default applies.
 */
std::optional<std::filesystem::path> DesktopGameFolder();

}  // namespace wos
