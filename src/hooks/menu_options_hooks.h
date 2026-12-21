// Built-in UIMainMenu OPTIONS item integration hooks.
// Injects an OPTIONS entry directly below CREDITS in the title's UIMainMenu and bridges confirm /
// back / show transitions with the in-game Options hub and native UIShellOptions.

#pragma once

#include <cstdint>

namespace wos::hooks {

inline constexpr int32_t kMainMenuOptionsSubpage = 7;

/** True once UIMainMenu::ctor has appended the built-in OPTIONS row below CREDITS. */
bool MainMenuHasOptionsItem() noexcept;

/** True while Main Menu is currently inside the built-in OPTIONS subpage (subpage == 7). */
bool IsMainMenuOptionsOpen() noexcept;

/** Clears the built-in OPTIONS subpage (if active) and returns Main Menu to row list (subpage 0). */
void CloseMainMenuOptions() noexcept;

/** True once IGO3DScrapbook_Options has appended the built-in PORT OPTIONS row. */
bool PauseMenuHasOptionsItem() noexcept;

/** True while Pause Menu's built-in PORT OPTIONS row has opened the port Options overlay. */
bool IsPauseOptionsOpen() noexcept;

/** Clears the Pause Menu PORT OPTIONS open flag when returning to the In-Game Pause Menu. */
void ClosePauseOptions() noexcept;

/** Queries live ~button QTE prompt detected by WoSOnParseTildeToken (0x825BC0C8). */
bool QueryLiveTildeQte(int64_t now_ms, int32_t* out_button_id,
                       const char** out_label = nullptr) noexcept;

/** True while a loading tip containing "Target-Lock"/"LOADING" was just rendered. */
bool IsLiveLoadingTipVisible(int64_t now_ms) noexcept;

/** Updates the Hor+ 3D camera aspect ratio applied ONLY at 0x8291B3C4 (leaves 2D 0x8206E73C 16:9). */
void SetCameraAspectOverride(float aspect) noexcept;
float GetCameraAspectOverride() noexcept;

}  // namespace wos::hooks
