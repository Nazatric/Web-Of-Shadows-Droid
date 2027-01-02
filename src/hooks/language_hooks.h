// Game text language selection hooks and runtime state.
#pragma once

#include <cstdint>

namespace wos::hooks {

/** The language chosen in the port Options menu ("auto" leaves the game's own locale logic). */
enum class GameLanguage : uint8_t {
  kAuto = 0,
  kEnglish,
  kPortugueseBrazil,
  kSpanish,
  kFrench,
  kGerman,
  kItalian,
};

/** Reads wos.language from the settings registry (the active config value). */
GameLanguage SelectedLanguage() noexcept;

/** Short identifier used in logs: auto/en/pt_br/es/fr/de/it. */
const char* GameLanguageId(GameLanguage language) noexcept;

/** Clears per-title state (allocated string block / one-time logs) on title launch or unload. */
void ResetLanguageRuntime() noexcept;

/** 0x825E09AC before: force the globaltext pack id selected in Options. */
void ApplyLanguageIdOverride() noexcept;

/** 0x825E0A9C before: replace loaded globaltext entry pointers with embedded pt-BR strings. */
void PatchLoadedGlobalText() noexcept;

}  // namespace wos::hooks
