#include "wos/paths.h"

#include <rex/platform/file.h>

namespace wos {

HostPaths PathsFromActions(const std::optional<std::string>& root,
                           const std::optional<std::string>& game) {
  HostPaths paths;
  if (root && !root->empty()) {
    paths.app_root = std::filesystem::u8path(*root);
  }
  if (game && !game->empty()) {
    paths.game_root = std::filesystem::u8path(*game);
  }
  return paths;
}

std::optional<std::filesystem::path> DesktopGameFolder() {
#if defined(__ANDROID__)
  return std::nullopt;
#else
  const std::filesystem::path executable = rex::platform::GetExecutableFolder();
  if (executable.empty()) {
    return std::nullopt;
  }
  std::error_code ec;
  const std::filesystem::path game = executable / "game";
  if (!std::filesystem::is_directory(game, ec)) {
    return std::nullopt;
  }
  return game;
#endif
}

}  // namespace wos
