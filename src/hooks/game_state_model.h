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
inline constexpr uint32_t kCutsceneDebugOff = 0x82006B5Fu;     // u8 .rdata (0x00), non-zero disables cutscene check (0x8282af60)
inline constexpr uint32_t kCutsceneMgrPtr = 0x82F4E3E8u;       // CutsceneMgr*, +0x0C is playing flag
inline constexpr uint32_t kCutsceneActiveByte = 0x82F4E3F0u;   // u8 set on cutscene_start / cleared on stop
inline constexpr uint32_t kVideoGlobalsAddr = 0x82F6CB10u;     // +0x0A u8 IsWidescreen

inline constexpr uint32_t kWidgetFlagsOffset = 0x14u;          // IGO3DDialogWidget visibility bit 0
inline constexpr uint32_t kMovieStateOffset = 0x04u;
inline constexpr uint32_t kCutsceneMgrPlayingOffset = 0x0Cu;
inline constexpr uint32_t kVideoGlobalsWidescreenOffset = 0x0Au;

inline constexpr uint32_t kFrontEndHeroSpecialOffset = 0x0B8u;   // IGO3DSpecialMeterWidget* (0x82633508)
inline constexpr uint32_t kFrontEndDialogOffset = 0x0E8u;
inline constexpr uint32_t kFrontEndHeroHealthOffset = 0x0D8u;    // IGO3DHeroHealthWidget*
inline constexpr uint32_t kFrontEndHeroPortraitOffset = 0x0DCu;  // IGO3DHeroPortraitWidget*
inline constexpr uint32_t kFrontEndBossMeterOffset = 0x0E4u;     // IGO3DBossMeterSystem*
inline constexpr uint32_t kFrontEndRadarOffset = 0x108u;         // IGO3DRadarWidget*
inline constexpr uint32_t kFrontEndPauseRootOffset = 0x128u;
inline constexpr uint32_t kFrontEndMapMgrOffset = 0x12Cu;

// Verified Radar 3D viewport .rdata floats (ONLY read inside 0x828A1780 DrawRadarMap):
inline constexpr uint32_t kRadarCenterX4x3Addr = 0x8206E51Cu;   // 0.160f
inline constexpr uint32_t kRadarCenterXWideAddr = 0x8206E520u;  // 0.140f
inline constexpr uint32_t kRadarDiamHAddr = 0x8206E528u;        // 0.230f
inline constexpr uint32_t kRadarTopYAddr = 0x8206E734u;         // 0.698f
inline constexpr uint32_t kRadarBotYAddr = 0x8206E738u;         // 0.928f

// Verified IGO3DWidget transform node fields (0x825E6E20..0x825E6E90, 0x82607A40..0x82607B5C):
inline constexpr uint32_t kWidgetNodeOffset = 0x10u;            // node*
inline constexpr uint32_t kWidgetNodePosXOffset = 0x1Cu;        // f32
inline constexpr uint32_t kWidgetNodePosYOffset = 0x20u;        // f32
inline constexpr uint32_t kWidgetNodeScaleOffset = 0x34u;       // f32 uniform scale
inline constexpr uint32_t kWidgetNodeDirtyGenOffset = 0x94u;    // u32 dirty generation counter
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

