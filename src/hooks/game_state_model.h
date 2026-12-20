#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace rex::kernel {
class GuestMemory;
}

namespace wos::hooks {

/** Coarse game UI phase derived from Xbox 360 guest memory. */
enum class GameUiMode : uint8_t {
  kUnknown = 0,     // Title memory not mapped or UIFrontEnd not initialized yet.
  kCutscene = 1,    // Bink FMV movie (.bik) or in-engine real-time cutscene playing.
  kStartScreen = 2, // Legal splash or Title "PRESS START" screen.
  kMenu = 3,        // Main Menu, Pause Menu, Map/Upgrades/Scrapbook, or Modal Dialog.
  kGameplay = 4,    // Active NYC free-roam / combat / web-swinging.
  kLoading = 5,     // Black fade curtain or level/area loading screen.
};

/** Fullscreen presentation & projection aspect policy. */
enum class AspectMode : uint8_t {
  kUltrawide = 0,    // True Hor+ 3D aspect matching landscape panel; FMVs unstretched 16:9.
  k16x9Classic = 1,  // Fixed 16:9 letterboxed presentation.
  kStretch = 2,      // Stretch 16:9 guest frame to fill the panel.
};

struct PresentAspectPlan {
  bool letterbox = true;
  std::string present_aspect = "16:9";
  float guest_aspect = 16.0f / 9.0f;
};

/**
 * Verified guest addresses in default.xex (flat virtual image base 0x82000000), observed by
 * static disassembly of wos_unpacked.pe.
 */
namespace guest_addrs {

inline constexpr uint32_t kGuestMin = 0x00010000u;
inline constexpr uint32_t kGuestMax = 0xFFFFFFFCu;

inline constexpr uint32_t kAspectRatio16x9Addr = 0x8206E73Cu;     // be_f32 (16/9, cam projection & viewport)
inline constexpr uint32_t kInvAspectRatio16x9Addr = 0x8203B0BCu;  // be_f32 (9/16 .rdata, copied at boot)
inline constexpr uint32_t kInvAspectRatioLiveAddr = 0x82CDB470u;  // be_f32 (9/16 .data live copy for UI/HUD)
inline constexpr uint32_t kProfileGlobalsAddr = 0x82D587B4u;   // +0x1B8 -> OptionWrapper* (+0x04 Options)
inline constexpr uint32_t kBinkStream = 0x82DBBDB4u;           // Active Bink audio/stream handle
inline constexpr uint32_t kIGOSystemFrontEnd = 0x82DBBF34u;    // *(g_IGOSystem + 0x2C) -> UIFrontEnd*
inline constexpr uint32_t kMoviePlayerPtr = 0x82DBE214u;       // MoviePlayer*, +0x04 == 1 while playing
inline constexpr uint32_t kCutsceneDebugOff = 0x82E06B5Fu;     // u8, non-zero disables cutscene check
inline constexpr uint32_t kCutsceneMgrPtr = 0x82F4E3E8u;       // CutsceneMgr*, +0x0C is playing flag
inline constexpr uint32_t kCutsceneActiveByte = 0x82F4E3F0u;   // u8 set on cutscene_start / cleared on stop
inline constexpr uint32_t kVideoGlobalsAddr = 0x82F6CB10u;     // +0x0A u8 IsWidescreen

inline constexpr uint32_t kWidgetFlagsOffset = 0x14u;          // IGO3DDialogWidget visibility bit 0
inline constexpr uint32_t kMovieStateOffset = 0x04u;
inline constexpr uint32_t kCutsceneMgrPlayingOffset = 0x0Cu;
inline constexpr uint32_t kVideoGlobalsWidescreenOffset = 0x0Au;

inline constexpr uint32_t kFrontEndDialogOffset = 0x0E8u;
inline constexpr uint32_t kFrontEndPauseRootOffset = 0x128u;
inline constexpr uint32_t kFrontEndMapMgrOffset = 0x12Cu;
inline constexpr uint32_t kFrontEndStartScreenOffset = 0x17Cu;
inline constexpr uint32_t kFrontEndLegalScreenOffset = 0x180u;
inline constexpr uint32_t kFrontEndMainMenuOffset = 0x184u;
inline constexpr uint32_t kFrontEndActiveOffset = 0x1E4u;
inline constexpr uint32_t kFrontEndStateOffset = 0x27Cu;

inline constexpr uint32_t kMapMgrFlagAOffset = 0x0Du;
inline constexpr uint32_t kMapMgrFlagBOffset = 0x8F90u;

// PauseRoot (UIFrontEnd + 0x128): +0x10..0x14 holds std::vector<Tab*> [Missions, Skills, Options],
// +0x30 is u8 shown flag (set by 0x82600810 Show, cleared by 0x82600ae0 Hide), +0x34 is i32
// active_tab_index (-1 when closed, 2 for ui_shell_options).
inline constexpr uint32_t kPauseRootTabsBeginOffset = 0x10u;
inline constexpr uint32_t kPauseRootTabsEndOffset = 0x14u;
inline constexpr uint32_t kPauseRootVisibleOffset = 0x30u;
inline constexpr uint32_t kPauseRootActiveTabOffset = 0x34u;
inline constexpr int32_t kPauseOptionsTabIndex = 2;

// UIMainMenu (UIFrontEnd + 0x184, vtable @ 0x82637b38):
inline constexpr uint32_t kMainMenuSelectedOffset = 0x194u;    // i32 selected index (0x8263ae84)
inline constexpr uint32_t kMainMenuActiveOffset = 0x19Cu;      // i32 active row/state (0x8263c1e8)
inline constexpr uint32_t kMainMenuSubpageOffset = 0x1A8u;     // i32 subpage (-1/0..5, 0x82637ef4)

// Options wrapper (+0x1B8 on *(kProfileGlobalsAddr)): +0x04 -> OptionsStruct*
inline constexpr uint32_t kProfileOptionsWrapperOffset = 0x1B8u;
inline constexpr uint32_t kOptionsWrapperStructOffset = 0x04u;
inline constexpr uint32_t kOptionsEasySwingingOffset = 0x6Bu;  // u8
inline constexpr uint32_t kOptionsGammaOffset = 0x6Cu;         // be_f32 OPT_GAMMA_CORRECTION

// Input/rumble manager global *(kVibrationStatePtrAddr) + kVibrationEnabledOffset (0x8273fa38/50)
inline constexpr uint32_t kVibrationStatePtrAddr = 0x82F51388u;
inline constexpr uint32_t kVibrationEnabledOffset = 0x7FEu;    // u8 (1 = on, 0 = off)

// World & level loading barrier addresses observed from wos_pe.exe disassembly.
inline constexpr uint32_t kGameSingletonPtr = 0x82F67430u;     // -> game*
inline constexpr uint32_t kGameMissionStateOffset = 0x118u;    // u32 (4 blocks LoadingScreen_Hide)
inline constexpr uint32_t kGameLoadStateOffset = 0x268u;       // u32 (0..6 load machine)
inline constexpr uint32_t kGameSubStateOffset = 0x290u;        // u32 (act pack substate)
inline constexpr uint32_t kFrontEndLoadMaskOffset = 0x2D4u;    // u32 written by 0x825b8eb8
inline constexpr uint32_t kWorldReadyByteAddr = 0x82CD8BC1u;   // u8 checked by 0x8282a778
inline constexpr uint32_t kFrontEndLoadFlagA = 0x82DBBD55u;    // u8 curtain/FE load gate
inline constexpr uint32_t kFrontEndLoadFlagB = 0x82DBBD56u;    // u8 Curtain_Show / Curtain_Hide gate
inline constexpr uint32_t kDistrictJobListHead = 0x82F4EFE8u;  // +0x04 head; node+0x10 == 1 busy

}  // namespace guest_addrs

struct GuestSnapshot {
  bool memory_ready = false;

