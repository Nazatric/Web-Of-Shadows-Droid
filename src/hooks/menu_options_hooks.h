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

}  // namespace wos::hooks
