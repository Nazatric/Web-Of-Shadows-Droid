// Runtime guest-memory sampler and controlled state accessors for Spider-Man: Web of Shadows.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "hooks/game_state_model.h"

namespace rex::kernel {
class GuestMemory;
class TitleRuntime;
}

namespace wos::hooks {

/** Samples all verified guest state addresses from the supplied memory view. */
GuestSnapshot SampleGuestSnapshot(const rex::kernel::GuestMemory& memory) noexcept;

/** Refreshes the cached snapshot from REX_GUEST_MEMORY() if a title is active. */
void RefreshProcessGameState() noexcept;

/** Clears cached state (call when unloading or shutting down the title). */
void ResetProcessGameState() noexcept;

/** Stores the runtime the achievements and diagnostics read from. Null when unloaded. */
void SetActiveTitleRuntime(rex::kernel::TitleRuntime* title) noexcept;

/** Latest cached UI mode derived from guest memory. */
GameUiMode CurrentGameUiMode() noexcept;

/** True when the guest pause menu is showing its OPTIONS tab. This is only a signal for the
 * overlay: opening the port menu also needs the player to move onto that tab (or press Y), so
 * pressing Start always shows the game's own pause menu. */
bool IsInOptionsMenu() noexcept;

/** Latest cached guest snapshot (used for UIMainMenu hit-testing and menu navigation). */
GuestSnapshot CurrentGuestSnapshot() noexcept;

/**
 * Patches the guest 16:9 aspect constant in .rdata (used by camera projection and viewport)
 * whenever the effective presentation aspect changes.
 */
void SyncGuestAspectRatio(float aspect) noexcept;

/** Reads/writes live OPT_GAMMA_CORRECTION on OptionsStruct (+0x6C) when profile data is ready. */
std::optional<float> ReadGuestGamma() noexcept;
bool WriteGuestGamma(float gamma) noexcept;

/** Reads/writes live Easy Swinging (+0x6B) and Controller Vibration (+0x7FE) in guest memory. */
std::optional<bool> ReadGuestEasySwinging() noexcept;
bool WriteGuestEasySwinging(bool enabled) noexcept;
std::optional<bool> ReadGuestVibration() noexcept;
bool WriteGuestVibration(bool enabled) noexcept;

/** One entry of the title's achievement catalog, as the runtime loaded it from the XDBF. */
struct AchievementEntry {
  std::string label;
  std::string description;
  uint32_t gamerscore = 0;
  bool unlocked = false;
};

/**
 * The title's achievements with unlock state. The list is cached for a few seconds, so calling it
 * every frame from the options menu is cheap. Empty before the title loads or when it has none.
 */
const std::vector<AchievementEntry>& ListAchievements();

/** Drops the achievement cache, so the next ListAchievements reflects a new unlock. */
void InvalidateAchievements();

}  // namespace wos::hooks
