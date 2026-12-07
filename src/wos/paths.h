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

struct HostPaths {
  std::filesystem::path app_root;                 /**< The host's folder: config, saves, LOGS/. */
  std::optional<std::filesystem::path> game_root; /**< The game files, when the host names them. */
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
