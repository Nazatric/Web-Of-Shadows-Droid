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

/** Live QTE event emitted by IGO3DFaceButtonSystem hooks (Doc 03 §2, §4). */
enum class QteEventKind : uint8_t {
  kNone = 0,
  kShow = 1,          // ShowButton (0x82633698)
  kStyle = 2,         // SetButtonAnimStyle (0x825FF710)
  kRemove = 3,        // RemoveGameButton (0x82609F38)
  kClearAll = 4,      // ClearAllButtons (0x8260A010)
  kShowX = 5,         // ShowXOverButton (0x825FFCD8)
};

struct QteEvent {
  QteEventKind kind = QteEventKind::kNone;
  uint8_t loop = 0;
  uint8_t x_rejected = 0;
  uint8_t reserved = 0;
  int32_t btn_id = -1;
  int32_t serial = -1;
  int32_t anim_id = 0;
  int64_t timestamp_ms = 0;
};

/** Drains up to max_events pending QTE events from the lock-free SPSC ring. Returns count read. */
uint32_t DrainQteEvents(QteEvent* out_events, uint32_t max_events) noexcept;

struct LiveTildeQte {
  int32_t btn_id = -1;
  const char* label = nullptr;
};

/** Queries live ~button QTE prompt detected by WoSOnParseTildeToken (0x825B6CC8). */
bool QueryLiveTildeQte(int64_t now_ms, int32_t* out_button_id,
                       const char** out_label = nullptr) noexcept;

/** Queries ALL simultaneously-active ~button QTE prompts (multi-button QTEs). */
int QueryLiveTildeQtes(int64_t now_ms, LiveTildeQte* out, int max_out) noexcept;

/** True while a loading tip containing "Target-Lock"/"LOADING" was just rendered. */
bool IsLiveLoadingTipVisible(int64_t now_ms) noexcept;

/** Updates the Hor+ 3D camera aspect ratio applied at 0x8291439C/0x8291442C/0x82915FC4/0x82915FF8/0x829152B0/0x82914598/0x828A1D5C/0x8290B3FC. */
void SetCameraAspectOverride(float aspect) noexcept;
float GetCameraAspectOverride() noexcept;

}  // namespace wos::hooks
