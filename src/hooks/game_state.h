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

/**
 * Applies customized in-game HUD widget positions/scales in guest memory with zero per-frame
 * allocation: patches the 5 verified 3D Radar viewport .rdata floats (0x8206E51C..0x8206E738)
 * and updates IGO3DWidget root transform nodes (pos_x/pos_y/scale + dirty_gen).
 */
void SyncGuestHudWidgets(const HudWidgetsConfig& cfg) noexcept;

/** Reads/writes live OPT_GAMMA_CORRECTION on OptionsStruct (+0x6C) when profile data is ready. */
std::optional<float> ReadGuestGamma() noexcept;
bool WriteGuestGamma(float gamma) noexcept;

/** Reads/writes live Easy Swinging (+0x6B) and Controller Vibration (+0x7FE) in guest memory. */
std::optional<bool> ReadGuestEasySwinging() noexcept;
bool WriteGuestEasySwinging(bool enabled) noexcept;
std::optional<bool> ReadGuestVibration() noexcept;
bool WriteGuestVibration(bool enabled) noexcept;

}  // namespace wos::hooks
