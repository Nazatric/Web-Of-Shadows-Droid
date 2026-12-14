#pragma once

#include <atomic>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <rex/types.h>

namespace rex::cvar {

enum class Lifecycle : u8 {
  kLive,
  kRequiresRestart,
};

struct RegistryEntry {
  std::string name;
  std::string default_value;
};

using ChangeCallback = std::function<void(std::string_view name, std::string_view value)>;

class IVar {
 public:
  virtual ~IVar() = default;
  virtual std::string GetString() const = 0;
  virtual bool SetFromString(std::string_view value) = 0;
};

void RegisterVar(std::string name, std::string default_value, IVar* var);
std::vector<RegistryEntry>& GetRegistry();
std::string GetFlagByName(std::string_view name);
bool SetFlagByName(std::string_view name, std::string_view value);
void NotifyCallbacks(std::string_view name, std::string_view value);
void RegisterChangeCallback(std::string_view name, ChangeCallback cb);

template <typename T>
inline T Query(std::string_view name) {
  const std::string s = GetFlagByName(name);
  if constexpr (std::is_same_v<T, bool>) {
    return s == "true" || s == "1";
  } else if constexpr (std::is_integral_v<T>) {
    return static_cast<T>(std::strtoll(s.c_str(), nullptr, 10));
  } else if constexpr (std::is_floating_point_v<T>) {
    return static_cast<T>(std::strtod(s.c_str(), nullptr));
  } else {
    return T(s);
  }
}

template <typename T>
class Var final {
 public:
  Var(const char* name, T default_val, const char* /*cat*/, const char* /*desc*/)
      : state_(std::make_shared<State>(name, std::move(default_val))) {
    RegisterVar(state_->name, ToString(state_->Get()), state_.get());
  }

  Var& range(T min_val, T max_val) {
    state_->has_range = true;
    state_->min = min_val;
    state_->max = max_val;
    return *this;
  }

  Var& allowed(std::initializer_list<const char*> values) {
    for (const char* v : values) {
      state_->allowed.emplace_back(v);
    }
    return *this;
  }

  template <typename Fn>
  Var& validator(Fn&& fn) {
    state_->validator = std::forward<Fn>(fn);
    return *this;
  }

  Var& lifecycle(Lifecycle lc) {
    state_->lifecycle = lc;
    return *this;
  }

  T Get() const { return state_->Get(); }

 private:
  struct State final : public IVar {
    State(const char* n, T default_val) : name(n), value(std::move(default_val)) {}

    T Get() const {
      if constexpr (std::is_same_v<T, std::string>) {
        std::lock_guard<std::mutex> lock(mutex);
        return value;
      } else {
        return value.load(std::memory_order_relaxed);
      }
    }

    std::string GetString() const override { return ToString(Get()); }

    bool SetFromString(std::string_view text) override {
      if (validator && !validator(text)) {
        return false;
      }
      if constexpr (std::is_same_v<T, bool>) {
        bool b = false;
        if (text == "true" || text == "1") {
          b = true;
        } else if (text == "false" || text == "0") {
          b = false;
        } else {
          return false;
        }
        value.store(b, std::memory_order_relaxed);
        return true;
      } else if constexpr (std::is_same_v<T, i32>) {
        const std::string copy(text);
        char* end = nullptr;
        const long v = std::strtol(copy.c_str(), &end, 10);
        if (end == copy.c_str() || *end != '\0') {
          return false;
        }
        i32 clamped = static_cast<i32>(v);
        if (has_range && (clamped < min || clamped > max)) {
          return false;
        }
        value.store(clamped, std::memory_order_relaxed);
        return true;
      } else if constexpr (std::is_same_v<T, double>) {
        const std::string copy(text);
        char* end = nullptr;
        const double v = std::strtod(copy.c_str(), &end);
        if (end == copy.c_str() || *end != '\0') {
          return false;
        }
        if (has_range && (v < min || v > max)) {
          return false;
        }
        value.store(v, std::memory_order_relaxed);
        return true;
      } else {
        if (!allowed.empty()) {
          bool ok = false;
          for (const auto& a : allowed) {
            if (a == text) {
              ok = true;
              break;
            }
          }
          if (!ok) {
            return false;
          }
        }
        std::lock_guard<std::mutex> lock(mutex);
        value = std::string(text);
        return true;
      }
    }

    std::string name;
    using StorageT = std::conditional_t<std::is_same_v<T, std::string>, std::string, std::atomic<T>>;
    StorageT value;
    mutable std::mutex mutex;
    bool has_range = false;
    T min{};
    T max{};
    std::vector<std::string> allowed;
    std::function<bool(std::string_view)> validator;
    Lifecycle lifecycle = Lifecycle::kLive;
  };

  static std::string ToString(const T& v) {
    if constexpr (std::is_same_v<T, bool>) {
      return v ? "true" : "false";
    } else if constexpr (std::is_same_v<T, std::string>) {
      return v;
    } else {
      return std::to_string(v);
    }
  }

  std::shared_ptr<State> state_;
};

}  // namespace rex::cvar

#define REXCVAR_DEFINE_INT32(name, default_val, category, desc) \
  auto rexcvar_##name = ::rex::cvar::Var<::rex::i32>(#name, (default_val), (category), (desc))

#define REXCVAR_DEFINE_BOOL(name, default_val, category, desc) \
  auto rexcvar_##name = ::rex::cvar::Var<bool>(#name, (default_val), (category), (desc))

#define REXCVAR_DEFINE_DOUBLE(name, default_val, category, desc) \
  auto rexcvar_##name = ::rex::cvar::Var<double>(#name, (default_val), (category), (desc))

#define REXCVAR_DEFINE_STRING(name, default_val, category, desc) \
  auto rexcvar_##name = ::rex::cvar::Var<std::string>(#name, std::string(default_val), (category), (desc))

#define REXCVAR_GET(name) (rexcvar_##name.Get())