// Verified player / suit / traversal / combat / summon / game-button addresses (from default.xex):
inline constexpr uint32_t kHeroWorldPtr = 0x82F51288u;          // *(0x82F51288)+0x120 -> player_entity*
inline constexpr uint32_t kHeroPlayerOffset = 0x120u;           // player_entity*
inline constexpr uint32_t kEntityCompContainerOffset = 0x1Cu;   // sparse-bitset component table
inline constexpr uint32_t kCompTableArrayOffset = 0x08u;        // Component** dense array
inline constexpr uint32_t kCompTableMaskOffset = 0x28u;         // u32 present-component bitmask
inline constexpr uint32_t kCompIdSpideyInterface = 11u;         // spiderman_rvb_player_interface
inline constexpr uint32_t kCompIdComboCounter = 19u;            // combo counter component
inline constexpr uint32_t kSpideyModeOffset = 0x244u;           // u32 mode (3 = swinging; 0x826613a8..0x826614cc)
inline constexpr uint32_t kSpideyFlag250Offset = 0x250u;        // u8 flag cleared w/ +0x251..+0x253 at 0x82660788
inline constexpr uint32_t kSpideySwingingByteOffset = 0x251u;   // u8 swinging flag
inline constexpr uint32_t kSpideyFlag252Offset = 0x252u;        // u8 flag cleared w/ +0x251..+0x253 at 0x82660788
inline constexpr uint32_t kSpideyFlag253Offset = 0x253u;        // u8 flag read/written at 0x826608d8/0x82660900
inline constexpr uint32_t kSpideySenseByteOffset = 0x410u;      // u8 spider_senses_on (+0x3FC + 0x14)
inline constexpr uint32_t kSpideyBlackSuitByteOffset = 0x530u;  // u8 is_in_rvb_black_mode (0x8265cb78)
inline constexpr uint32_t kSpideySuitLockedByteOffset = 0x532u; // u8 is_suit_mode_locked (0x8265d060)
inline constexpr uint32_t kSpideyZLockEntityOffset = 0x71Cu;    // u32 zlock entity (0x828e5828)
inline constexpr uint32_t kSpideyPropToThrowOffset = 0x750u;    // u32 prop handle (0x8265cff0)
inline constexpr uint32_t kComboCounterOffset = 0x28u;          // i32 combo count (0x82795afc)
inline constexpr uint32_t kSummonMgrPtr = 0x82F4F970u;          // *(0x82F4F970) (0x82790f88)
inline constexpr uint32_t kSummonActiveOffset = 0x14u;          // u32 active summon actor
inline constexpr uint32_t kSummonCanOffset = 0x48u;             // u8 can_summon flag
inline constexpr uint32_t kFrontEndGameButtonsOffset = 0x124u;  // IGO3DFaceButtonSystem* (0x827bf8bc)
inline constexpr uint32_t kGameButtonWidgetIdOffset = 0x154u;   // i32 ui_button_xe_* ID (0..11)

// Verified HUD/Portrait visibility gate from IGO3DHeroPortraitWidget[2] (0x825d7cc8..0x825d7d04):
//   portrait_visible = (mgr != 0) && (*(mgr+0x4C + 0x144) != 0) && (*(mgr+0x50) == 0).
inline constexpr uint32_t kHudMgrPtrAddr = 0x82F4FFD8u;
inline constexpr uint32_t kHudMgrSub4COffset = 0x4Cu;
inline constexpr uint32_t kHudMgrHideByteOffset = 0x50u;
inline constexpr uint32_t kHudSub4CPortraitVisOffset = 0x144u;

