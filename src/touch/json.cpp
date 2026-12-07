#include "touch/json.h"

#include <charconv>
#include <cmath>
#include <cstdio>

namespace wos::touch::json {

namespace {

class Parser {
 public:
  explicit Parser(std::string_view text) : text_(text) {}

  ParseResult Run() {
    SkipSpace();
    if (Error()) {
      return {std::nullopt, error_};
    }
    Value root = ParseValue();
    if (Error()) {
      return {std::nullopt, error_};
    }
    SkipSpace();
    if (pos_ != text_.size()) {
      return {std::nullopt, "trailing characters after the document"};
    }
    return {std::move(root), {}};
  }

 private:
  bool Error() const { return !error_.empty(); }
  bool AtEnd() const { return pos_ >= text_.size(); }
  char Peek() const { return AtEnd() ? '\0' : text_[pos_]; }

  void Fail(const char* what) {
    if (!Error()) {
      error_ = std::string(what) + " at offset " + std::to_string(pos_);
    }
  }

  void SkipSpace() {
    while (!AtEnd()) {
      const char c = text_[pos_];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
        ++pos_;
      } else {
        break;
      }
    }
  }

  bool Take(char c) {
    if (Peek() == c) {
      ++pos_;
      return true;
    }
    return false;
  }

  void Expect(char c) {
    if (!Take(c)) {
      Fail("expected a punctuation character");
    }
  }

  Value ParseValue() {
    switch (Peek()) {
      case '{':
        return ParseObject();
      case '[':
        return ParseArray();
      case '"':
        return Value(ParseString());
      case 't':
        return ParseLiteral("true", true);
      case 'f':
        return ParseLiteral("false", false);
      case 'n':
        return ParseLiteral("null", Value());
      default:
        return ParseNumber();
    }
  }

  template <typename T>
  Value ParseLiteral(std::string_view literal, T&& result) {
    if (text_.substr(pos_, literal.size()) == literal) {
      pos_ += literal.size();
      return Value(std::forward<T>(result));
    }
    Fail("invalid literal");
    return Value();
  }

  Value ParseNumber() {
    const char* begin = text_.data() + pos_;
    const char* end = text_.data() + text_.size();
    double number = 0.0;
    const auto [ptr, ec] = std::from_chars(begin, end, number);
    if (ec != std::errc()) {
      Fail("invalid number");
      return Value();
    }
    pos_ += static_cast<size_t>(ptr - begin);
    if (!std::isfinite(number)) {
      Fail("number out of range");
      return Value();
    }
    return Value(number);
  }

  std::string ParseString() {
    Expect('"');
    std::string out;
    while (!AtEnd() && !Error()) {
      const char c = text_[pos_++];
      if (c == '"') {
        return out;
      }
      if (c != '\\') {
        out.push_back(c);
        continue;
      }
      if (AtEnd()) {
        break;
      }
      const char e = text_[pos_++];
      switch (e) {
        case '"':
          out.push_back('"');
          break;
        case '\\':
          out.push_back('\\');
          break;
        case '/':
          out.push_back('/');
          break;
        case 'b':
          out.push_back('\b');
          break;
        case 'f':
          out.push_back('\f');
          break;
        case 'n':
          out.push_back('\n');
          break;
        case 'r':
          out.push_back('\r');
          break;
        case 't':
          out.push_back('\t');
          break;
        case 'u': {
          const uint32_t code = ParseHex4();
          if (Error()) {
            return {};
          }
          AppendUtf8(out, code);
          break;
        }
        default:
          Fail("invalid escape");
          return {};
      }
    }
    Fail("unterminated string");
    return {};
  }

  uint32_t ParseHex4() {
    if (pos_ + 4 > text_.size()) {
      Fail("truncated \\u escape");
      return 0;
    }
    uint32_t code = 0;
    for (int i = 0; i < 4; ++i) {
      const char c = text_[pos_++];
      code <<= 4;
      if (c >= '0' && c <= '9') {
        code |= static_cast<uint32_t>(c - '0');
      } else if (c >= 'a' && c <= 'f') {
        code |= static_cast<uint32_t>(c - 'a' + 10);
      } else if (c >= 'A' && c <= 'F') {
        code |= static_cast<uint32_t>(c - 'A' + 10);
      } else {
        Fail("invalid \\u escape");
        return 0;
      }
    }
    return code;
  }

  static void AppendUtf8(std::string& out, uint32_t code) {
    if (code < 0x80) {
      out.push_back(static_cast<char>(code));
    } else if (code < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (code >> 6)));
      out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xE0 | (code >> 12)));
      out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    }
  }

  Value ParseArray() {
    Expect('[');
    Array items;
    SkipSpace();
    if (Take(']')) {
      return Value(std::move(items));
    }
    while (!Error()) {
      SkipSpace();
      items.push_back(ParseValue());
      if (Error()) {
        break;
      }
      SkipSpace();
      if (Take(',')) {
        continue;
      }
      Expect(']');
      break;
    }
    return Value(std::move(items));
  }

  Value ParseObject() {
    Expect('{');
    Object members;
    SkipSpace();
    if (Take('}')) {
      return Value(std::move(members));
    }
    while (!Error()) {
      SkipSpace();
      std::string key = ParseString();
      if (Error()) {
        break;
      }
      SkipSpace();
      Expect(':');
      SkipSpace();
      Value value = ParseValue();
      if (Error()) {
        break;
      }
      members.emplace_back(std::move(key), std::move(value));
      SkipSpace();
      if (Take(',')) {
        continue;
      }
      Expect('}');
      break;
    }
    return Value(std::move(members));
  }

  std::string_view text_;
  size_t pos_ = 0;
  std::string error_;
};

void WriteString(std::string& out, std::string_view s) {
  out.push_back('"');
  for (const char c : s) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(c);
        }
    }
  }
  out.push_back('"');
}

void WriteValue(std::string& out, const Value& value) {
  if (value.IsNull()) {
    out += "null";
  } else if (value.IsBool()) {
    out += value.AsBool() ? "true" : "false";
  } else if (value.IsNumber()) {
    const double d = value.AsNumber();
    char buf[32];
    const int n = std::snprintf(buf, sizeof(buf), "%.6g", d);
    out.append(buf, static_cast<size_t>(n > 0 ? n : 0));
  } else if (value.IsString()) {
    WriteString(out, value.AsString());
  } else if (value.IsArray()) {
    out.push_back('[');
    bool first = true;
    for (const Value& item : value.AsArray()) {
      if (!first) {
        out.push_back(',');
      }
      first = false;
      WriteValue(out, item);
    }
    out.push_back(']');
  } else {
    out.push_back('{');
    bool first = true;
    for (const auto& [key, member] : value.AsObject()) {
      if (!first) {
        out.push_back(',');
      }
      first = false;
      WriteString(out, key);
      out.push_back(':');
      WriteValue(out, member);
    }
    out.push_back('}');
  }
}

}  // namespace

const Value& Value::operator[](std::string_view key) const {
  static const Value kNull;
  if (!IsObject()) {
    return kNull;
  }
  for (const auto& [name, member] : std::get<Object>(storage_)) {
    if (name == key) {
      return member;
    }
  }
  return kNull;
}

ParseResult Parse(std::string_view text) {
  Parser parser(text);
  return parser.Run();
}

std::string Write(const Value& value) {
  std::string out;
  WriteValue(out, value);
  return out;
}

}  // namespace wos::touch::json
