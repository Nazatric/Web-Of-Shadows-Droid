#pragma once

#include <filesystem>

#include <rex/logging/log_category.h>
#include <rex/path_settings.h>

namespace rex {

struct LoggingConfigCompat {
  std::filesystem::path log_file;
};

inline LoggingConfigCompat LoggingConfig() {
  LoggingConfigCompat cfg;
  const std::filesystem::path user_root = REX_PATHS().user_root.Get();
  if (!user_root.empty()) {
    cfg.log_file = user_root.parent_path() / "LOGS" / "wos.log";
  }
  return cfg;
}

}  // namespace rex
