#pragma once

#include <filesystem>

#include <rex/path_settings.h>

namespace rex::filesystem {

inline std::filesystem::path GetUserFolder() {
  return REX_PATHS().user_root.Get();
}

}  // namespace rex::filesystem
