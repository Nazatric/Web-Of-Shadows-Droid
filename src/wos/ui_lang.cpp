#include "wos/ui_lang.h"

#include <cstdlib>
#include <string>
#include <string_view>

#include <rex/settings_registry.h>

#include "wos/video_settings.h"

namespace wos::ui_lang {

namespace {

struct UiLangEntry {
  const char* text[6];  // en, pt_br, es, fr, de, it
};

#include "wos/ui_lang_data.inc"

int LanguageIndex(std::string_view code) noexcept {
  if (code == "pt_br") return 1;
  if (code == "es") return 2;
  if (code == "fr") return 3;
  if (code == "de") return 4;
  if (code == "it") return 5;
  if (code == "auto") {
    // Best-effort system locale mapping; Android apps normally expose LANG/LC_ALL.
    const char* env = std::getenv("LC_ALL");
    if (env == nullptr || *env == '\0') {
      env = std::getenv("LANG");
    }
    if (env != nullptr) {
      const std::string_view locale(env);
      if (locale.rfind("pt", 0) == 0) return 1;
      if (locale.rfind("es", 0) == 0) return 2;
      if (locale.rfind("fr", 0) == 0) return 3;
      if (locale.rfind("de", 0) == 0) return 4;
      if (locale.rfind("it", 0) == 0) return 5;
    }
    return 0;
  }
  return 0;
}

const UiLangEntry* FindEntry(const char* text) noexcept {
  if (text == nullptr || *text == '\0') {
    return nullptr;
  }
  const std::string_view key(text);
  size_t lo = 0;
  size_t hi = sizeof(kUiLangEntries) / sizeof(kUiLangEntries[0]);
  while (lo < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    const int cmp = key.compare(kUiLangEntries[mid].text[0]);
    if (cmp == 0) {
      return &kUiLangEntries[mid];
    }
    if (cmp < 0) {
      hi = mid;
    } else {
      lo = mid + 1;
    }
  }
  return nullptr;
}

}  // namespace

const char* TrForLanguage(const char* text, const char* language) noexcept {
  if (text == nullptr) {
    return nullptr;
  }
  const int index = LanguageIndex(language != nullptr ? language : "en");
  if (index == 0) {
    return text;
  }
  if (const UiLangEntry* entry = FindEntry(text); entry != nullptr) {
    return entry->text[index];
  }
  return text;
}

const char* Tr(const char* text) noexcept {
  if (text == nullptr) {
    return nullptr;
  }
  static thread_local std::string value;
  if (auto found = REX_SETTINGS().Find("wos.language"); found && *found) {
    value = (*found)->GetText();
  } else {
    value = "en";
  }
  return TrForLanguage(text, value.c_str());
}

const char* TrBoot(const char* text) noexcept {
  if (text == nullptr) {
    return nullptr;
  }
  static thread_local std::string value;
  value = Video().language.Get();
  return TrForLanguage(text, value.c_str());
}

}  // namespace wos::ui_lang