// Exact 0..11 ui_button_xe_* IDs from boot initializer 0x82b9a784:
inline constexpr int32_t kGameBtnA = 0;
inline constexpr int32_t kGameBtnY = 1;
inline constexpr int32_t kGameBtnX = 2;
inline constexpr int32_t kGameBtnB = 3;
inline constexpr int32_t kGameBtnLB = 4;
inline constexpr int32_t kGameBtnRB = 5;
inline constexpr int32_t kGameBtnLT = 6;
inline constexpr int32_t kGameBtnRT = 7;
inline constexpr int32_t kGameBtnLS = 8;
inline constexpr int32_t kGameBtnRS = 9;
inline constexpr int32_t kGameBtnDPad = 10;
inline constexpr int32_t kGameBtnArrow = 11;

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

  // Verified live gameplay context fields (null-checked from player_entity / IGO3DFaceButtonSystem).
  bool gameplay_state_valid = false;
  bool is_black_suit = false;
  bool is_suit_locked = false;
  bool is_swinging = false;
  bool is_wall_crawling = false;
  bool is_airborne = false;        // Free-fall / jump / web-strike (spidey_mode 5 or 26).
  uint32_t spidey_mode = 0;
  uint8_t spidey_flag_250 = 0;
  uint8_t spidey_flag_252 = 0;
  uint8_t spidey_flag_253 = 0;
  bool spider_sense_active = false;
  bool is_locked_on = false;
  bool is_carrying_prop = false;
  int32_t combo_count = 0;
  bool can_summon = false;
  bool ally_active = false;
  bool qte_active = false;
  bool qte_in_cutscene = false;    // True when an interactive QTE overrides cs=1/1 (e.g. save civilians).
  bool qte_banner_active = false;  // Active fe+0x130 overlay/tutorial/QTE banner (fe_load_mask bit 0x08).
  bool loading_tip_active = false; // Live loading-screen tip detected via WoSOnParseTildeToken.
  bool hud_mgr_valid = false;      // True when *(0x82F4FFD8) & +0x4C resolved cleanly.
  bool hud_visible = true;         // Diagnostic from 0x825D7CC8 (b144!=0 && b50==0).
  bool hud_vis_ever_observed_true = false;  // Anti-hijack guard: MUST be true before hud_vis==0 hides gameplay!
  uint32_t hud_mgr_ptr = 0;
  uint32_t hud_sub4c_ptr = 0;
  uint32_t hud_raw_144 = 0;
  uint32_t hud_raw_50 = 0;
  uint8_t hud_b144 = 1;
  uint8_t hud_b50 = 0;
  int32_t qte_button_id = -1;      // 0..11 (kGameBtn*), -1 when none active
  const char* qte_label = nullptr; // Concise action label (e.g. "WEB-ZIP", "SAVE", "WEB SHOT")
  uint32_t qte_widget_flags = 0;   // Raw flags from active IGO3DFaceButtonSystem widget for diagnostics.
  bool story_choice_active = false;
  bool map_unlocked = false;       // False during Prelude / locked states (verified mission 4 locked).
  bool special_ready = false;      // False until real special-attack unlock/meter is verified.
};

struct MenuTapAction {
  int dpad_steps = 0;       // Positive = D-pad Down, negative = D-pad Up
  bool send_confirm = false;
};

struct HudWidgetTransform {
  float x = 0.0f;      // Normalized screen center X [0, 1]
  float y = 0.0f;      // Normalized screen center Y [0, 1]
  float scale = 1.0f;  // Scale multiplier [0.6, 1.6]
};

struct HudWidgetsConfig {
  HudWidgetTransform minimap{0.095f, 0.175f, 0.95f};  // Default: Top-Left (clear of left thumb)
  HudWidgetTransform health{0.795f, 0.870f, 1.00f};   // Default: Native bottom-right (portrait/health/special)
  HudWidgetTransform boss_bar{0.500f, 0.088f, 1.00f}; // Default: Top-Center (clear of Minimap & FPS)
};

constexpr bool IsPlausibleGuestPtr(uint32_t addr) noexcept {
  return addr >= guest_addrs::kGuestMin && addr <= guest_addrs::kGuestMax && (addr & 3u) == 0u;
}

bool IsMoviePlaying(const GuestSnapshot& s) noexcept;
GameUiMode ClassifyGuestState(const GuestSnapshot& s) noexcept;
const char* GameUiModeName(GameUiMode mode) noexcept;

enum class TildePromptKind : uint8_t {
  kNone = 0,        // Passive tutorial / menu legend / unrelated string.
  kLoadingTip = 1,  // Loading-screen tip (must classify as kLoading, never kQte).
  kQte = 2,         // Interactive QTE / slow-mo / boss / vehicle / grapple / choice prompt.
};

/**
 * Classifies a ~button tutorial/prompt sentence from default.xex ParseTildeToken (0x825B6CC8).
 * Pure function so mission-2+ prompts ("Press ~circle to grab and throw a vehicle") and passive
 * tutorials ("Press ~square to attack enemies on the ground") are unit-tested directly.
 */
TildePromptKind ClassifyTildePrompt(std::string_view sentence, std::string_view token,
                                    int32_t* out_button_id = nullptr,
                                    const char** out_label = nullptr) noexcept;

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
