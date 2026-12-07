// A small JSON reader and writer for the touch layout. Numbers, strings, booleans, arrays and
// objects; no dates, comments or NaN. The layout is the only document it reads, and it is written
// by LayoutToJson, but the parser takes any well formed document so a hand-edited layout works too.

#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace wos::touch::json {

class Value;
using Array = std::vector<Value>;
using Object = std::vector<std::pair<std::string, Value>>;  // insertion order kept

class Value {
 public:
  using Storage = std::variant<std::nullptr_t, bool, double, std::string, Array, Object>;

  Value() : storage_(nullptr) {}
  Value(std::nullptr_t) : storage_(nullptr) {}
  Value(bool b) : storage_(b) {}
  Value(double d) : storage_(d) {}
  Value(int i) : storage_(static_cast<double>(i)) {}
  Value(const char* s) : storage_(std::string(s)) {}
  Value(std::string s) : storage_(std::move(s)) {}
  Value(Array a) : storage_(std::move(a)) {}
  Value(Object o) : storage_(std::move(o)) {}

  bool IsNull() const { return std::holds_alternative<std::nullptr_t>(storage_); }
  bool IsBool() const { return std::holds_alternative<bool>(storage_); }
  bool IsNumber() const { return std::holds_alternative<double>(storage_); }
  bool IsString() const { return std::holds_alternative<std::string>(storage_); }
  bool IsArray() const { return std::holds_alternative<Array>(storage_); }
  bool IsObject() const { return std::holds_alternative<Object>(storage_); }

  bool AsBool(bool fallback = false) const { return IsBool() ? std::get<bool>(storage_) : fallback; }
  double AsNumber(double fallback = 0.0) const { return IsNumber() ? std::get<double>(storage_) : fallback; }
  std::string AsString(std::string fallback = {}) const {
    return IsString() ? std::get<std::string>(storage_) : fallback;
  }
  const Array& AsArray() const {
    static const Array kEmpty;
    return IsArray() ? std::get<Array>(storage_) : kEmpty;
  }
  const Object& AsObject() const {
    static const Object kEmpty;
    return IsObject() ? std::get<Object>(storage_) : kEmpty;
  }

  /** The member of an object, or null. */
  const Value& operator[](std::string_view key) const;

 private:
  Storage storage_;
};

struct ParseResult {
  std::optional<Value> value;
  std::string error;  /**< Empty when value is set. */
};

ParseResult Parse(std::string_view text);

/** Writes minified JSON. Strings are escaped, non-ASCII passes through as UTF-8. */
std::string Write(const Value& value);

}  // namespace wos::touch::json