  uint32_t movie_player_ptr = 0;
  uint32_t movie_state = 0;
  uint32_t bink_stream_handle = 0;

  uint8_t cutscene_active_byte = 0;
  uint8_t cutscene_debug_off = 0;
  uint32_t cutscene_mgr_ptr = 0;
  uint8_t cutscene_mgr_playing = 0;

  uint32_t frontend_ptr = 0;
  uint32_t frontend_state = 0;
  uint8_t frontend_active = 0;
  bool start_screen_visible = false;
  bool legal_screen_visible = false;
  bool main_menu_visible = false;
  bool dialog_visible = false;
  bool pause_widget_visible = false;
  uint8_t pause_visible_byte = 0;
  int32_t pause_active_tab = -1;
  bool in_options_menu = false;
  bool map_or_upgrade_visible = false;

  int32_t main_menu_subpage = -1;
  int32_t main_menu_scroll_top = 0;
  int32_t main_menu_selected = 0;
  int32_t main_menu_item_count = 0;

  uint32_t game_ptr = 0;
  uint32_t game_load_state = 0;
  uint32_t game_sub_state = 0;
  uint32_t game_mission_state = 0;
  uint8_t world_ready_byte = 0;
  uint8_t fe_load_flag_a = 0;
  uint8_t fe_load_flag_b = 0;
  uint32_t fe_load_mask = 0;
  uint32_t world_busy_nodes = 0;

  bool is_widescreen = false;
};

struct MenuTapAction {
  int dpad_steps = 0;       // Positive = D-pad Down, negative = D-pad Up
  bool send_confirm = false;
};

constexpr bool IsPlausibleGuestPtr(uint32_t addr) noexcept {
  return addr >= guest_addrs::kGuestMin && addr <= guest_addrs::kGuestMax && (addr & 3u) == 0u;
}

bool IsMoviePlaying(const GuestSnapshot& s) noexcept;
GameUiMode ClassifyGuestState(const GuestSnapshot& s) noexcept;
const char* GameUiModeName(GameUiMode mode) noexcept;

AspectMode ParseAspectMode(std::string_view text) noexcept;
const char* AspectModeName(AspectMode mode) noexcept;
PresentAspectPlan ComputePresentAspectPlan(AspectMode mode, bool movie_playing, bool fmv_fill,
                                           int32_t window_w, int32_t window_h) noexcept;

/**
 * Translates a normalized finger tap (nx, ny in [0, 1]) in kMenu mode into synthetic D-pad steps
 * and a confirm click when a known menu list is open.
 */
MenuTapAction ResolveMenuTapAction(const GuestSnapshot& s, float nx, float ny) noexcept;

}  // namespace wos::hooks
