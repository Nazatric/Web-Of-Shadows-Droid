// Native Options <-> launcher bridge for custom Vulkan GPU drivers on Android.
//
// The player drops driver .zip archives or folders into WOB/GPU Drivers/. Android's linker
// requires the actual .so to live in app-private storage, so native Options only scans that
// inbox (read-only) and writes a small request file in the app's own files folder. The launcher
// consumes the request on the next start, imports the package, and the game process uses it on
// the next launch (before Vulkan initialization).
#pragma once

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace wos {

struct GpuDriverUiConfig {
  std::string inbox;         // WOB/GPU Drivers
  std::string request;       // app-private filesDir/gpu_drivers/.request
  std::string current_id;    // imported driver id, empty for System Default
  std::string current_label; // display name of the imported driver
};

inline GpuDriverUiConfig &GpuDriverUi() {
  static GpuDriverUiConfig config;
  return config;
}

struct GpuDriverInboxEntry {
  std::string label;
  std::string token;  // "zip:<file>" or "dir:<folder>"
};

inline std::string GpuDriverUiLower(std::string text) {
  for (char &c : text)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return text;
}

inline std::vector<GpuDriverInboxEntry> ScanGpuDriverInbox() {
  std::vector<GpuDriverInboxEntry> entries;
  const std::string &inbox = GpuDriverUi().inbox;
  if (inbox.empty())
    return entries;
  std::error_code ec;
  std::filesystem::directory_iterator it(inbox, ec);
  if (ec)
    return entries;
  for (const auto &entry : it) {
    std::error_code entry_ec;
    const std::filesystem::path path = entry.path();
    const std::string name = path.filename().string();
    if (name.empty() || name[0] == '.')
      continue;
    if (entry.is_regular_file(entry_ec)) {
      const std::string lower = GpuDriverUiLower(name);
      if (lower.size() > 4 && lower.rfind(".zip") == lower.size() - 4)
        entries.push_back({name, "zip:" + name});
    } else if (entry.is_directory(entry_ec)) {
      bool has_so = false;
      std::error_code rec_ec;
      std::filesystem::recursive_directory_iterator rit(
          path, std::filesystem::directory_options::skip_permission_denied, rec_ec);
      for (; !rec_ec && rit != std::filesystem::recursive_directory_iterator();
           rit.increment(rec_ec)) {
        std::error_code file_ec;
        if (rit->is_regular_file(file_ec) && GpuDriverUiLower(rit->path().extension().string()) ==
                                                  ".so") {
          has_so = true;
          break;
        }
      }
      if (has_so)
        entries.push_back({name, "dir:" + name});
    }
  }
  std::sort(entries.begin(), entries.end(),
            [](const GpuDriverInboxEntry &a, const GpuDriverInboxEntry &b) {
              return GpuDriverUiLower(a.label) < GpuDriverUiLower(b.label);
            });
  return entries;
}

// First line of the pending request ("system" when none/empty). The launcher deletes the
// request file after applying it.
inline std::string ReadGpuDriverRequest() {
  const std::string &request = GpuDriverUi().request;
  if (request.empty())
    return {};
  std::ifstream in(request, std::ios::binary);
  if (!in)
    return {};
  std::string line;
  std::getline(in, line);
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
    line.pop_back();
  return line;
}

inline bool WriteGpuDriverRequest(std::string_view token) {
  const std::string &request = GpuDriverUi().request;
  if (request.empty() || token.empty())
    return false;
  std::error_code ec;
  const std::filesystem::path parent = std::filesystem::path(request).parent_path();
  if (!parent.empty())
    std::filesystem::create_directories(parent, ec);
  std::ofstream out(request, std::ios::binary | std::ios::trunc);
  if (!out)
    return false;
  if (token == "system") {
    out << "system\n";
  } else {
    const size_t colon = token.find(':');
    if (colon == std::string_view::npos || colon == 0 || colon + 1 >= token.size())
      return false;
    const std::string_view kind = token.substr(0, colon);
    const std::string_view name = token.substr(colon + 1);
    if (kind != "zip" && kind != "dir")
      return false;
    out << "import\n" << kind << "\n" << name << "\n";
  }
  return static_cast<bool>(out);
}

inline std::string GpuDriverRequestLabel(std::string_view token) {
  if (token.empty() || token == "system")
    return "SYSTEM DEFAULT";
  const size_t colon = token.find(':');
  return std::string(colon == std::string_view::npos ? token : token.substr(colon + 1));
}

}  // namespace wos
