#pragma once

#include <filesystem>

#include <rex/path_settings.h>

namespace rex {

class Runtime final {
 public:
  static Runtime* instance() {
    static Runtime r;
    return &r;
  }

  std::filesystem::path cache_root() const {
    const std::filesystem::path p = REX_PATHS().cache_root.Get();
    if (!p.empty()) {
      return p;
    }
    return REX_PATHS().user_root.Get() / "cache";
  }
};

}  // namespace rex
