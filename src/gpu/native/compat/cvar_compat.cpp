#include <rex/cvar.h>

#include <mutex>
#include <unordered_map>

#include <rex/settings_registry.h>

namespace rex::cvar {

namespace {

struct CVarStore {
  std::mutex mutex;
  std::unordered_map<std::string, IVar*> vars;
  std::unordered_map<std::string, std::vector<ChangeCallback>> callbacks;
  std::vector<RegistryEntry> registry;
};

CVarStore& Store() {
  static auto* s = new CVarStore;
  return *s;
}

std::string_view MapExternalSetting(std::string_view name) {
  if (name == "fullscreen") {
    return "ui.fullscreen";
  }
  if (name == "fullscreen_exclusive") {
    return "ui.fullscreen_exclusive";
  }
  if (name == "resolution") {
    return "ui.resolution";
  }
  return {};
}

}  // namespace

void RegisterVar(std::string name, std::string default_value, IVar* var) {
  auto& s = Store();
  std::lock_guard<std::mutex> lock(s.mutex);
  s.vars[name] = var;
  s.registry.push_back(RegistryEntry{std::move(name), std::move(default_value)});
}

std::vector<RegistryEntry>& GetRegistry() {
  return Store().registry;
}

std::string GetFlagByName(std::string_view name) {
  {
    auto& s = Store();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (auto it = s.vars.find(std::string(name)); it != s.vars.end() && it->second) {
      return it->second->GetString();
    }
  }
  const std::string_view mapped = MapExternalSetting(name);
  const std::string_view key = mapped.empty() ? name : mapped;
  if (auto found = REX_SETTINGS().Find(key); found && *found) {
    return (*found)->GetText();
  }
  return {};
}

bool SetFlagByName(std::string_view name, std::string_view value) {
  IVar* target = nullptr;
  {
    auto& s = Store();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (auto it = s.vars.find(std::string(name)); it != s.vars.end()) {
      target = it->second;
    }
  }
  if (target) {
    if (!target->SetFromString(value)) {
      return false;
    }
    NotifyCallbacks(name, target->GetString());
    return true;
  }
  const std::string_view mapped = MapExternalSetting(name);
  const std::string_view key = mapped.empty() ? name : mapped;
  if (auto res = REX_SETTINGS().SetText(key, value); res) {
    NotifyCallbacks(name, value);
    return true;
  }
  return false;
}

void NotifyCallbacks(std::string_view name, std::string_view value) {
  std::vector<ChangeCallback> list;
  {
    auto& s = Store();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (auto it = s.callbacks.find(std::string(name)); it != s.callbacks.end()) {
      list = it->second;
    }
  }
  for (const auto& cb : list) {
    cb(name, value);
  }
}

void RegisterChangeCallback(std::string_view name, ChangeCallback cb) {
  auto& s = Store();
  std::lock_guard<std::mutex> lock(s.mutex);
  s.callbacks[std::string(name)].push_back(std::move(cb));
}

}  // namespace rex::cvar
