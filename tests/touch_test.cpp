// Tests for the touch model with the standard library only: JSON round trips, layout defaults and
// merging, pointer-to-pad mapping with multiple fingers. Run with ctest (-DWOS_BUILD_TESTS=ON) or
// directly: c++ -std=c++23 -Isrc tests/touch_test.cpp src/touch/json.cpp src/touch/layout.cpp
// src/touch/state.cpp && ./a.out

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "touch/controller_mode.h"
#include "touch/json.h"
#include "touch/layout.h"
#include "touch/log.h"
#include "touch/sprites.h"
#include "touch/state.h"
#include "touch/wos_touch_sprites.h"

namespace {

int g_failures = 0;
std::string g_last_diag;

void CaptureDiag(std::string_view message) { g_last_diag = message; }

void Check(bool condition, const char* what) {
  if (!condition) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

void CheckNear(float a, float b, float tolerance, const char* what) {
  Check(std::fabs(a - b) <= tolerance, what);
}

void TestJson() {
  const auto parsed = wos::touch::json::Parse(
      R"({"a": 1.5, "b": [true, null, "x\"y", {"c": -2}], "d": "\u00e9"})");
  Check(parsed.value.has_value(), "json parses");
  Check(parsed.value->IsObject(), "json root is an object");
  CheckNear((*parsed.value)["a"].AsNumber(), 1.5, 1e-9, "number member");
  Check((*parsed.value)["b"].IsArray() && (*parsed.value)["b"].AsArray().size() == 4, "array size");
  Check((*parsed.value)["b"].AsArray()[0].AsBool(), "bool member");
  Check((*parsed.value)["b"].AsArray()[1].IsNull(), "null member");
  Check((*parsed.value)["b"].AsArray()[2].AsString() == "x\"y", "escaped string");
  Check((*parsed.value)["b"].AsArray()[3]["c"].AsNumber() == -2.0, "nested object");
  Check((*parsed.value)["d"].AsString() == "\xc3\xa9", "\\u escape to UTF-8");
  Check((*parsed.value)["missing"].IsNull(), "missing member is null");
  Check(!wos::touch::json::Parse("{\"a\":}").value.has_value(), "malformed json rejected");
  Check(!wos::touch::json::Parse("[1] 2").value.has_value(), "trailing text rejected");
  Check(wos::touch::json::Write(*parsed.value) ==
            R"({"a":1.5,"b":[true,null,"x\"y",{"c":-2}],"d":"é"})",
        "json writes back minified");
}

void TestLayout() {
  using namespace wos::touch;
  const Layout layout = DefaultLayout();
  Check(layout.version == kCurrentLayoutVersion && layout.version == 7, "default layout is v7");
  Check(layout.controls.size() == 16, "default v7 layout has 16 non-duplicate controls (no rstick/wall/sprint dupes)");
  Check(layout.Find("boost") != nullptr && layout.Find("boost")->button == kA, "Jump/Boost = A");
  Check(layout.Find("lstick")->IsStick() && layout.Find("rstick") == nullptr,
        "only left stick exists; camera is direct touch-drag");
  Check(layout.Find("sense")->kind == ControlKind::kLeftTrigger, "Spider-Sense = LT");
  Check(layout.Find("attack")->button == kX && layout.Find("strike")->button == kY &&
            layout.Find("shot")->button == kB,
        "Attack=X, Strike=Y, Shot/Grab=B");
  Check(layout.Find("swing")->kind == ControlKind::kRightTrigger, "Web Swing = analog RT");
  Check(layout.Find("climb")->button == kLeftShoulder &&
            layout.Find("shield")->button == kRightShoulder &&
            layout.Find("wall") == nullptr &&
            layout.Find("sprint") == nullptr,
        "shoulders mapped (no duplicate wall/sprint buttons)");
  Check(layout.Find("suit")->button == kLeftThumb, "Suit switch = L3");
  Check(layout.Find("pause")->button == kStart && layout.Find("map")->button == kBack,
        "system buttons");
  const Control* lstick = layout.Find("lstick");
  Check(lstick && lstick->floating && lstick->zone.Contains(0.15f, 0.6f) &&
            !lstick->zone.Contains(0.75f, 0.6f),
        "the left stick floats over the left movement zone");
  auto manifest_slot_for = [](std::string name) -> std::string {
    if (name == "icon_suit_red" || name == "icon_suit_black") return "icon_suit_switch";
    if (name == "icon_map") return "icon_map_upgrades";
    if (name == "icon_throw") return "icon_shot";
    if (name == "icon_call") return "icon_talk";
    if (name == "icon_dismiss") return "icon_reject_x";
    if (name == "icon_dpad_arrow") return "icon_next";
    if (name == "icon_camera") return "icon_sense";
    if (name == "icon_repeat") return "icon_confirm";
    if (name == "icon_kick") return "icon_attack";
    if (name == "icon_mission") return "icon_map_upgrades";
    return name;
  };
  for (const Control& c : layout.controls) {
    for (const Control& d : layout.controls) {
      Check(&c == &d || c.id != d.id, "control ids are unique");
    }
    const std::string slot = manifest_slot_for(c.sprite);
    const bool vector_ok = c.sprite == "icon_pause";
    Check(vector_ok || wos_sprites::Find(slot + "__classic") != nullptr,
          "every default control sprite resolves to a packed dual-suit manifest icon");
  }
  for (const char* legacy : {"plate_default", "plate_primary", "plate_prompt", "plate_qte",
                             "ring_solid", "icon_pause", "icon_throw", "icon_swipe",
                             "icon_call", "icon_dismiss", "stick_base", "stick_thumb",
                             "icon_kick__classic", "icon_mission__classic",
                             "icon_add_plus__classic"}) {
    Check(wos_sprites::Find(legacy) == nullptr, "legacy touch sprite removed from shipped atlas");
  }
  Check(sprites::Find("icon_prev") != nullptr && sprites::Find("icon_next") != nullptr &&
            sprites::Find("icon_video") != nullptr && sprites::Find("icon_game_start") != nullptr &&
            sprites::Find("icon_cog") != nullptr &&
            sprites::Find("icon_free_settings") != nullptr &&
            sprites::Find("icon_free_gamepad") != nullptr &&
            sprites::Find("icon_free_camera") != nullptr &&
            sprites::Find("icon_free_shield") != nullptr,
        "SVG-rasterized menu and curated PNG Light HUD/Options icons exist in atlas");
  Check(sprites::Find("button_circle")->w == 256 && sprites::Find("joystick_circle_pad_d")->w == 512 &&
            sprites::Find("icon_wos_swing")->w == 256,
        "sprites are high-DPI vector resolution (256px buttons/icons, 512px stick pads)");
  Check(sprites::GlyphColor("A") == 0x6CCB5F && sprites::GlyphColor("B") == 0xEB5345 &&
            sprites::GlyphColor("X") == 0x4A8DF0 && sprites::GlyphColor("Y") == 0xF2C33C,
        "face button glyph colours");
  Check(sprites::GlyphColor("SWING") == 0xFFFFFF && sprites::GlyphFor("nothing") == "", "unknown labels");
  Check(sprites::Find("no_such_sprite") == nullptr, "unknown sprite");
  Check(!sprites::All().empty() && sprites::kAtlasWidth > 0 && sprites::kAtlasHeight > 0, "atlas table");

  Layout modified = layout;
  modified.left_handed = true;
  modified.Find("attack")->opacity = 0.55f;
  modified.Find("map")->visible = false;
  const std::string text = LayoutToJson(modified);
  const auto back = LayoutFromJson(text);
  Check(back.has_value(), "layout json parses");
  Check(back->version == 7 && back->left_handed, "v7 version and left_handed survive");
  Check(back->controls.size() == layout.controls.size(), "layout round trip keeps the controls");
  CheckNear(back->Find("attack")->opacity, 0.55f, 1e-4f, "per-button opacity survives");
  Check(!back->Find("map")->visible, "per-button visible survives");
  Check(text.find("\"floating\":true") != std::string::npos && text.find("\"zone\"") != std::string::npos,
        "floating sticks and zones are written");
  for (const Control& c : modified.controls) {
    const Control* other = back->Find(c.id);
    Check(other != nullptr, "control survives the round trip");
    if (other) {
      Check(other->kind == c.kind && other->button == c.button, "kind and button survive");
      Check(other->label == c.label && other->sprite == c.sprite, "label and sprite survive");
      Check(other->floating == c.floating && other->zone.x0 == c.zone.x0 && other->zone.x1 == c.zone.x1,
            "floating and zone survive");
      CheckNear(other->x, c.x, 1e-6, "x survives");
      CheckNear(other->y, c.y, 1e-6, "y survives");
      CheckNear(other->radius, c.radius, 1e-6, "radius survives");
    }
  }

  // A partial v4 document keeps the defaults for what it does not say.
  const auto partial = LayoutFromJson(R"({"version":7,"controls":[{"id":"boost","x":0.5,"y":0.5,"opacity":0.4}]})");
  Check(partial.has_value(), "partial v4 layout parses");
  Check(partial->controls.size() == layout.controls.size(), "partial layout fills the defaults");
  CheckNear(partial->Find("boost")->x, 0.5f, 1e-6, "partial layout applies its values");
  CheckNear(partial->Find("boost")->opacity, 0.4f, 1e-6, "partial layout applies opacity");
  Check(partial->Find("boost")->button == kA, "partial layout keeps the button");
  Check(!LayoutFromJson("[]").has_value(), "a non-object is not a layout");
  Check(!LayoutFromJson("garbage").has_value(), "garbage is not a layout");
}

void TestState() {
  using namespace wos::touch;
  ControlState state;
  state.SetLayout(DefaultLayout());
  const float w = 2400.0f;
  const float h = 1080.0f;
  const float m = std::min(w, h);
  state.SetWindowSize(w, h);

  // Before the window size is known nothing registers.
  ControlState unsized;
  unsized.SetLayout(DefaultLayout());
  unsized.PointerDown(99, 0.5f * w, 0.5f * h);
  Check(unsized.PointerTarget(99).empty(), "no window size, no hits");

  Check(state.Read().buttons == 0, "idle pad is neutral");

  const Layout layout = state.GetLayout();  // a copy: Find points into it
  const Control& a = *layout.Find("boost");
  const Control& lstick = *layout.Find("lstick");
  const Control& b = *layout.Find("shot");

  // One finger on A, one on the left stick, moved up and right, one on B: three pointers.
  state.PointerDown(1, a.x * w, a.y * h);
  PadState s = state.Read();
  Check(s.buttons == kA, "A press");

  state.SetDeadzoneCompensate(false);
  state.SetStickCurve(StickCurve::kLinear);
  state.PointerDown(2, lstick.x * w, lstick.y * h);
  state.PointerMove(2, lstick.x * w + lstick.radius * m, lstick.y * h - lstick.radius * m);
  s = state.Read();
  Check(s.buttons == kA, "stick pointer does not press buttons");
  // Radial circular deadzone rescales magnitude (1.0 -> 1.0), preserving true diagonal unit vector
  // (1/sqrt2, 1/sqrt2) instead of clipping diagonals with a square axial deadzone.
  const float expected = std::sqrt(0.5f);
  CheckNear(s.thumb_lx / 32767.0f, expected, 0.01, "left stick x, clamped to the circle");
  CheckNear(s.thumb_ly / 32767.0f, expected, 0.01, "left stick y points up on screen");
  Check(s.thumb_rx == 0 && s.thumb_ry == 0, "right stick idle");
  state.SetDeadzoneCompensate(true);
  state.SetStickCurve(StickCurve::kBalanced);

  state.PointerDown(3, b.x * w, b.y * h);
  s = state.Read();
  Check(s.buttons == (kA | kB), "two buttons held together");

  state.PointerUp(1);
  s = state.Read();
  Check(s.buttons == kB, "releasing A keeps B");
  Check(state.PointerTarget(2) == "lstick", "stick pointer still tracked");

  state.PointerUp(2);
  s = state.Read();
  Check(s.thumb_lx == 0 && s.thumb_ly == 0, "stick returns to center");

  // A second finger on a stick the first one holds is ignored, and the first keeps control.
  state.PointerDown(4, lstick.x * w, lstick.y * h);
  state.PointerDown(5, lstick.x * w + 10, lstick.y * h);
  state.PointerMove(5, lstick.x * w - lstick.radius * m, lstick.y * h);
  Check(state.Read().thumb_lx == 0, "second stick finger ignored");
  state.PointerMove(4, lstick.x * w - lstick.radius * m, lstick.y * h);
  Check(state.Read().thumb_lx < -30000, "first stick finger still drives it");

  // Deadzone.
  state.PointerMove(4, lstick.x * w + lstick.radius * m * 0.1f, lstick.y * h);
  Check(state.Read().thumb_lx == 0, "small stick offsets are inside the deadzone");

  state.ReleaseAll();
  s = state.Read();
  Check(s.buttons == 0 && s.thumb_lx == 0, "release all is neutral");

  // Multi-touch: hold Swing (RT) with finger 1 while pressing Attack (X) with finger 2.
  const Control& swing_btn = *layout.Find("swing");
  const Control& attack_btn = *layout.Find("attack");
  state.PointerDown(10, swing_btn.x * w, swing_btn.y * h);
  s = state.Read();
  Check(s.right_trigger == 255 && s.buttons == 0, "swing asserts RT alone");

  state.PointerDown(11, attack_btn.x * w, attack_btn.y * h);
  s = state.Read();
  Check(s.right_trigger == 255 && (s.buttons & kX) == kX,
        "holding swing (RT) + pressing attack (X) asserts BOTH simultaneously");

  state.PointerUp(11);
  s = state.Read();
  Check(s.right_trigger == 255 && (s.buttons & kX) == 0,
        "releasing attack keeps swing (RT) held until finger 1 lifts");

  state.PointerUp(10);
  s = state.Read();
  Check(s.right_trigger == 0 && s.buttons == 0,
        "releasing swing returns RT and buttons to neutral");

  // Duplicate pointer ID reuse must not leak a stuck button count.
  state.PointerDown(12, swing_btn.x * w, swing_btn.y * h);
  state.PointerDown(12, attack_btn.x * w, attack_btn.y * h);
  s = state.Read();
  Check(s.right_trigger == 0 && (s.buttons & kX) == kX,
        "reused pointer ID cleanly releases previous button before pressing new one");
  state.PointerUp(12);
  s = state.Read();
  Check(s.right_trigger == 0 && s.buttons == 0,
        "releasing reused pointer ID leaves zero stuck inputs");

  // Triggers.
  const Control& lt = *layout.Find("sense");
  state.PointerDown(6, lt.x * w, lt.y * h);
  s = state.Read();
  Check(s.left_trigger == 255 && s.right_trigger == 0 && s.buttons == 0, "left trigger");
  state.PointerUp(6);

  // Touch in empty left area hits nothing; small control wins; direct screen-drag camera works
  // anywhere on the right/center area without spawning a right stick.
  const Control& suit = *layout.Find("suit");
  state.PointerDown(7, 0.30f * w, 0.08f * h);
  Check(state.PointerTarget(7).empty(), "empty top-center area hits nothing");
  state.PointerUp(7);
  state.PointerDown(8, suit.x * w, suit.y * h);
  Check(state.PointerTarget(8) == "suit", "small control is hit");
  state.PointerUp(8);

  const float fx = 0.60f * w;
  const float fy = 0.50f * h;
  state.PointerDown(10, fx, fy, 5000);
  Check(state.PointerTarget(10) == "camera", "right-side empty area claims direct camera drag");
  s = state.ReadAt(5005);
  Check(s.thumb_rx == 0 && s.thumb_ry == 0, "camera drag starts neutral before finger moves");
  state.PointerMove(10, fx + 0.08f * m, fy, 5010);
  s = state.ReadAt(5015);
  Check(s.thumb_rx > 30000 && s.buttons == 0, "camera follows direct touch drag");
  Check(state.PointerTarget(10) == "camera", "camera keeps its finger");
  // A second finger does not steal direct camera drag.
  state.PointerDown(11, 0.58f * w, 0.42f * h, 5020);
  Check(state.PointerTarget(11).empty(), "one finger per camera drag");
  state.PointerUp(11, 5025);
  state.PointerUp(10, 5030);
  s = state.ReadAt(5035);
  Check(s.thumb_rx == 0, "camera returns to zero immediately on finger lift");
  // Far-left empty area outside lstick zone does not claim camera.
  state.PointerDown(12, 0.25f * w, 0.15f * h, 5040);
  Check(state.PointerTarget(12).empty(), "far-left top area is not camera");
  state.PointerUp(12, 5045);

  // Disabled: nothing registers.
  state.SetEnabled(false);
  state.PointerDown(9, a.x * w, a.y * h);
  Check(state.Read().buttons == 0, "disabled pad stays neutral");
  state.SetEnabled(true);

  // Configurable deadzone & camera drag sensitivity.
  state.SetStickDeadzone(0.10f);
  state.PointerDown(13, lstick.x * w, lstick.y * h);
  state.PointerMove(13, lstick.x * w + lstick.radius * m * 0.15f, lstick.y * h);
  Check(state.Read().thumb_lx > 0, "lowered deadzone accepts 15% stick tilt");
  state.PointerUp(13);
  state.SetStickDeadzone(ControlState::kStickDeadzone);

  state.SetCameraSensitivity(2.0f);
  state.PointerDown(14, 0.60f * w, 0.50f * h, 5100);
  state.PointerMove(14, 0.60f * w + 0.04f * m, 0.50f * h, 5110);
  Check(state.ReadAt(5110).thumb_rx > 32000, "2.0x camera sensitivity saturates in half distance");
  state.PointerUp(14, 5120);
  state.SetCameraSensitivity(1.0f);

  // Editing layout suppresses pad output while buttons are being dragged.
  state.SetEditingLayout(true);
  state.PointerDown(15, a.x * w, a.y * h);
  Check(state.Read().buttons == 0, "editing layout pauses pad output");
  state.SetEditingLayout(false);

  // The draw snapshot reflects the default context (climb/wall/sprint/talk hidden).
  const DrawList list = state.Snapshot();
  Check(!list.items.empty() && list.items.size() < 18, "default context hides contextual controls");
  CheckNear(list.items.front().radius, lstick.radius * m, 1e-3, "snapshot radius in pixels");
}

void TestContextUiModes() {
  using namespace wos::touch;
  using namespace wos::hooks;

  ControlState state;
  state.SetLayout(DefaultLayout());
  const float w = 2400.0f;
  const float h = 1080.0f;
  state.SetWindowSize(w, h);

  // 1. Start Screen: tapping anywhere (outside handle) pulses Start.
  GuestSnapshot start_snap{};
  start_snap.memory_ready = true;
  start_snap.start_screen_visible = true;
  state.SetUiContext(GameUiMode::kStartScreen, start_snap, 1000);
  Check(state.SnapshotAt(1000).ui_pills.size() == 1, "start screen exposes prompt pill");

  // No corner "..." icon blocking Start Screen taps; UI blocker rect still shields Options cards.
  state.SetUiBlockerRect(0.55f, 0.15f, 0.96f, 0.90f);
  state.PointerDown(1, 0.70f * w, 0.50f * h, 1010);
  state.PointerUp(1, 1030);
  Check(state.ReadAt(1035).buttons == 0, "overlay blocker shields touches inside Options panel");
  state.SetUiBlockerRect(0.0f, 0.0f, 0.0f, 0.0f);

  // Tapping anywhere (including top-left) on "PRESS START" fires Start | A pulse.
  state.PointerDown(2, 0.02f * w, 0.02f * h, 1100);
  state.PointerUp(2, 1120);
  Check((state.ReadAt(1130).buttons & (kStart | kA)) == (kStart | kA),
        "start screen tap pulses kStart | kA anywhere on screen");
  Check(state.ReadAt(1300).buttons == 0, "kStart pulse auto-releases");

  // 2. Menu mode: Main Menu exposes D-Pad + Back + Storage (Y) + Select (A) without Tab clutter.
  GuestSnapshot menu_snap{};
  menu_snap.memory_ready = true;
  menu_snap.main_menu_visible = true;
  menu_snap.main_menu_subpage = 0;
  menu_snap.main_menu_item_count = 5;
  menu_snap.main_menu_selected = 0;
  state.SetUiContext(GameUiMode::kMenu, menu_snap, 2000);
  const auto menu_pills = state.SnapshotAt(2000).ui_pills;
  Check(menu_pills.size() == 7,
        "main menu exposes 4 D-pad arrows, Back, Storage (Y), and Select (A)");

  auto find_pill = [](const std::vector<UiPill>& pills, std::string_view id) -> const UiPill* {
    for (const UiPill& p : pills) {
      if (p.id == id) return &p;
    }
    return nullptr;
  };
  Check(find_pill(menu_pills, "ui_menu_tab_prev") == nullptr,
        "main menu hides irrelevant Pause tabs");
  Check(find_pill(menu_pills, "ui_menu_storage") != nullptr,
        "main menu exposes Storage (Y) button");

  // Quick tap on Back registers immediately on PointerDown, holds minimum pulse, leaves press_flash.
  const UiPill* back_pill = find_pill(menu_pills, "ui_menu_back");
  Check(back_pill != nullptr, "menu Back pill present");
  if (back_pill) {
    state.PointerDown(3, back_pill->nx * w, back_pill->ny * h, 2010);
    Check((state.ReadAt(2012).buttons & kB) != 0, "menu Back asserts kB immediately on down");
    state.PointerUp(3, 2025);
    Check((state.ReadAt(2050).buttons & kB) != 0, "quick tap on Back retains minimum pulse");
    const auto flash_snap = state.SnapshotAt(2090);
    const UiPill* flashed = find_pill(flash_snap.ui_pills, "ui_menu_back");
    Check(flashed != nullptr && flashed->press_flash > 0.2f,
          "menu pill retains visible press_flash after release");
    Check(state.ReadAt(2200).buttons == 0, "Back pulse clears cleanly");
    const auto faded_snap = state.SnapshotAt(2300);
    const UiPill* faded = find_pill(faded_snap.ui_pills, "ui_menu_back");
    Check(faded != nullptr && faded->press_flash == 0.0f, "press_flash decays back to zero");
  }

  // Rapid double-tap on Select (A) produces two edges separated by a clean zero gap.
  if (const UiPill* sel = find_pill(menu_pills, "ui_menu_confirm")) {
    state.PointerDown(30, sel->nx * w, sel->ny * h, 2320);
    state.PointerUp(30, 2335);
    Check((state.ReadAt(2340).buttons & kA) != 0, "first Select tap asserts kA");
    state.PointerDown(31, sel->nx * w, sel->ny * h, 2360);
    state.PointerUp(31, 2375);
    Check(state.ReadAt(2380).buttons == 0, "re-tap inserts clean release gap");
    Check((state.ReadAt(2415).buttons & kA) != 0, "second Select tap rises cleanly");
    Check(state.ReadAt(2600).buttons == 0, "second Select tap releases cleanly");
  }

  // Main menu D-pad down arrow works directly.
  if (const UiPill* dp_down = find_pill(menu_pills, "ui_menu_dp_down")) {
    state.PointerDown(32, dp_down->nx * w, dp_down->ny * h, 2620);
    Check((state.ReadAt(2625).buttons & kDPadDown) != 0, "Kenney menu D-pad down asserts kDPadDown");
    state.PointerUp(32, 2650);
    Check(state.ReadAt(2800).buttons == 0, "D-pad down clears cleanly");
  }

  // Pause menu context reveals < Tab (LT) and Tab > (RT) pills while keeping D-pad, Back, Select.
  GuestSnapshot pause_snap{};
  pause_snap.memory_ready = true;
  pause_snap.pause_widget_visible = true;
  state.SetUiContext(GameUiMode::kMenu, pause_snap, 2820);
  const auto pause_pills = state.SnapshotAt(2820).ui_pills;
  const UiPill* tab_prev = find_pill(pause_pills, "ui_menu_tab_prev");
  const UiPill* tab_next = find_pill(pause_pills, "ui_menu_tab_next");
  Check(pause_pills.size() == 11 && tab_prev != nullptr && tab_next != nullptr &&
            find_pill(pause_pills, "ui_menu_lb") != nullptr &&
            find_pill(pause_pills, "ui_menu_rb") != nullptr &&
            find_pill(pause_pills, "ui_menu_auto_upgrade") != nullptr,
        "pause menu exposes < Tab, Tab >, LB, RB, and Auto-Upg pills");
  {
    // Regression for the device audit: a hidden row must not be clickable. While the row is hidden
    // a tap on the D-pad position has to leave the title untouched.
    state.PointerDown(43, 0.115f * w, 0.684f * h, 2860);
    state.PointerUp(43, 2862);
    state.SetUiPillsVisible(false);
    state.PointerDown(44, 0.115f * w, 0.684f * h, 2864);
    Check(state.ReadAt(2866).buttons == 0, "hidden pill row swallows taps instead of pulsing");
    state.PointerUp(44, 2868);
    Check(state.SnapshotAt(2870).ui_pills.empty(), "hidden pill row publishes no hit targets");
    state.SetUiPillsVisible(true);
  }
  if (tab_prev && tab_next) {
    state.PointerDown(40, tab_prev->nx * w, tab_prev->ny * h, 2825);
    Check(state.ReadAt(2830).left_trigger == 255, "< Tab emits LT trigger");
    state.PointerUp(40, 2835);
    state.PointerDown(41, tab_next->nx * w, tab_next->ny * h, 2840);
    Check(state.ReadAt(2842).right_trigger == 255, "Tab > emits RT trigger");
    state.PointerUp(41, 2844);
  }

  // Restore main menu snapshot for direct item tap & swipe checks.
  state.SetUiContext(GameUiMode::kMenu, menu_snap, 2850);

  // Tap the 4th menu row (index 3, y = 0.673 in the even 0.598 + 0.025*i grid) from selected=0
  // -> steps down 3 times, then kA.
  state.PointerDown(4, 0.30f * w, 0.673f * h, 2900);
  state.PointerUp(4, 2910);
  std::vector<uint16_t> menu_sequence;
  for (int i = 0; i < 24; ++i) {
    menu_sequence.push_back(state.ReadAt(2920 + i * 60).buttons);
  }
  int down_runs = 0;
  bool prev_down = false;
  bool saw_confirm = false;
  for (uint16_t buttons : menu_sequence) {
    const bool down = (buttons & kDPadDown) != 0;
    if (down && !prev_down) {
      ++down_runs;
    }
    if ((buttons & kA) != 0) {
      saw_confirm = true;
    }
    prev_down = down;
  }
  uint16_t last_nonzero = 0;
  for (uint16_t buttons : menu_sequence) {
    if (buttons != 0) {
      last_nonzero = buttons;
    }
  }
  Check(down_runs == 3, "menu tap queues one DPadDown per row, separated by releases");
  Check(saw_confirm, "menu tap ends with kA confirm");
  Check((last_nonzero & kA) != 0, "kA confirm is the last edge of the menu tap");
  Check(menu_sequence.back() == 0, "menu tap sequence completes cleanly");

  // Swipe up in menu -> queues DPadUp without kA confirm.
  state.PointerDown(5, 0.45f * w, 0.70f * h, 3450);
  state.PointerMove(5, 0.45f * w, 0.50f * h, 3470);
  state.PointerUp(5, 3480);
  Check(state.ReadAt(3485).buttons == kDPadUp, "menu swipe emits directional step");
  Check(state.ReadAt(3700).buttons == 0, "menu swipe does not confirm on lift");

  // 3. Cutscene mode (both Bink movie and in-engine): starts hidden (Visual == Hitbox: zero pills);
  // tapping anywhere reveals corner Skip (Start | A) & Pause (Start) for ~3 seconds; tapping Skip triggers cleanly.
  GuestSnapshot cs_snap{};
  cs_snap.memory_ready = true;
  cs_snap.movie_player_ptr = 0x40003000u;
  cs_snap.movie_state = 1;
  cs_snap.cutscene_mgr_ptr = 0x40001000u;
  cs_snap.cutscene_mgr_playing = 1;
  state.SetUiContext(GameUiMode::kCutscene, cs_snap, 4000);
  Check(!state.SnapshotAt(4000).cutscene_hud_visible, "cutscene HUD starts hidden");
  Check(state.SnapshotAt(4000).ui_pills.empty(),
        "hidden cutscene publishes zero hit targets (Visual == Hitbox)");

  // First tap reveals Skip/Pause pills without accidentally skipping on a stray brush.
  state.PointerDown(40, 0.50f * w, 0.50f * h, 4010);
  state.PointerUp(40, 4020);
  Check(state.ReadAt(4022).buttons == 0, "first cutscene tap reveals HUD instead of skipping");
  Check(state.SnapshotAt(4025).cutscene_hud_visible, "cutscene HUD visible after first tap");

  const auto revealed_pills = state.SnapshotAt(4025).ui_pills;
  Check(revealed_pills.size() == 2, "revealed cutscene exposes Skip and Pause pills");
  const UiPill* skip_pill = find_pill(revealed_pills, "ui_cutscene_skip");
  const UiPill* pause_pill = find_pill(revealed_pills, "ui_cutscene_pause");
  Check(skip_pill != nullptr && pause_pill != nullptr, "Skip and Pause pills present");
  if (skip_pill) {
    state.PointerDown(41, skip_pill->nx * w, skip_pill->ny * h, 4030);
    Check((state.ReadAt(4035).buttons & (kStart | kA)) == (kStart | kA),
          "tapping revealed Skip pulses kStart | kA");
    state.PointerUp(41, 4045);
    Check(state.ReadAt(4250).buttons == 0, "Skip pulse clears cleanly");
  }

  // Wait past auto-hide (3000ms), confirm both visuals and hitboxes hide cleanly.
  Check(!state.SnapshotAt(7500).cutscene_hud_visible, "cutscene HUD auto-hides after 3s timeout");
  Check(state.SnapshotAt(7500).ui_pills.empty(), "auto-hidden cutscene clears pills");
  state.PointerDown(6, 0.50f * w, 0.50f * h, 7600);
  state.PointerUp(6, 7620);
  Check(state.ReadAt(7630).buttons == 0, "post-timeout cutscene tap re-reveals without skipping");
  Check(state.SnapshotAt(7650).cutscene_hud_visible, "cutscene HUD visible after re-reveal tap");
  if (pause_pill) {
    state.PointerDown(7, pause_pill->nx * w, pause_pill->ny * h, 7700);
    state.PointerUp(7, 7720);
    Check(state.ReadAt(7740).buttons == kStart, "tapping revealed Pause pill pulses kStart");
  }

  // 4. Loading mode / boot curtain: ALL visuals AND hitboxes are 100% disabled.
  GuestSnapshot load_snap{};
  load_snap.memory_ready = true;
  load_snap.frontend_ptr = 0x40100000u;
  load_snap.frontend_state = 5;
  state.SetUiContext(GameUiMode::kLoading, load_snap, 9000);
  const auto load_snap_draw = state.SnapshotAt(9000);
  Check(load_snap_draw.ui_pills.empty() && load_snap_draw.items.empty(),
        "kLoading hides all visuals and hit targets");
  state.PointerDown(8, 0.50f * w, 0.50f * h, 9010);
  state.PointerUp(8, 9030);
  Check(state.ReadAt(9035).buttons == 0, "kLoading swallows center taps");
  state.PointerDown(9, 0.885f * w, 0.862f * h, 9050);
  state.PointerUp(9, 9060);
  Check(state.ReadAt(9070).buttons == 0, "kLoading swallows corner taps too");
}

void TestResponsiveTapsAndMenuHub() {
  using namespace wos::touch;
  using namespace wos::hooks;
  ControlState state;
  constexpr float w = 1280.0f;
  constexpr float h = 720.0f;
  state.SetWindowSize(w, h);
  state.SetLayout(DefaultLayout());

  auto find_pill = [](const std::vector<UiPill>& pills, std::string_view id) -> const UiPill* {
    for (const UiPill& p : pills) {
      if (p.id == id) return &p;
    }
    return nullptr;
  };

  // 1. Slow frame stall (>200ms) never drops a quick Skip tap before ReadAt samples it once.
  GuestSnapshot cs_snap{};
  cs_snap.memory_ready = true;
  cs_snap.movie_player_ptr = 0x40003000u;
  cs_snap.movie_state = 1;
  cs_snap.cutscene_mgr_ptr = 0x40001000u;
  cs_snap.cutscene_mgr_playing = 1;
  state.SetUiContext(GameUiMode::kCutscene, cs_snap, 10000);
  // Tap once to reveal the Skip / Pause buttons first.
  state.PointerDown(9, 0.50f * w, 0.50f * h, 10000);
  state.PointerUp(9, 10002);
  const DrawList cs_dl = state.SnapshotAt(10005);
  const UiPill* skip_pill = find_pill(cs_dl.ui_pills, "ui_cutscene_skip");
  Check(skip_pill != nullptr, "cutscene skip pill available after reveal for slow-poll test");
  if (skip_pill) {
    state.PointerDown(10, skip_pill->nx * w, skip_pill->ny * h, 10010);
    state.PointerUp(10, 10025);
    // Simulate guest stalled 280ms past min_hold_ms before polling input once.
    Check((state.ReadAt(10305).buttons & kA) != 0,
          "quick Skip tap survives 280ms frame stall until sampled once");
    // Ensure a subsequent poll past min_hold_ms releases cleanly.
    Check(state.ReadAt(10450).buttons == 0, "Skip tap releases after being read and held");

    // Re-tap before any poll saw tap #1 delivers immediately without a 35ms zero delay.
    state.PointerDown(11, skip_pill->nx * w, skip_pill->ny * h, 10500);
    state.PointerUp(11, 10515);
    state.PointerDown(12, skip_pill->nx * w, skip_pill->ny * h, 10540);
    Check((state.ReadAt(10545).buttons & kA) != 0,
          "re-tap while unpolled asserts kA on very next poll without gap stall");
    state.PointerUp(12, 10555);
    // Once sampled at least once, a quick re-tap enforces a >=1 read 0-gap edge transition.
    state.PointerDown(13, skip_pill->nx * w, skip_pill->ny * h, 10565);
    Check((state.ReadAt(10570).buttons & kA) == 0, "polled re-tap inserts clean 0-edge gap");
    Check((state.ReadAt(10620).buttons & kA) != 0, "polled re-tap reasserts kA after gap");
    state.PointerUp(13, 10630);
    Check(state.ReadAt(10800).buttons == 0, "re-tap releases cleanly");
  }

  // 2. PulseButton survives a slow frame stall before ReadAt samples it once.
  GuestSnapshot menu_snap{};
  menu_snap.memory_ready = true;
  menu_snap.main_menu_visible = true;
  menu_snap.main_menu_subpage = 0;
  menu_snap.main_menu_item_count = 5;
  menu_snap.main_menu_selected = 0;
  state.SetUiContext(GameUiMode::kMenu, menu_snap, 11000);
  state.PulseButton(kA, 90, 11010);
  Check(state.ReadAt(11300).buttons == kA, "slow-polled PulseButton still delivers once");
  Check(state.ReadAt(11316).buttons == 0, "slow-polled PulseButton clears on next read");

  // 3. Continuous circular D-pad hub has no dead zones between cardinal arrows.
  const float dp_cx = 0.115f * w;
  const float dp_cy = 0.700f * h;
  const float dp_r = std::max(54.0f, h * 0.145f);
  state.PointerDown(20, dp_cx - dp_r * 0.35f, dp_cy - dp_r * 0.55f, 12100);
  Check((state.ReadAt(12105).buttons & kDPadUp) != 0,
        "tapping upper quadrant inside menu D-pad hub triggers kDPadUp with no dead zone");
  const auto dp_snap = state.SnapshotAt(12105);
  const UiPill* up_pill = find_pill(dp_snap.ui_pills, "ui_menu_dp_up");
  Check(up_pill != nullptr && up_pill->pressed && up_pill->press_flash > 0.99f,
        "active menu D-pad pill reports pressed and full click flash");
  state.PointerUp(20, 12120);
  Check(state.ReadAt(12300).buttons == 0, "menu D-pad hub tap releases cleanly");

  // 4. Ultra-fast gameplay button down+up before ReadAt() still delivers 1 poll cleanly.
  state.SetUiContext(GameUiMode::kGameplay, GuestSnapshot{.memory_ready = true}, 12400);
  const Layout def = DefaultLayout();
  const Control* x_btn = def.Find("attack");
  Check(x_btn != nullptr, "default layout has attack (X) button");
  if (x_btn) {
    state.PointerDown(30, x_btn->x * w, x_btn->y * h, 12410);
    state.PointerUp(30, 12418);
    Check((state.ReadAt(12422).buttons & kX) != 0,
          "fast gameplay button tap before ReadAt is not lost");
    Check(!state.SnapshotAt(12425).items.empty(),
          "gameplay snapshot stays valid after quick tap");
    Check(state.ReadAt(12500).buttons == 0, "fast gameplay latch clears after release window");
  }

  // 5. Outer-rim auto-sprint on floating left stick asserts kLeftShoulder when enabled.
  const Control* ls = def.Find("lstick");
  Check(ls != nullptr && ls->floating && ls->zone.Contains(0.145f, 0.665f),
        "left stick floats inside left movement zone");
  if (ls) {
    state.SetAutoSprint(true);
    const float sx = 0.145f * w;
    const float sy = 0.665f * h;
    state.PointerDown(40, sx, sy, 13000);
    state.PointerMove(40, sx + ls->radius * h * 0.96f, sy, 13010);
    Check((state.ReadAt(13015).buttons & kLeftShoulder) != 0,
          "pushing left stick to outer rim triggers Sprint (kLeftShoulder)");
    state.SetAutoSprint(false);
    Check((state.ReadAt(13020).buttons & kLeftShoulder) == 0,
          "disabling auto-sprint stops asserting kLeftShoulder");
    state.PointerUp(40, 13030);
  }

  // 6. Default-constructed ControlState starts with DefaultLayout() active immediately.
  ControlState fresh;
  fresh.SetWindowSize(w, h);
  Check(fresh.GetLayout().controls.size() == 16,
        "fresh ControlState initializes DefaultLayout v4 without waiting for first UI draw");
  Check(!fresh.HasActiveAnimation(14000), "idle fresh ControlState has no active animation");
  const Control* fresh_x = def.Find("attack");
  if (fresh_x) {
    fresh.PointerDown(50, fresh_x->x * w, fresh_x->y * h, 14010);
    Check((fresh.ReadAt(14015).buttons & kX) != 0, "fresh ControlState registers gameplay press");
    Check(fresh.HasActiveAnimation(14020), "active press keeps animation alive");
    fresh.PointerUp(50, 14030);
    Check(fresh.HasActiveAnimation(14100), "recent release flash keeps animation alive");
    Check(!fresh.HasActiveAnimation(14350), "animation settles cleanly so idle paint sleeps");
  }

  // 7. Direct camera touch-drag: delta-based turn with instant reversal and zero on lift.
  {
    state.SetCameraSensitivity(1.0f);
    const float cam_start_x = 0.55f * w;
    const float cam_start_y = 0.50f * h;
    state.PointerDown(51, cam_start_x, cam_start_y, 15000);
    state.PointerMove(51, cam_start_x + 0.08f * h, cam_start_y, 15010);
    Check(state.ReadAt(15015).thumb_rx > 30000, "rightward drag turns camera right");
    // Drain any residual backlog from the previous rightward swipe, then reverse left:
    state.PointerMove(51, cam_start_x - 0.10f * h, cam_start_y, 15020);
    Check(state.ReadAt(15025).thumb_rx < -15000,
          "reversing drag direction turns left immediately without returning to initial touch");
    state.PointerUp(51, 15030);
    Check(state.ReadAt(15035).thumb_rx == 0, "camera zeros on lift");
  }

  // 8. ResolveMenuTapAction targets OPTIONS (index 5) cleanly from CREDITS (index 4).
  GuestSnapshot opt_snap = menu_snap;
  opt_snap.main_menu_item_count = 6;
  opt_snap.main_menu_selected = 4;
  const MenuTapAction opt_tap = ResolveMenuTapAction(opt_snap, 0.30f, 0.722f);
  Check(opt_tap.dpad_steps == 1 && opt_tap.send_confirm,
        "tapping row 5 OPTIONS from CREDITS emits +1 D-pad step and confirm");

  // 9. Legacy v0/v1 saved full layouts with narrow overlapping D-Pad auto-upgrade to v2 spacing.
  const char* legacy_json =
      R"({"opacity":0.65,"scale":1.15,"labels":true,"controls":[)"
      R"({"id":"lstick","x":0.145,"y":0.56,"r":0.105,"zone":[0,0.24,0.38,0.88]},)"
      R"({"id":"l3","x":0.655,"y":0.72},{"id":"dpup","x":0.105,"y":0.232},)"
      R"({"id":"dpdown","x":0.105,"y":0.332},{"id":"dpleft","x":0.077,"y":0.282},)"
      R"({"id":"dpright","x":0.133,"y":0.282},{"id":"rt","x":0.925,"y":0.385},)"
      R"({"id":"lt","x":0.72,"y":0.39},{"id":"lb","x":0.835,"y":0.365},)"
      R"({"id":"rb","x":0.72,"y":0.54},{"id":"y","x":0.855,"y":0.525},)"
      R"({"id":"x","x":0.79,"y":0.675},{"id":"b","x":0.938,"y":0.615},)"
      R"({"id":"a","x":0.905,"y":0.775},{"id":"rstick","x":0.58,"y":0.72},)"
      R"({"id":"r3","x":0.785,"y":0.082},{"id":"back","x":0.855,"y":0.082},)"
      R"({"id":"start","x":0.93,"y":0.082}]})";
  const auto migrated = LayoutFromJson(legacy_json);
  Check(migrated.has_value() && migrated->version == kCurrentLayoutVersion &&
            migrated->version == 7,
        "legacy saved layout migrates cleanly to v7");
  if (migrated) {
    CheckNear(migrated->opacity, 0.65f, 1e-4, "migration preserves custom opacity");
    CheckNear(migrated->scale, 1.15f, 1e-4, "migration preserves custom scale");
    Check(migrated->Find("rstick") == nullptr, "migration strips legacy rstick");
    Check(migrated->controls.size() == 16 && migrated->Find("swing") != nullptr &&
              migrated->Find("attack") != nullptr && migrated->Find("wall") == nullptr &&
              migrated->Find("sprint") == nullptr,
          "migration adopts v7 ergonomic controls with zero duplicate wall/sprint buttons");
  }
  // v6 saved config migrates cleanly to v7 clearing Combo/Meter (y>=0.34) and Portrait (y<0.80).
  const char* v6_json =
      R"({"version":6,"opacity":0.85,"controls":[{"id":"pause","visible":true},{"id":"suit","x":0.94,"y":0.302,"r":0.055}]})";
  const auto from_v6 = LayoutFromJson(v6_json);
  Check(from_v6.has_value() && from_v6->version == 7 && !from_v6->Find("pause")->visible &&
            (from_v6->Find("suit")->y - from_v6->Find("suit")->radius) >= 0.34f &&
            (from_v6->Find("sense")->y - from_v6->Find("sense")->radius) >= 0.34f &&
            (from_v6->Find("boost")->y + from_v6->Find("boost")->radius) < 0.79f,
        "v6 -> v7 migration hides pause, clears combo/meter y>=0.34, and clears portrait");
}

void TestV4TouchSystem() {
  using namespace wos::touch;
  using namespace wos::hooks;

  ControlState state;
  const float w = 1536.0f;
  const float h = 864.0f;
  const float m = std::min(w, h);
  state.SetWindowSize(w, h);
  const Layout def = DefaultLayout();
  state.SetLayout(def);

  auto find_item = [](const DrawList& dl, std::string_view id) -> const DrawItem* {
    for (const DrawItem& it : dl.items) {
      if (it.control && it.control->id == id) return &it;
    }
    return nullptr;
  };

  // 1. Stick modes: kAuto hidden until touch, kFaint faint, kFixed anchored.
  state.SetStickMode(StickMode::kAuto);
  Check(!find_item(state.SnapshotAt(1000), "lstick")->stick_visible, "kAuto hides stick at rest");
  state.PointerDown(1, 0.16f * w, 0.62f * h, 1010);
  Check(find_item(state.SnapshotAt(1015), "lstick")->stick_visible, "kAuto shows stick on touch");
  state.PointerUp(1, 1020);
  state.SetStickMode(StickMode::kFaint);
  {
    const DrawList dl = state.SnapshotAt(1030);
    const DrawItem* st = find_item(dl, "lstick");
    Check(st && st->stick_visible && st->opacity < 0.6f, "kFaint shows faint stick at rest");
  }
  state.SetStickMode(StickMode::kFixed);
  {
    const DrawList dl = state.SnapshotAt(1040);
    const DrawItem* st = find_item(dl, "lstick");
    Check(st && st->stick_visible && !st->floating, "kFixed anchors stick visibly");
  }
  state.SetStickMode(StickMode::kAuto);

  // 2. Context transitions + Red/Black suit + carrying prop + lock-on.
  GuestSnapshot g{};
  g.memory_ready = true;
  g.frontend_state = 4;
  g.game_ptr = 0x40000000u;
  g.world_ready_byte = 1;
  g.gameplay_state_valid = true;
  g.is_swinging = true;
  state.SetUiContext(GameUiMode::kGameplay, g, 2000);
  {
    const DrawList dl = state.SnapshotAt(2000);
    Check(dl.gameplay_context == GameplayContext::kAirborne, "swinging enters kAirborne");
    Check(find_item(dl, "climb") != nullptr &&
              find_item(dl, "climb")->icon_name == "icon_climb",
          "kAirborne (swinging, mode 3) shows Climb Web button");
    Check(find_item(dl, "swing")->is_primary, "kAirborne promotes swing to primary");
    Check(find_item(dl, "boost")->icon_name == "icon_boost", "kAirborne swaps jump to boost");
  }
  // Free-fall airborne (mode 5, NOT swinging, NOT wall-crawling) hides climb (no false wall popup)
  // while showing Air-Dash (dodge -> icon_boost) and keeping Suit Switch (L3) visible!
  g.is_swinging = false;
  g.is_wall_crawling = false;
  g.is_airborne = true;
  g.spidey_mode = 5;
  state.SetUiContext(GameUiMode::kGameplay, g, 2050);
  {
    const DrawList dl = state.SnapshotAt(2050);
    Check(find_item(dl, "climb") == nullptr, "free-fall mode 5 hides climb (no false wall popup)");
    Check(find_item(dl, "suit") != nullptr, "suit switch stays visible mid-air (mode 5)");
    Check(find_item(dl, "dodge") != nullptr && find_item(dl, "dodge")->icon_name == "icon_boost",
          "free-fall mode 5 morphs dodge into air-dash (icon_boost)");
  }
  // Suit switch MUST stay visible in wall (2/7), swing (3), and web-strike lunge (26) unless locked!
  for (uint32_t busy_mode : {2u, 3u, 7u, 26u}) {
    g.spidey_mode = busy_mode;
    g.is_airborne = false;
    state.SetUiContext(GameUiMode::kGameplay, g, 2060 + static_cast<int64_t>(busy_mode));
    Check(find_item(state.SnapshotAt(2060 + static_cast<int64_t>(busy_mode)), "suit") != nullptr,
          "suit switch stays visible while swinging/wall-climbing/web-striking");
  }
  g.is_suit_locked = true;
  state.SetUiContext(GameUiMode::kGameplay, g, 2088);
  Check(find_item(state.SnapshotAt(2088), "suit") == nullptr,
        "suit switch hides only when story-locked");
  g.is_suit_locked = false;
  // Calm free-roam (kDefault, grounded mode 1) shows dodge (RB+A), shows suit, uses icon_zip on
  // ground, and keeps sense ring OFF when only spider_sense_active is set (no lock-on).
  g.spidey_mode = 1;
  g.is_airborne = false;
  g.is_swinging = false;
  g.is_wall_crawling = false;
  g.combo_count = 0;
  g.is_locked_on = false;
  g.spider_sense_active = true;
  state.SetUiContext(GameUiMode::kGameplay, g, 2090);
  {
    const DrawList dl = state.SnapshotAt(2090);
    Check(dl.gameplay_context == GameplayContext::kDefault, "calm grounded enters kDefault");
    Check(find_item(dl, "dodge") != nullptr && find_item(dl, "dodge")->icon_name == "icon_dodge",
          "calm grounded kDefault shows dodge (icon_dodge)");
    Check(find_item(dl, "suit") != nullptr, "calm grounded mode 1 shows suit switch");
    Check(find_item(dl, "swing") != nullptr && find_item(dl, "swing")->icon_name == "icon_zip",
          "ground RT uses icon_zip");
    Check(find_item(dl, "sense") != nullptr && !find_item(dl, "sense")->active,
          "spider_sense_active alone does NOT trigger stuck LT active ring");
  }
  g.spider_sense_active = false;
  g.spidey_mode = 9;
  g.is_airborne = false;
  g.is_swinging = false;
  g.combo_count = 5;
  g.special_ready = true;
  g.is_black_suit = true;
  g.is_locked_on = true;
  state.SetUiContext(GameUiMode::kGameplay, g, 2100);
  {
    const DrawList dl = state.SnapshotAt(2100);
    Check(dl.gameplay_context == GameplayContext::kCombat, "combo enters kCombat");
    Check(find_item(dl, "climb") == nullptr, "kCombat hides climb");
    Check(find_item(dl, "shield") != nullptr && find_item(dl, "dodge") != nullptr &&
              find_item(dl, "special") != nullptr,
          "kCombat shows shield, dodge, special");
    Check(find_item(dl, "suit") != nullptr &&
              find_item(dl, "suit")->icon_name == "icon_suit_black",
          "black suit icon swap");
    Check(find_item(dl, "shot")->icon_name == "icon_grab", "black suit swaps shot to grab");
    Check(find_item(dl, "sense")->icon_name == "icon_lock" && find_item(dl, "sense")->active,
          "lock-on swaps sense to lock with active ring");
  }
  g.is_carrying_prop = true;
  state.SetUiContext(GameUiMode::kGameplay, g, 2150);
  Check(find_item(state.SnapshotAt(2150), "shot")->icon_name == "icon_grab",
        "carrying prop keeps new Symbiote web/grab icon (never legacy icon_throw)");
  g.is_carrying_prop = false;

  // Black suit near vehicle swaps shot -> icon_car_throw; civilian rescue swaps -> icon_interact.
  g.near_vehicle = true;
  g.abilities.valid = false;
  state.SetUiContext(GameUiMode::kGameplay, g, 2155);
  Check(find_item(state.SnapshotAt(2155), "shot")->icon_name == "icon_car_throw",
        "black suit near vehicle swaps B to icon_car_throw");
  g.near_vehicle = false;
  g.grab_civ_active = true;
  state.SetUiContext(GameUiMode::kGameplay, g, 2160);
  Check(find_item(state.SnapshotAt(2160), "shot")->icon_name == "icon_interact",
        "civilian rescue swaps B to icon_interact");
  g.grab_civ_active = false;
  // Wall-crawl (mode 2) AND wall-sprint (mode 7) both use icon_sprint on LB (wall-run action).
  g.is_wall_crawling = true;
  g.spidey_mode = 2;
  state.SetUiContext(GameUiMode::kGameplay, g, 2165);
  Check(find_item(state.SnapshotAt(2165), "climb")->icon_name == "icon_sprint",
        "wall-crawl mode 2 swaps LB to icon_sprint (wall-run action)");
  g.spidey_mode = 7;
  state.SetUiContext(GameUiMode::kGameplay, g, 2170);
  Check(find_item(state.SnapshotAt(2170), "climb")->icon_name == "icon_sprint",
        "wall-sprint mode 7 swaps LB to icon_sprint");
  g.is_wall_crawling = false;
  g.spidey_mode = 9;

  // 3. ALL active QTEs isolate ONLY the exact target button(s) — zero non-target clutter!
  //    Cutscene QTE (cs=1/1, qte_in_cutscene=true) isolates the single large pulsing target button.
  g.qte_active = true;
  g.qte_in_cutscene = false;
  g.qte_button_id = guest_addrs::kGameBtnX;
  state.SetUiContext(GameUiMode::kGameplay, g, 2200);
  {
    const DrawList dl = state.SnapshotAt(2200);
    Check(dl.gameplay_context == GameplayContext::kQte &&
              dl.qte_button_id == guest_addrs::kGameBtnX && !dl.qte_in_cutscene,
          "gameplay QTE context propagates exact button id");
    const DrawItem* atk = find_item(dl, "attack");
    const DrawItem* sht = find_item(dl, "shot");
    Check(atk != nullptr && atk->is_qte_target && atk->opacity == 1.0f &&
              !atk->qte_label.empty(),
          "gameplay QTE illuminates target v7 button at full opacity with badge");
    Check(sht == nullptr && dl.items.size() == 1,
          "gameplay QTE hides ALL non-target v7 buttons (only exact target visible)");
  }
  g.qte_in_cutscene = true;
  g.qte_button_id = guest_addrs::kGameBtnB;
  g.qte_label = "SAVE";
  state.SetUiContext(GameUiMode::kGameplay, g, 2220);
  {
    const DrawList dl = state.SnapshotAt(2220);
    Check(dl.qte_in_cutscene && dl.qte_label == "SAVE" && dl.items.empty() && dl.ui_pills.empty(),
          "cutscene QTE hides v7 controls & Skip/Pause to isolate single SAVE button");
  }
  g.qte_active = false;
  g.qte_in_cutscene = false;
  g.qte_label = nullptr;
  g.story_choice_active = true;
  g.rvb_widget_valid = true;
  g.rvb_shown = true;
  g.rvb_selected = 0;
  g.rvb_selected_black = false;
  state.SetUiContext(GameUiMode::kGameplay, g, 2250);
  {
    const DrawList dl = state.SnapshotAt(2250);
    Check(dl.gameplay_context == GameplayContext::kStory &&
              (dl.items.empty() || (dl.items.size() == 1 && dl.items[0].control->id == "pause")),
          "Story choice hides combat buttons (only visible pause stays reachable)");
    Check(dl.story_choice_active && !dl.story_selected_black,
          "Story choice snapshot exposes RVB selected path");
  }
  {
    const MenuTapAction red = ResolveStoryChoiceTapAction(g, 0.325f, 0.68f);
    Check(red.dpad_horizontal_steps == 0 && !red.send_confirm,
          "Red tap on already-selected Red emits nothing");
    const MenuTapAction blk = ResolveStoryChoiceTapAction(g, 0.675f, 0.68f);
    Check(blk.dpad_horizontal_steps == 1 && !blk.send_confirm,
          "Black tap from Red selects Black with D-pad Right");
    const MenuTapAction ok = ResolveStoryChoiceTapAction(g, 0.50f, 0.87f);
    Check(ok.send_confirm, "CONFIRM region emits Select/A");
  }
  // Story choice must still be reachable when generic dialog_visible classifies ui_mode as cutscene/menu.
  state.SetUiContext(GameUiMode::kCutscene, g, 2260);
  {
    const DrawList dl = state.SnapshotAt(2260);
    Check(dl.ui_pills.empty(), "Story choice suppresses Skip/Pause-only cutscene pills");
  }
  state.SetUiContext(GameUiMode::kGameplay, g, 2270);
  state.PointerDown(31, 0.675f * w, 0.68f * h, 2275);
  state.PointerUp(31, 2280);
  const PadState story_right = state.ReadAt(2285);
  Check((story_right.buttons & kDPadRight) != 0,
        "Tapping Black path emits D-pad Right selection pulse");
  for (int i = 0; i < 12; ++i) (void)state.ReadAt(2290 + i * 40);
  state.PointerDown(32, 0.50f * w, 0.87f * h, 2300);
  state.PointerUp(32, 2305);
  Check((state.ReadAt(2310).buttons & kA) != 0,
        "Tapping visible CONFIRM sends Select/A to RVB choice widget");
  for (int i = 0; i < 10; ++i) (void)state.ReadAt(2320 + i * 60);
  g.story_choice_active = false;
  g.rvb_widget_valid = false;
  g.rvb_shown = false;
  g.combo_count = 0;
  g.is_locked_on = false;
  g.is_black_suit = false;
  state.SetUiContext(GameUiMode::kGameplay, g, 2300);

  // 4. Multi-touch pointer isolation: floating stick + camera swipe + Web Swing hold + Boost tap.
  const Control& swing = *def.Find("swing");
  const Control& boost = *def.Find("boost");
  state.PointerDown(10, 0.16f * w, 0.62f * h, 3000);
  state.PointerMove(10, 0.16f * w + 0.08f * m, 0.62f * h, 3005);
  state.PointerDown(11, 0.50f * w, 0.50f * h, 3006);
  state.PointerMove(11, 0.50f * w + 0.05f * m, 0.50f * h, 3010);
  state.PointerDown(12, swing.x * w, swing.y * h, 3011);
  state.PointerDown(13, boost.x * w, boost.y * h, 3012);
  {
    const PadState p = state.ReadAt(3015);
    Check(p.thumb_lx > 10000, "multi-touch keeps stick active");
    Check(p.thumb_rx > 10000, "multi-touch keeps camera swipe active");
    Check(p.right_trigger == 255, "multi-touch keeps Web Swing RT active");
    Check((p.buttons & kA) != 0, "multi-touch keeps Boost A active");
  }
  state.PointerUp(13, 3020);
  Check((state.ReadAt(3025).buttons & kA) == 0 && state.ReadAt(3025).right_trigger == 255,
        "releasing Boost keeps Web Swing held");
  state.ReleaseAll();

  // 5. Hold-and-slide Special wheel + dodge atomic RB+A.
  const Control& sp = *def.Find("special");
  const float r = m * 0.155f;
  // Hold -> neutral lift auto-closes cleanly (never stuck as a confusing toggle).
  state.PointerDown(20, sp.x * w, sp.y * h, 4000);
  Check(state.SnapshotAt(4010).special_open, "holding special opens radial fan");
  state.PointerUp(20, 4050);
  Check(!state.SnapshotAt(4060).special_open, "neutral lift auto-closes radial fan");
  // Hold -> slide onto petal 2 (Shot/Grab LB+B at +0.02r, +0.98r) -> release fires LB+B & closes.
  state.PointerDown(21, sp.x * w, sp.y * h, 4100);
  state.PointerMove(21, sp.x * w + 0.02f * r, sp.y * h + 0.98f * r, 4110);
  state.PointerUp(21, 4120);
  Check((state.ReadAt(4125).buttons & (kLeftShoulder | kB)) == (kLeftShoulder | kB),
        "hold-slide-release special petal 2 emits LB+B");
  Check(!state.SnapshotAt(4200).special_open, "petal release closes radial fan");

  // Dodge is visible in calm free-roam kDefault (icon_dodge), active combat, AND free-fall
  // (morphs to icon_boost air-dash); hidden while actively swinging.
  const Control& dodge = *def.Find("dodge");
  Check(find_item(state.SnapshotAt(4280), "dodge") != nullptr &&
            find_item(state.SnapshotAt(4280), "dodge")->icon_name == "icon_dodge",
        "dodge stays visible in calm free-roam kDefault");
  g.combo_count = 5;
  state.SetUiContext(GameUiMode::kGameplay, g, 4290);
  state.PointerDown(22, dodge.x * w, dodge.y * h, 4300);
  Check((state.ReadAt(4310).buttons & (kRightShoulder | kA)) == (kRightShoulder | kA),
        "dodge preempts expired special pulse and emits atomic RB+A");
  state.PointerUp(22, 4320);
  // Drain the 140ms ground dodge pulse before entering airborne free-fall.
  (void)state.ReadAt(4325);
  (void)state.ReadAt(4328);
  (void)state.ReadAt(4470);
  // Airborne free-fall: dodge morphs to Air-Dash (icon_boost) and emits RT=255; hidden when swinging!
  {
    GuestSnapshot air = g;
    air.combo_count = 0;
    air.spidey_mode = 5;
    air.is_airborne = true;
    air.is_swinging = false;
    state.SetUiContext(GameUiMode::kGameplay, air, 4500);
    const DrawList adl = state.SnapshotAt(4500);
    Check(find_item(adl, "dodge") != nullptr && find_item(adl, "dodge")->icon_name == "icon_boost",
          "airborne free-fall shows dodge morphed as air-dash (icon_boost)");
    state.PointerDown(23, dodge.x * w, dodge.y * h, 4510);
    const PadState air_pad = state.ReadAt(4515);
    Check((air_pad.buttons & (kRightShoulder | kA)) == (kRightShoulder | kA) &&
              air_pad.right_trigger == 0,
          "tapping air-dash emits atomic RB+A Air-Evade (not RT Web-Zip)");
    state.PointerUp(23, 4520);
    (void)state.ReadAt(4525);
    (void)state.ReadAt(4528);
    (void)state.ReadAt(4670);
    air.spidey_mode = 3;
    air.is_airborne = false;
    air.is_swinging = true;
    state.SetUiContext(GameUiMode::kGameplay, air, 4700);
    Check(find_item(state.SnapshotAt(4700), "dodge") == nullptr,
          "active swing hides air-dash so A (boost) is never duplicated");
    state.SetUiContext(GameUiMode::kGameplay, g, 4710);
  }

  // 6. Editor Undo / Mirror / Opacity / Visible / Reset / Snap.
  const float orig_x = state.GetLayout().Find("attack")->x;
  state.SetSnapGrid(true);
  state.PushUndo();
  state.MoveControl("attack", 0.713f, 0.447f);
  Check(std::fabs(std::round(state.GetLayout().Find("attack")->x * 50.0f) -
                  state.GetLayout().Find("attack")->x * 50.0f) < 1e-3f,
        "snap grid snaps moved coordinate");
  Check(state.Undo(), "editor undo succeeds");
  CheckNear(state.GetLayout().Find("attack")->x, orig_x, 1e-5f, "undo restores position");
  state.MirrorActiveLayout();
  Check(state.GetLayout().left_handed, "mirror toggles left_handed");
  CheckNear(state.GetLayout().Find("attack")->x, 1.0f - orig_x, 1e-4f, "mirror flips X");
  state.MirrorActiveLayout();
  state.SetControlOpacity("attack", 0.0f);
  CheckNear(state.GetLayout().Find("attack")->opacity, 0.20f, 1e-4f,
            "per-button opacity clamps at >= 20%");
  state.SetControlOpacity("attack", 0.45f);
  CheckNear(state.GetLayout().Find("attack")->opacity, 0.45f, 1e-4f, "per-button opacity set");
  state.SetControlVisible("attack", false);
  Check(!state.GetLayout().Find("attack")->visible, "per-button visible set");
  state.ResetControl("attack");
  Check(state.GetLayout().Find("attack")->visible &&
            std::fabs(state.GetLayout().Find("attack")->opacity - 1.0f) < 1e-4f,
        "ResetControl restores default button");

  // 7. Haptic callback fires on suit switch.
  int haptics = 0;
  state.SetHapticsEnabled(true);
  state.SetHapticCallback([&](int ms) { if (ms > 0) ++haptics; });
  const Control& suit = *def.Find("suit");
  state.PointerDown(30, suit.x * w, suit.y * h, 5000);
  state.PointerUp(30, 5020);
  Check(haptics > 0, "suit switch emits haptic pulse");

  // 8. False-loading softlock regression (LOGS_014: fe_state=5, state=0, mission=4, world_ready=1,
  //    busy_nodes=0, mask=0xA / 0x2 / 0x1) MUST classify as kGameplay and spotlight QTE Web-Zip [RT]!
  GuestSnapshot webzip{};
  webzip.memory_ready = true;
  webzip.frontend_ptr = 0x00BD4FA0u;
  webzip.frontend_state = 5;
  webzip.game_ptr = 0x00916970u;
  webzip.game_load_state = 0;
  webzip.game_mission_state = 4;
  webzip.world_ready_byte = 1;
  webzip.world_busy_nodes = 0;
  webzip.fe_load_flag_a = 0;
  webzip.fe_load_mask = 0xAu;
  webzip.qte_active = true;
  webzip.qte_in_cutscene = false;
  webzip.qte_button_id = guest_addrs::kGameBtnRT;
  webzip.qte_label = "WEB-ZIP";
  Check(ClassifyGuestState(webzip) == GameUiMode::kGameplay,
        "fe_state=5 mask=0xA world_ready=1 classifies as kGameplay (never loading softlock)");
  state.SetUiContext(GameUiMode::kGameplay, webzip, 6000);
  {
    const DrawList dl = state.SnapshotAt(6000);
    const DrawItem* sw = find_item(dl, "swing");
    Check(sw != nullptr && sw->is_qte_target && sw->qte_label == "WEB-ZIP",
          "gameplay Web-Zip QTE spotlights the v7 swing button");
    state.PointerDown(31, sw->x, sw->y, 6010);
    Check(state.ReadAt(6015).right_trigger == 255, "tapping illuminated Web-Zip emits RT=255");
    state.PointerUp(31, 6030);
  }
  // Cutscene QTE (cs=1/1, "Quickly press [B] to save civilians") overrides kCutscene -> kGameplay,
  // hides Skip/Pause, isolates (0.82, 0.65) SAVE button, and emits kB when tapped.
  webzip.cutscene_active_byte = 1;
  webzip.cutscene_mgr_ptr = 0x40001000u;
  webzip.cutscene_mgr_playing = 1;
  webzip.qte_active = true;
  webzip.qte_in_cutscene = true;
  webzip.qte_button_id = guest_addrs::kGameBtnB;
  webzip.qte_label = "SAVE";
  Check(ClassifyGuestState(webzip) == GameUiMode::kGameplay,
        "cs=1/1 save civilians QTE overrides kCutscene -> kGameplay");
  state.SetUiContext(GameUiMode::kGameplay, webzip, 6040);
  state.PointerDown(32, 0.82f * w, 0.65f * h, 6045);
  Check((state.ReadAt(6050).buttons & kB) != 0,
        "tapping isolated cutscene SAVE QTE prompt emits kB");
  state.PointerUp(32, 6060);
  // Drain the 120ms SAVE kB pulse before testing minimap kStart pulse.
  (void)state.ReadAt(6200);
  // Non-QTE cutscene with only banner=1 (IGO3DBlackScreen / letterbox) MUST stay kCutscene!
  // (LOGS_043 17:17:32 proved banner=1 cancelled real cutscenes back to kGameplay in 16 ms.)
  webzip.qte_active = false;
  webzip.qte_in_cutscene = false;
  webzip.qte_label = nullptr;
  webzip.qte_banner_active = true;
  Check(ClassifyGuestState(webzip) == GameUiMode::kCutscene,
        "passive cutscene with banner=1 alone stays kCutscene (never leaks combat controls)");
  // Real TOA cutscene QTE (toa_active=true) DOES override kCutscene -> kGameplay immediately.
  webzip.toa_active = true;
  Check(ClassifyGuestState(webzip) == GameUiMode::kGameplay,
        "real TOA cutscene QTE (toa_active=true) overrides kCutscene to kGameplay");
  webzip.toa_active = false;

  // 9. Minimap tap pauses (kStart), and default pause button starts hidden.
  Check(!def.Find("pause")->visible, "standalone pause button defaults hidden (minimap pauses)");
  webzip.cutscene_active_byte = 0;
  webzip.cutscene_mgr_ptr = 0;
  webzip.cutscene_mgr_playing = 0;
  webzip.qte_banner_active = false;
  webzip.gameplay_state_valid = true;
  webzip.map_unlocked = false;
  webzip.can_summon = false;
  webzip.ally_active = false;
  webzip.special_ready = false;  // Legacy flag MUST NOT gate the live radial.
  webzip.abilities = UnlockedAbilities{};
  webzip.abilities.valid = true;  // No suit Specials purchased yet -> radial hides by ability check.
  webzip.is_suit_locked = true;
  state.SetUiContext(GameUiMode::kGameplay, webzip, 6100);
  {
    const DrawList dl = state.SnapshotAt(6100);
    Check(find_item(dl, "map") == nullptr && find_item(dl, "allies") == nullptr &&
              find_item(dl, "special") == nullptr && find_item(dl, "suit") == nullptr,
          "Prelude locked controls (map/allies/special/suit) auto-hide");
  }
  // 9. Minimap tap pauses (kStart) at new TOP-LEFT default (0.090, 0.165); old bottom-left
  //    corner (0.133, 0.818) MUST NOT accidentally pause!
  state.PointerDown(32, 0.133f * w, 0.818f * h, 6102);
  state.PointerUp(32, 6105);
  Check((state.ReadAt(6106).buttons & kStart) == 0,
        "old bottom-left corner no longer triggers minimap pause");
  state.PointerDown(32, 0.090f * w, 0.165f * h, 6110);
  state.PointerUp(32, 6140);
  Check((state.ReadAt(6145).buttons & kStart) != 0,
        "quick tap on top-left minimap emits Start (Pause)");
  // Drain Start pulse before checking drag handoff.
  (void)state.ReadAt(6300);

  // 10. Deadzone-lifted fast camera swipe + 4.0x sensitivity + 40ms frame retention.
  state.SetCameraSensitivity(4.0f);
  CheckNear(state.GetCameraSensitivity(), 4.0f, 1e-4f, "camera sensitivity supports up to 4.0x");
  state.SetCameraSensitivity(1.0f);
  state.PointerDown(33, 0.55f * w, 0.50f * h, 6400);
  state.PointerMove(33, 0.55f * w + 3.0f, 0.50f * h, 6410);
  Check(state.ReadAt(6450).thumb_rx >= 7800,
        "small finger swipe lifts cleanly above Xbox 360 deadzone even 40ms later");
  state.PointerUp(33, 6460);
  Check(state.ReadAt(6465).thumb_rx == 0, "camera swipe stops dead on release");

  // 11. Regressions: mission=0 loading stays kLoading; kCutsceneDebugOff == 0x82006B5F.
  Check(guest_addrs::kCutsceneDebugOff == 0x82006B5Fu,
        "kCutsceneDebugOff points to verified .rdata 0x82006B5F");
  GuestSnapshot load_m0 = webzip;
  load_m0.game_mission_state = 0;
  load_m0.qte_active = false;
  Check(ClassifyGuestState(load_m0) == GameUiMode::kLoading,
        "mission=0 loading screen stays kLoading (never leaks gameplay buttons)");

  // 12. Wall context (spidey_mode 2 crawl AND mode 7 wall-sprint!) shows climb as icon_sprint
  //     and hides ground-only shield.
  GuestSnapshot wall_snap = webzip;
  wall_snap.qte_active = false;
  wall_snap.is_wall_crawling = true;
  wall_snap.is_swinging = false;
  wall_snap.spidey_mode = 7;
  state.SetUiContext(GameUiMode::kGameplay, wall_snap, 6500);
  {
    const DrawList wdl = state.SnapshotAt(6500);
    Check(find_item(wdl, "climb") != nullptr &&
              find_item(wdl, "climb")->icon_name == "icon_sprint" &&
              find_item(wdl, "shield") == nullptr,
          "kWall (mode 7 wall-sprint) keeps Wall Sprint (icon_sprint) and hides shield");
  }
  // 12b. hud_vis is diagnostic-only (main.64 proved r144==0 in live gameplay):
  //      hud_vis=0 MUST NEVER hijack kGameplay -> kCutscene even if hud_vis=1 was seen earlier.
  GuestSnapshot hud_hidden_cs = webzip;
  hud_hidden_cs.qte_active = false;
  hud_hidden_cs.hud_mgr_valid = true;
  hud_hidden_cs.hud_visible = false;
  hud_hidden_cs.hud_vis_ever_observed_true = false;
  hud_hidden_cs.hud_b144 = 0;
  hud_hidden_cs.hud_b50 = 0;
  Check(ClassifyGuestState(hud_hidden_cs) == GameUiMode::kGameplay,
        "hud_vis=0 NEVER hijacks kGameplay when hud_vis=1 was never observed");
  hud_hidden_cs.hud_vis_ever_observed_true = true;
  Check(ClassifyGuestState(hud_hidden_cs) == GameUiMode::kGameplay,
        "hud_vis=0 NEVER hijacks kGameplay even after hud_vis=1 was seen");
  // 12c. Touch-OFF anti-lockout: when gameplay touch is OFF, ui_touch_allowed keeps PRESS START /
  //      Menu / Cutscene pills clickable while keeping gameplay buttons completely disabled!
  state.SetEnabled(false);
  state.SetUiTouchAllowed(true);
  GuestSnapshot start_snap{};
  start_snap.memory_ready = true;
  start_snap.start_screen_visible = true;
  state.SetUiContext(GameUiMode::kStartScreen, start_snap, 6502);
  {
    const DrawList sdl = state.SnapshotAt(6502);
    Check(!sdl.ui_pills.empty() && sdl.items.empty(),
          "Touch-OFF anti-lockout keeps Start Screen pill active (never bricks touch-only phone)");
  }
  state.SetUiContext(GameUiMode::kGameplay, webzip, 6504);
  Check(state.SnapshotAt(6504).items.empty(),
        "Touch-OFF keeps gameplay buttons completely hidden");
  state.SetUiTouchAllowed(false);
  state.SetEnabled(true);
  // 13. Hard-softlock regression: cs=1/1 + active QTE ("Quickly press [B] to save civilians")
  //     MUST override cutscene to kGameplay and isolate ONLY the single QTE button!
  GuestSnapshot qte_cs = webzip;
  qte_cs.cutscene_active_byte = 1;
  qte_cs.cutscene_mgr_ptr = 0x40001000u;
  qte_cs.cutscene_mgr_playing = 1;
  qte_cs.qte_active = true;
  qte_cs.qte_in_cutscene = true;
  qte_cs.qte_button_id = guest_addrs::kGameBtnB;
  qte_cs.qte_label = "SAVE";
  Check(ClassifyGuestState(qte_cs) == GameUiMode::kGameplay,
        "QTE #3 over cs=1/1 overrides cutscene (eliminates Skip/Pause softlock)");
  state.SetUiContext(GameUiMode::kGameplay, qte_cs, 6510);
  {
    const DrawList qdl = state.SnapshotAt(6510);
    Check(qdl.gameplay_context == GameplayContext::kQte && qdl.items.empty() &&
              qdl.qte_button_id == guest_addrs::kGameBtnB,
          "QTE #3 isolates ONLY single B button");
  }

  // 14. Post-medevac-cutscene lock regression (exact main.66 20:32:42 -> 20:33:05 -> 20:33:09
  //     -> 20:33:14 timeline): cutscene_active_byte (0x82F4E3F0) stays stuck at 1 after
  //     cutscene_mgr_playing (+0x0C) drops 1 -> 0! Must NEVER lock live street gameplay into
  //     Skip/Pause (kCutscene) once the objective banner fades out.
  GuestSnapshot medevac{};
  medevac.memory_ready = true;
  medevac.frontend_ptr = 0x00BD4FA0u;
  medevac.frontend_state = 4;
  medevac.game_ptr = 0x40002000u;
  medevac.game_mission_state = 4;
  medevac.world_ready_byte = 1;
  medevac.cutscene_mgr_ptr = 0x40001000u;
  medevac.cutscene_active_byte = 1;
  medevac.cutscene_mgr_playing = 1;
  Check(ClassifyGuestState(medevac) == GameUiMode::kCutscene,
        "medevac cutscene (cs=1/1) classifies as kCutscene");
  // 05:30/05:32: cutscene ends (mgr+0x0C == 0), banner up, cs_byte stuck at 1.
  medevac.cutscene_mgr_playing = 0;
  medevac.frontend_state = 5;
  medevac.qte_banner_active = true;
  Check(ClassifyGuestState(medevac) == GameUiMode::kGameplay,
        "post-medevac banner (cs=1/0, state=5, banner=1) classifies as kGameplay");
  // 05:34: banner fades out, state=4, cs_byte STILL stuck at 1, live street battle!
  medevac.frontend_state = 4;
  medevac.qte_banner_active = false;
  medevac.spidey_mode = 1;
  Check(ClassifyGuestState(medevac) == GameUiMode::kGameplay,
        "post-medevac street battle (cs=1/0, state=4, banner=0) NEVER locks into Skip/Pause");
  // Pause -> Resume with cs=1/0 still stays in kGameplay.
  medevac.pause_widget_visible = true;
  Check(ClassifyGuestState(medevac) == GameUiMode::kMenu, "pause during street battle is kMenu");
  medevac.pause_widget_visible = false;
  Check(ClassifyGuestState(medevac) == GameUiMode::kGameplay,
        "resuming pause with stuck cs_byte (cs=1/0) stays kGameplay");
  state.SetUiContext(ClassifyGuestState(medevac), medevac, 6600);
  Check(!state.SnapshotAt(6600).items.empty() && state.SnapshotAt(6600).ui_pills.empty(),
        "post-medevac gameplay renders full touch controls with zero Skip/Pause pills");

  // 15. Last-resort anti-softlock: non-movie Skip stuck in kCutscene >=1.0s forces kGameplay.
  GuestSnapshot stuck_cs = medevac;
  stuck_cs.cutscene_mgr_playing = 1;
  state.SetUiContext(GameUiMode::kCutscene, stuck_cs, 7000);
  state.PointerDown(50, 0.50f * w, 0.50f * h, 7010);  // reveal Skip/Pause
  state.PointerUp(50, 7020);
  auto find_pill_local = [](const std::vector<UiPill>& pills, std::string_view id) -> const UiPill* {
    for (const UiPill& p : pills) {
      if (p.id == id) return &p;
    }
    return nullptr;
  };
  const auto stuck_pills = state.SnapshotAt(7030).ui_pills;
  const UiPill* stuck_skip = find_pill_local(stuck_pills, "ui_cutscene_skip");
  Check(stuck_skip != nullptr, "stuck non-movie cutscene reveals Skip pill");
  if (stuck_skip) {
    state.PointerDown(51, stuck_skip->nx * w, stuck_skip->ny * h, 7040);
    state.PointerUp(51, 7050);
    // Before 1000ms: still kCutscene.
    Check(state.UiMode() == GameUiMode::kCutscene,
          "non-movie Skip waits 1s before anti-softlock escape");
    // At >=1000ms: anti-softlock forces kGameplay and restores controls!
    Check(!state.SnapshotAt(8060).items.empty() && state.UiMode() == GameUiMode::kGameplay,
          "non-movie Skip stuck >=1s forces kGameplay and restores touch controls");
    // Next frame still reporting kCutscene stays rescued until cutscene exits.
    state.SetUiContext(GameUiMode::kCutscene, stuck_cs, 8100);
    Check(state.UiMode() == GameUiMode::kGameplay,
          "anti-softlock rescue persists while stuck non-movie cutscene flag remains set");
  }
  // Real Bink movie (movie_state == 1) must NOT trigger the 1s escape.
  GuestSnapshot fmv_cs = stuck_cs;
  fmv_cs.movie_player_ptr = 0x40003000u;
  fmv_cs.movie_state = 1;
  state.SetUiContext(GameUiMode::kCutscene, fmv_cs, 8200);
  state.PointerDown(52, 0.50f * w, 0.50f * h, 8210);
  state.PointerUp(52, 8220);
  const auto fmv_pills = state.SnapshotAt(8230).ui_pills;
  const UiPill* fmv_skip = find_pill_local(fmv_pills, "ui_cutscene_skip");
  if (fmv_skip) {
    state.PointerDown(53, fmv_skip->nx * w, fmv_skip->ny * h, 8240);
    state.PointerUp(53, 8250);
    Check(state.SnapshotAt(9400).items.empty() && state.UiMode() == GameUiMode::kCutscene,
          "real Bink FMV movie is unaffected by non-movie Skip escape");
  }
  // 14. Active loading tip ("Target-Lock...") keeps kLoading even when mission==4.
  GuestSnapshot load_tip = webzip;
  load_tip.qte_active = false;
  load_tip.loading_tip_active = true;
  Check(ClassifyGuestState(load_tip) == GameUiMode::kLoading,
        "loading_tip_active forces kLoading even when mission==4 & world_ready==1");
  // 15. Editor preview tab isolation (Default hides climb/talk; QTE hides all buttons).
  state.SetEditingLayout(true);
  state.SetPreviewContext(GameplayContext::kDefault);
  {
    const DrawList ed_def = state.SnapshotAt(6520);
    Check(find_item(ed_def, "climb") == nullptr && find_item(ed_def, "talk") == nullptr &&
              find_item(ed_def, "attack") != nullptr,
          "editor Default preview tab hides Airborne/Wall/Talk controls");
  }
  state.SetPreviewContext(GameplayContext::kQte);
  Check(state.SnapshotAt(6525).items.empty(),
        "editor QTE preview tab isolates ONLY the single QTE button");
  state.SetPreviewContext(std::nullopt);
  state.SetEditingLayout(false);

  // 13. Minimap drag > 10px from top-left default hands off seamlessly to lstick without pausing.
  state.SetUiContext(GameUiMode::kGameplay, webzip, 6550);
  state.PointerDown(42, 0.090f * w, 0.165f * h, 6600);
  state.PointerMove(42, 0.090f * w + 32.0f, 0.165f * h, 6610);
  Check(state.PointerTarget(42) == "lstick" && state.ReadAt(6615).thumb_lx > 0,
        "dragging >10px from minimap hands off seamlessly to lstick");
  state.PointerUp(42, 6620);
}

void TestStateMatrixInvariants() {
  using namespace wos::touch;
  using namespace wos::hooks;
  ControlState state;
  constexpr float w = 1280.0f;
  constexpr float h = 720.0f;
  state.SetWindowSize(w, h);
  state.SetLayout(DefaultLayout());

  auto find_pill = [](const std::vector<UiPill>& pills, std::string_view id) -> const UiPill* {
    for (const UiPill& p : pills) {
      if (p.id == id) return &p;
    }
    return nullptr;
  };

  // A. kStartScreen (touch mode): prompt is visible and tapping anywhere sends Start | A pulse.
  GuestSnapshot start_snap{};
  start_snap.memory_ready = true;
  start_snap.frontend_ptr = 0x40100000u;
  start_snap.start_screen_visible = true;
  state.SetUiContext(GameUiMode::kStartScreen, start_snap, 1000);
  Check(state.SnapshotAt(1000).ui_pills.size() == 1,
        "kStartScreen shows visible start prompt pill in touch mode");
  state.PointerDown(1, 0.25f * w, 0.30f * h, 1010);
  state.PointerUp(1, 1025);
  Check((state.ReadAt(1030).buttons & (kStart | kA)) == (kStart | kA),
        "kStartScreen tap anywhere sends Start | A pulse without dropping input");
  Check(state.ReadAt(1250).buttons == 0, "kStartScreen pulse clears cleanly");

  // B. kMenu (Main Menu & Pause Menu, touch mode, auto_hide = true AND auto_hide = false):
  //    menu navigation pills (D-Pad, A, B, < Tab / Tab >) are BOTH visible AND clickable;
  //    combat-only items are hidden when auto_hide = true.
  GuestSnapshot main_snap{};
  main_snap.memory_ready = true;
  main_snap.frontend_ptr = 0x40100000u;
  main_snap.main_menu_visible = true;
  state.SetAutoHideInMenus(true);
  state.SetUiContext(GameUiMode::kMenu, main_snap, 2000);
  {
    const auto dl = state.SnapshotAt(2000);
    Check(dl.items.empty(), "kMenu with auto_hide=true hides combat-only buttons");
    Check(find_pill(dl.ui_pills, "ui_menu_dp_down") != nullptr &&
              find_pill(dl.ui_pills, "ui_menu_confirm") != nullptr &&
              find_pill(dl.ui_pills, "ui_menu_back") != nullptr,
          "Main Menu auto_hide=true keeps D-Pad, A, B visible");
  }
  GuestSnapshot pause_snap{};
  pause_snap.memory_ready = true;
  pause_snap.frontend_ptr = 0x40100000u;
  pause_snap.pause_visible_byte = 1;
  pause_snap.pause_widget_visible = true;
  state.SetUiContext(GameUiMode::kMenu, pause_snap, 2100);
  {
    const auto dl = state.SnapshotAt(2100);
    const UiPill* a_pill = find_pill(dl.ui_pills, "ui_menu_confirm");
    const UiPill* lt_pill = find_pill(dl.ui_pills, "ui_menu_tab_prev");
    const UiPill* rt_pill = find_pill(dl.ui_pills, "ui_menu_tab_next");
    Check(dl.items.empty(), "Pause Menu with auto_hide=true hides combat-only buttons");
    Check(a_pill && lt_pill && rt_pill && find_pill(dl.ui_pills, "ui_menu_dp_up") &&
              find_pill(dl.ui_pills, "ui_menu_back"),
          "Pause Menu keeps D-Pad, A, B, < Tab (LT), Tab > (RT) visible");
    state.PointerDown(2, a_pill->nx * w, a_pill->ny * h, 2110);
    state.PointerUp(2, 2120);
    Check((state.ReadAt(2125).buttons & kA) != 0, "Pause Menu A pill is clickable");
    Check(state.ReadAt(2300).buttons == 0, "Pause Menu A clears cleanly");
    state.PointerDown(3, lt_pill->nx * w, lt_pill->ny * h, 2310);
    Check(state.ReadAt(2315).left_trigger == 255, "Pause Menu < Tab (LT) is clickable");
    state.PointerUp(3, 2320);
    Check(state.ReadAt(2500).left_trigger == 0, "< Tab clears");
  }

  state.SetAutoHideInMenus(false);
  {
    const auto dl = state.SnapshotAt(2550);
    const UiPill* b_pill = find_pill(dl.ui_pills, "ui_menu_back");
    Check(!dl.items.empty(), "kMenu with auto_hide=false keeps layout controls visible");
    Check(b_pill != nullptr && find_pill(dl.ui_pills, "ui_menu_dp_right") != nullptr &&
              find_pill(dl.ui_pills, "ui_menu_tab_next") != nullptr,
          "kMenu with auto_hide=false ALSO keeps D-Pad, A, B, Tabs visible");
    state.PointerDown(4, b_pill->nx * w, b_pill->ny * h, 2560);
    state.PointerUp(4, 2570);
    Check((state.ReadAt(2575).buttons & kB) != 0, "kMenu Back pill clickable when auto_hide=false");
    Check(state.ReadAt(2750).buttons == 0, "kMenu Back clears cleanly");
  }
  state.SetAutoHideInMenus(true);

  // C. kMenu with physical gamepad active: touch controls auto-hide (visuals + hitboxes off)
  //    and immediately return on screen touch.
  state.NotifyControllerInput(4000);
  Check(state.Modality() == InputModality::kController, "controller input switches modality");
  {
    const auto hidden_dl = state.SnapshotAt(4010);
    Check(hidden_dl.ui_pills.empty() && hidden_dl.items.empty(),
          "physical controller auto-hides all touch controls in kMenu");
    state.PointerDown(5, 0.115f * w, 0.876f * h, 4020);
    state.PointerUp(5, 4030);
    Check(state.Modality() == InputModality::kTouch, "screen touch restores touch modality");
    Check(state.ReadAt(4035).buttons == 0,
          "wake-up touch does not blindly trigger an auto-hidden button");
    Check(!state.SnapshotAt(4040).ui_pills.empty(),
          "menu touch controls immediately return after screen touch");
  }

  // D. Port Options Open (overlay_hidden_): virtual pad visuals AND hitboxes are both off.
  state.SetOverlayHidden(true);
  {
    const auto opt_dl = state.SnapshotAt(5000);
    Check(opt_dl.ui_pills.empty() && opt_dl.items.empty(),
          "Port Options Open hides all virtual pad visuals and pills");
    state.PointerDown(6, 0.89f * w, 0.87f * h, 5010);
    state.PointerUp(6, 5020);
    Check(state.ReadAt(5025).buttons == 0,
          "Port Options Open disables all virtual pad hitboxes");
  }
  state.SetOverlayHidden(false);

  // E. Black Transition / Loading / Boot Curtain (frontend_state == 0 and kLoading / kUnknown):
  //    ClassifyGuestState returns kLoading, and both visuals and hitboxes are off.
  GuestSnapshot curtain_snap{};
  curtain_snap.memory_ready = true;
  curtain_snap.frontend_ptr = 0x00BD4FA0u;
  curtain_snap.frontend_state = 0;  // Between Bink intro end and PRESS START (00:34-00:35)
  Check(ClassifyGuestState(curtain_snap) == GameUiMode::kLoading,
        "frontend_state=0 curtain between intro and PRESS START classifies as kLoading (never kGameplay)");
  state.SetUiContext(GameUiMode::kLoading, curtain_snap, 6000);
  {
    const auto cur_dl = state.SnapshotAt(6000);
    Check(cur_dl.ui_pills.empty() && cur_dl.items.empty(),
          "curtain/loading hides all visuals and pills");
    state.PointerDown(7, 0.145f * w, 0.665f * h, 6010);
    state.PointerUp(7, 6020);
    Check(state.ReadAt(6025).buttons == 0 && state.ReadAt(6025).thumb_lx == 0,
          "curtain/loading disables all touch hitboxes");
  }

  // F. Spider-Sense (LT) sets fe_load_flag_b = 1 while fe_state=4, state=0, world_ready=1, mask=0.
  //    Must remain GameUiMode::kGameplay and keep touch hitboxes active (never soft-lock on LT).
  GuestSnapshot sense_snap{};
  sense_snap.memory_ready = true;
  sense_snap.frontend_ptr = 0x00BD4FA0u;
  sense_snap.frontend_state = 4;
  sense_snap.game_ptr = 0x40000000u;
  sense_snap.game_load_state = 0;
  sense_snap.game_sub_state = 0;
  sense_snap.game_mission_state = 4;
  sense_snap.world_ready_byte = true;
  sense_snap.world_busy_nodes = 0;
  sense_snap.fe_load_flag_a = 0;
  sense_snap.fe_load_flag_b = 1;
  sense_snap.fe_load_mask = 0;
  Check(ClassifyGuestState(sense_snap) == GameUiMode::kGameplay,
        "Spider-Sense (fe_flags=0/1 during active street gameplay) remains kGameplay");
  state.SetUiContext(GameUiMode::kGameplay, sense_snap, 7000);
  {
    const auto sense_dl = state.SnapshotAt(7000);
    float btn_x = 0.0f;
    float btn_y = 0.0f;
    bool found_btn = false;
    for (const auto& it : sense_dl.items) {
      if (it.control && it.control->kind == ControlKind::kButton && it.control->button != 0) {
        btn_x = it.x;
        btn_y = it.y;
        found_btn = true;
        break;
      }
    }
    Check(found_btn, "Spider-Sense keeps touch controls visible during gameplay");
    state.PointerDown(8, btn_x, btn_y, 7010);
    const auto st = state.ReadAt(7015);
    state.PointerUp(8, 7020);
    Check(st.buttons != 0, "Spider-Sense does not lock out touch button presses");
  }
}

void TestPolishAndQol() {
  using namespace wos::touch;
  using namespace wos::hooks;

  // 1. Mission-2+ QTE & interactive prompt classifier (exact _013.log strings!).
  int32_t bid = -1;
  const char* label = nullptr;
  Check(ClassifyTildePrompt("Press ~circle to grab and throw a vehicle", "~circle", &bid, &label) ==
                TildePromptKind::kQte &&
            bid == guest_addrs::kGameBtnB && std::string_view(label ? label : "") == "GRAB",
        "Venom mission vehicle grab prompt illuminates B with GRAB badge");
  Check(ClassifyTildePrompt("Rapidly press ~square to break free", "~square", &bid, &label) ==
                TildePromptKind::kQte &&
            bid == guest_addrs::kGameBtnX && std::string_view(label ? label : "") == "MASH",
        "grapple-escape prompt illuminates X with MASH badge");
  Check(ClassifyTildePrompt("Quickly press ~circle to save civilians", "~circle", &bid, &label) ==
                TildePromptKind::kQte &&
            bid == guest_addrs::kGameBtnB && std::string_view(label ? label : "") == "SAVE",
        "save civilians QTE illuminates B with SAVE badge");
  Check(ClassifyTildePrompt("Tap ~swing once to Web-Zip", "~swing", &bid, &label) ==
                TildePromptKind::kQte &&
            bid == guest_addrs::kGameBtnRT && std::string_view(label ? label : "") == "WEB-ZIP",
        "Web-Zip QTE illuminates RT with WEB-ZIP badge");
  Check(ClassifyTildePrompt("Press ~square to attack enemies on the ground", "~square", &bid,
                            &label) == TildePromptKind::kNone,
        "passive combat tutorial stays non-QTE (does not dim gameplay)");
  Check(ClassifyTildePrompt("Pulling and holding ~l2 identifies enemies with your Spider-Sense",
                            "~l2", &bid, &label) == TildePromptKind::kNone,
        "passive Spider-Sense tutorial stays non-QTE");
  Check(ClassifyTildePrompt(
            "Target-Lock (tap ~l2) civilians, then press ~circle, to zip to their rescue", "~l2",
            &bid, &label) == TildePromptKind::kLoadingTip,
        "loading tip classifies as kLoadingTip");

  // 2. Idle auto-hide (default 7s, 350ms fade, QTE keeps visible, zero dead tap on wake).
  ControlState state;
  constexpr float w = 1280.0f;
  constexpr float h = 720.0f;
  state.SetWindowSize(w, h);
  state.SetLayout(DefaultLayout());
  Check(state.GetAutoHideSeconds() == 7, "auto-hide idle timeout defaults to 7s");
  GuestSnapshot gp{};
  gp.memory_ready = true;
  gp.frontend_ptr = 0x40100000u;
  gp.frontend_state = 4;
  gp.game_ptr = 0x40002000u;
  gp.game_mission_state = 4;
  gp.world_ready_byte = 1;
  state.SetUiContext(GameUiMode::kGameplay, gp, 1000);
  CheckNear(state.SnapshotAt(7900).auto_hide_alpha, 1.0f, 1e-3f,
            "controls stay full opacity before 7s idle timeout");
  const DrawList fading = state.SnapshotAt(8175);
  Check(fading.auto_hide_alpha > 0.2f && fading.auto_hide_alpha < 0.8f &&
            state.HasActiveAnimation(8175),
        "controls smoothly fade over 350ms after 7s idle");
  const DrawList hidden = state.SnapshotAt(8400);
  Check(hidden.idle_hidden && hidden.auto_hide_alpha <= 0.001f,
        "controls reach 0.0 alpha once 7s + 350ms fade completes");
  // Active QTE immediately keeps controls visible.
  GuestSnapshot qte_gp = gp;
  qte_gp.qte_active = true;
  qte_gp.qte_button_id = guest_addrs::kGameBtnB;
  state.SetUiContext(GameUiMode::kGameplay, qte_gp, 8500);
  CheckNear(state.SnapshotAt(8500).auto_hide_alpha, 1.0f, 1e-3f,
            "active QTE overrides idle auto-hide immediately");
  // Return to idle, let hide again, then tap Attack: MUST BOTH wake AND fire kX!
  state.SetUiContext(GameUiMode::kGameplay, gp, 8600);
  Check(state.SnapshotAt(16000).idle_hidden, "controls hide again after 7s idle");
  const Layout base_layout = state.GetLayout();
  const Control* atk = base_layout.Find("attack");
  Check(atk != nullptr, "default layout contains attack control");
  state.PointerDown(60, atk->x * w, atk->y * h, 16050);
  CheckNear(state.SnapshotAt(16050).auto_hide_alpha, 1.0f, 1e-3f,
            "wake touch restores controls to full opacity immediately");
  Check((state.ReadAt(16055).buttons & kX) != 0,
        "wake touch processes Attack immediately (zero dead tap)");
  state.PointerUp(60, 16080);

  // 3. Customizable HUD widgets: Top-Left Minimap default, JSON persistence, clamping, hitbox sync.
  const Layout def = DefaultLayout();
  Check(def.hud_minimap.x < 0.20f && def.hud_minimap.y < 0.30f,
        "Minimap defaults to Top-Left (clear of left thumb/stick)");
  Check(def.hud_boss_bar.x > 0.35f && def.hud_boss_bar.x < 0.65f && def.hud_boss_bar.y < 0.20f,
        "Boss Bar defaults to Top-Center (clear of Minimap & FPS counter)");
  Check(def.hud_fps.x > 0.45f && def.hud_fps.x < 0.70f && def.hud_fps.y > 0.04f &&
            def.hud_fps.y < 0.14f,
        "FPS Meter defaults cleanly between < Tab and PAUSE MENU / Back");
  state.MoveHudWidget("hud_fps", 0.15f, 0.90f);
  state.ScaleHudWidget("hud_fps", 1.25f);
  const Layout fps_moved = state.GetLayout();
  const auto fps_parsed = LayoutFromJson(LayoutToJson(fps_moved));
  Check(fps_parsed.has_value() && std::fabs(fps_parsed->hud_fps.x - fps_moved.hud_fps.x) < 1e-3f &&
            std::fabs(fps_parsed->hud_fps.scale - 1.25f) < 1e-3f,
        "hud_fps round-trips cleanly through layout JSON");
  state.ResetHudWidget("hud_fps");
  CheckNear(state.GetLayout().hud_fps.x, def.hud_fps.x, 1e-4f,
            "ResetHudWidget restores hud_fps default");

  // Regression: exact main.72 CONTINUE loaded-save snapshot must enter kGameplay (not kLoading).
  GuestSnapshot cont_snap{};
  cont_snap.memory_ready = true;
  cont_snap.game_ptr = 0x00BD0000;
  cont_snap.frontend_ptr = 0x00BD4FA0;
  cont_snap.frontend_state = 4;
  cont_snap.game_load_state = 0;
  cont_snap.game_sub_state = 0;
  cont_snap.game_mission_state = 1;
  cont_snap.world_ready_byte = 1;
  cont_snap.world_busy_nodes = 0;
  cont_snap.fe_load_flag_a = 0;
  cont_snap.fe_load_flag_b = 0;
  cont_snap.fe_load_mask = 0;
  cont_snap.qte_banner_active = true;
  cont_snap.hud_visible = false;
  cont_snap.movie_state = 2;
  Check(ClassifyGuestState(cont_snap) == GameUiMode::kGameplay,
        "main.72 CONTINUE save (mission=1, mask=0, banner=1, hud_vis=0) enters kGameplay");
  cont_snap.loading_tip_active = true;
  Check(ClassifyGuestState(cont_snap) == GameUiMode::kGameplay,
        "stale loading_tip_active cannot trap live loaded save in kLoading");
  cont_snap.loading_tip_active = false;
  cont_snap.fe_load_mask = 0x8;
  Check(ClassifyGuestState(cont_snap) == GameUiMode::kLoading,
        "mission=1 with mask=0x8 still stays in kLoading");
  cont_snap.fe_load_mask = 0;
  cont_snap.game_mission_state = 0;
  Check(ClassifyGuestState(cont_snap) == GameUiMode::kLoading,
        "mission=0 still stays in kLoading");
  state.MoveHudWidget("hud_minimap", 0.85f, 0.25f);
  state.ScaleHudWidget("hud_minimap", 2.5f);  // must clamp to 1.50
  const Layout moved = state.GetLayout();
  Check(moved.hud_minimap.scale <= 1.501f && moved.hud_minimap.x > 0.80f,
        "HUD widget move/scale persists & clamps cleanly");
  const std::string saved_json = LayoutToJson(moved);
  const auto parsed = LayoutFromJson(saved_json);
  Check(parsed.has_value() && std::fabs(parsed->hud_minimap.x - moved.hud_minimap.x) < 1e-3f &&
            std::fabs(parsed->hud_minimap.scale - 1.50f) < 1e-3f,
        "HUD widget transforms round-trip cleanly through layout JSON");
  // Minimap pause hitbox tracks the moved minimap and ignores the old spot!
  state.PointerDown(61, 0.090f * w, 0.165f * h, 16200);
  state.PointerUp(61, 16220);
  Check((state.ReadAt(16225).buttons & kStart) == 0,
        "tapping old minimap position does NOT pause after moving minimap");
  state.PointerDown(62, moved.hud_minimap.x * w, moved.hud_minimap.y * h, 16240);
  state.PointerUp(62, 16260);
  Check((state.ReadAt(16265).buttons & kStart) != 0,
        "tapping moved minimap pauses cleanly");
  (void)state.ReadAt(16450);
  state.ResetHudWidget("hud_minimap");
  CheckNear(state.GetLayout().hud_minimap.x, def.hud_minimap.x, 1e-4f,
            "ResetHudWidget restores Top-Left default");

  // 4. Swing Boost Assist: sliding from Swing toward Boost latches A (Boost), NEVER L3/LS.
  state.SetSwingBoostAssist(true);
  const Control* sw = base_layout.Find("swing");
  const Control* bo = base_layout.Find("boost");
  Check(sw != nullptr && bo != nullptr, "default layout contains swing & boost controls");
  state.PointerDown(63, sw->x * w, sw->y * h, 16500);
  Check(state.ReadAt(16505).right_trigger == 255 &&
            (state.ReadAt(16505).buttons & kLeftThumb) == 0,
        "holding Swing emits RT=255 without LS before slide");
  state.PointerMove(63, sw->x * w, sw->y * h - 0.16f * h, 16510);
  const PadState swipe_vert = state.ReadAt(16512);
  Check(swipe_vert.right_trigger == 255 && (swipe_vert.buttons & kLeftThumb) == 0,
        "swiping Swing vertically never triggers Suit Switch (L3)");
  state.PointerMove(63, bo->x * w, bo->y * h, 16520);
  const PadState boosted = state.ReadAt(16525);
  Check(boosted.right_trigger == 255 && (boosted.buttons & kA) != 0 &&
            (boosted.buttons & kLeftThumb) == 0,
        "sliding Swing toward Boost latches A boost while keeping RT=255 and never L3");
  state.PointerUp(63, 16540);
  Check(state.ReadAt(16545).right_trigger == 0 && (state.ReadAt(16545).buttons & kA) == 0 &&
            (state.ReadAt(16545).buttons & kLeftThumb) == 0,
        "releasing Swing clears both RT and boost");

  // 5. Focus-loss / backgrounding clears all held inputs & Android Back pauses kGameplay.
  state.PointerDown(64, atk->x * w, atk->y * h, 16600);
  Check((state.ReadAt(16605).buttons & kX) != 0, "Attack held before focus loss");
  state.ReleaseAll();
  Check(state.ReadAt(16610).buttons == 0, "ReleaseAll clears held inputs cleanly");
  state.TriggerBackAction(16620);
  Check((state.ReadAt(16625).buttons & kStart) != 0,
        "Android Back in kGameplay emits Start (Pause)");
}

void TestPhysicalControllerMode() {
  using namespace wos::touch;
  using namespace wos::hooks;

  ControlState state;
  Check(!IsPhysicalControllerActive() && ActivePhysicalControllerType() == 0,
        "unified physical-controller public API reports inactive on host before monitor");
  constexpr float w = 1280.0f;
  constexpr float h = 720.0f;
  state.SetWindowSize(w, h);
  state.SetLayout(DefaultLayout());
  const Layout pad_test_layout = state.GetLayout();
  const Control* atk = pad_test_layout.Find("attack");
  Check(atk != nullptr, "physical controller test has attack control");

  GuestSnapshot gameplay{};
  gameplay.memory_ready = true;
  gameplay.frontend_ptr = 0x40100000u;
  gameplay.frontend_state = 4;
  gameplay.game_ptr = 0x40002000u;
  gameplay.game_mission_state = 4;
  gameplay.world_ready_byte = 1;
  state.SetUiContext(GameUiMode::kGameplay, gameplay, 1000);
  Check(!state.SnapshotAt(1000).items.empty(), "touch controls visible before controller connect");
  Check(state.WantsTouchPrompts(false), "touch prompts active in gameplay before connect");

  const DiagSink previous_diag = Diag();
  Diag() = &CaptureDiag;
  g_last_diag.clear();
  Check(state.PhysicalControllerPromptSet() == ControllerPromptSet::kXbox360 &&
            state.PhysicalControllerSdlType() == 0,
        "no active controller type/prompt set before connect");
  state.SetPhysicalControllerConnected(true, "Test Pad", "Xbox 360", ControllerPromptSet::kXbox360,
                                       1, 0x045e, 0x028e);
  Check(g_last_diag ==
            "[input] physical controller connected: name='Test Pad' type=Xbox 360 "
            "vid=0x045e pid=0x028e -> controller mode ON (touch hidden, native HUD restored, "
            "prompts=Xbox 360)",
        "physical controller connect logs the exact touch-off transition");
  Check(state.PhysicalControllerConnected(), "physical controller connection state stored");
  Check(state.PhysicalControllerPromptSet() == ControllerPromptSet::kXbox360 &&
            state.PhysicalControllerSdlType() == 1,
        "physical controller connection exposes prompt set and SDL type");
  Check(state.Modality() == InputModality::kController,
        "physical controller connect switches modality to controller");
  Check(!state.WantsTouchPrompts(false) && !state.WantsTouchPrompts(true),
        "physical controller connection forbids Touch prompts in every mode");
  g_last_diag.clear();
  state.SetPhysicalControllerConnected(true, "Test Pad 2", "PlayStation 5",
                                       ControllerPromptSet::kPlayStation, 5);
  Check(g_last_diag.empty(), "duplicate controller connect does not repeat the transition log");
  Check(state.PhysicalControllerPromptSet() == ControllerPromptSet::kPlayStation &&
            state.PhysicalControllerSdlType() == 5,
        "duplicate connect keeps metadata/type synced without a transition");
  Check(!state.WantsTouchPrompts(false) && !state.WantsTouchPrompts(true),
        "duplicate connect cannot restore Touch prompts");
  state.SetSpecialWheelOpen(true);
  state.SetAlliesOpen(true);
  {
    const DrawList hidden = state.SnapshotAt(1005);
    Check(hidden.items.empty() && hidden.ui_pills.empty(),
          "physical controller connection hides gameplay touch visuals and hitboxes");
    Check(!hidden.special_open && !hidden.allies_open,
          "physical controller connection refuses touch radial wheel and allies drawer");
  }
  if (atk != nullptr) {
    state.PointerDown(70, atk->x * w, atk->y * h, 1010);
    state.PointerMove(70, atk->x * w + 24.0f, atk->y * h, 1012);
    const PadState held = state.ReadAt(1015);
    state.PointerUp(70, 1020);
    Check(held.buttons == 0 && held.left_trigger == 0 && held.right_trigger == 0 &&
              held.thumb_lx == 0 && held.thumb_ly == 0,
          "physical controller connection ignores gameplay touch pointers and virtual pad output");
    Check(state.ReadAt(1025).buttons == 0,
          "ignored touch pointer cannot leak a delayed button press");
  }
  state.NotifyTouchInput(1030);
  Check(state.Modality() == InputModality::kController &&
            !state.WantsTouchPrompts(false),
        "touch activity cannot switch prompts back to Touch while controller is connected");
  Check(state.ReadUiNavPad(1031).buttons == 0,
        "physical controller connection neutralizes touch UI navigation pad");
  state.PulseButton(kA, 150, 1032);
  Check(state.ReadAt(1035).buttons == 0,
        "physical controller connection suppresses touch-triggered pulses");

  // Start screen: pill, visuals and pointer ignores.
  GuestSnapshot start{};
  start.memory_ready = true;
  start.frontend_ptr = 0x40100000u;
  start.start_screen_visible = true;
  state.SetUiContext(GameUiMode::kStartScreen, start, 1100);
  Check(state.SnapshotAt(1100).ui_pills.empty(),
        "physical controller connection hides Start Screen touch prompt");
  state.PointerDown(71, 0.25f * w, 0.30f * h, 1105);
  state.PointerUp(71, 1110);
  Check(state.ReadAt(1115).buttons == 0,
        "physical controller connection ignores Start Screen touch pointer");

  // Main Menu: navigation pills hidden and touches cannot drive menu.
  GuestSnapshot menu{};
  menu.memory_ready = true;
  menu.frontend_ptr = 0x40100000u;
  menu.main_menu_visible = true;
  state.SetUiContext(GameUiMode::kMenu, menu, 1200);
  Check(state.SnapshotAt(1200).ui_pills.empty() && state.SnapshotAt(1200).items.empty(),
        "physical controller connection hides Main Menu touch pills");
  state.PointerDown(72, 0.115f * w, 0.876f * h, 1205);
  state.PointerUp(72, 1210);
  Check(state.ReadAt(1215).buttons == 0 && state.UiMode() == GameUiMode::kMenu,
        "physical controller connection ignores Main Menu touch pointer");
  state.QueueMenuAction(MenuTapAction{2, true}, 1216);
  Check(state.ReadAt(1220).buttons == 0 && state.ReadUiNavPad(1221).buttons == 0,
        "physical controller connection suppresses queued menu touch actions");

  // Cutscene: reveal tap does nothing and Skip/Pause pills stay absent.
  GuestSnapshot cutscene{};
  cutscene.memory_ready = true;
  cutscene.frontend_ptr = 0x40100000u;
  cutscene.frontend_state = 4;
  cutscene.game_ptr = 0x40002000u;
  cutscene.game_mission_state = 4;
  cutscene.world_ready_byte = 1;
  cutscene.cutscene_mgr_ptr = 0x40001000u;
  cutscene.cutscene_active_byte = 1;
  cutscene.cutscene_mgr_playing = 1;
  state.SetUiContext(GameUiMode::kCutscene, cutscene, 1300);
  Check(state.SnapshotAt(1300).ui_pills.empty(),
        "physical controller connection hides Cutscene Skip/Pause pills");
  state.PointerDown(73, 0.50f * w, 0.50f * h, 1305);
  state.PointerUp(73, 1310);
  Check(state.SnapshotAt(1320).ui_pills.empty() &&
            !state.SnapshotAt(1320).cutscene_hud_visible && state.ReadAt(1325).buttons == 0,
        "physical controller connection ignores Cutscene reveal touch");

  // Gameplay QTE: no illuminated touch QTE button, custom touch QTE icon, Spider-Sense eye or
  // pointer response while the physical controller shows the guest's native prompt.
  GuestSnapshot qte = gameplay;
  qte.qte_active = true;
  qte.qte_button_id = guest_addrs::kGameBtnB;
  qte.spider_sense_active = true;
  state.SetUiContext(GameUiMode::kGameplay, qte, 1400);
  {
    const DrawList qte_hidden = state.SnapshotAt(1400);
    Check(qte_hidden.items.empty() && !qte_hidden.qte_active && !qte_hidden.spider_sense_active,
          "physical controller connection hides gameplay QTE touch controls, custom icons and "
          "prompt state");
  }
  state.PointerDown(74, 0.82f * w, 0.65f * h, 1405);
  state.PointerUp(74, 1410);
  Check(state.ReadAt(1415).buttons == 0,
        "physical controller connection ignores QTE touch pointer");

  // Story-choice QTE/moral fork overlays are touch-only and must stay absent as well.
  GuestSnapshot story = gameplay;
  story.story_choice_active = true;
  state.SetUiContext(GameUiMode::kGameplay, story, 1450);
  {
    const DrawList story_hidden = state.SnapshotAt(1450);
    Check(story_hidden.items.empty() && !story_hidden.story_choice_active,
          "physical controller connection hides story-choice touch overlay");
  }

  // Disconnect restores touch controls, input and Touch prompts without restart.
  state.SetUiContext(GameUiMode::kGameplay, gameplay, 1500);
  g_last_diag.clear();
  state.SetPhysicalControllerConnected(false);
  Check(g_last_diag ==
            "[input] all physical controllers disconnected -> controller mode OFF (touch & mobile HUD restored)",
        "physical controller disconnect logs the exact touch-restore transition");
  Check(!state.PhysicalControllerConnected(), "physical controller disconnect clears state");
  Check(state.PhysicalControllerPromptSet() == ControllerPromptSet::kXbox360 &&
            state.PhysicalControllerSdlType() == 0,
        "physical controller disconnect resets prompt set and SDL type");
  Check(state.Modality() == InputModality::kTouch,
        "physical controller disconnect restores touch modality");
  Check(state.WantsTouchPrompts(false), "physical controller disconnect restores Touch prompts");
  Check(state.WantsTouchPrompts(true), "menu stays on Touch prompts in touch-only mode");
  Check(!state.SnapshotAt(1510).items.empty(),
        "physical controller disconnect restores gameplay touch controls");
  if (atk != nullptr) {
    state.PointerDown(75, atk->x * w, atk->y * h, 1520);
    Check((state.ReadAt(1525).buttons & kX) != 0,
          "physical controller disconnect restores gameplay touch input");
    state.PointerUp(75, 1530);
    Check(state.ReadAt(1540).buttons == 0, "restored touch input releases cleanly");
  }
  state.SetUiContext(GameUiMode::kMenu, menu, 1600);
  Check(!state.SnapshotAt(1600).ui_pills.empty(),
        "physical controller disconnect restores menu touch pills");
  Diag() = previous_diag;
}

void TestUpgradesPreviewMovieAndControllerLock() {
  using wos::hooks::ClassifyGuestState;
  using wos::hooks::GameUiMode;
  using wos::hooks::GuestSnapshot;
  using wos::touch::ControllerPromptSet;
  using wos::touch::ControlState;
  using wos::touch::DrawList;
  using wos::touch::InputModality;

  // Embedded Bink preview movie inside Pause -> Upgrades must stay in kMenu (never kCutscene).
  GuestSnapshot upgrades_movie;
  upgrades_movie.memory_ready = true;
  upgrades_movie.frontend_ptr = 0x00BD4FA0u;
  upgrades_movie.frontend_state = 4;
  upgrades_movie.pause_widget_visible = true;
  upgrades_movie.map_or_upgrade_visible = true;
  upgrades_movie.movie_player_ptr = 0x01000000u;
  upgrades_movie.movie_state = 1;
  Check(ClassifyGuestState(upgrades_movie) == GameUiMode::kMenu,
        "Upgrades preview movie with pause=1 stays in kMenu");

  GuestSnapshot upgrades_bink_only = upgrades_movie;
  upgrades_bink_only.pause_widget_visible = false;
  upgrades_bink_only.movie_player_ptr = 0;
  upgrades_bink_only.movie_state = 0;
  upgrades_bink_only.bink_stream_handle = 0xF80000CCu;
  Check(ClassifyGuestState(upgrades_bink_only) == GameUiMode::kMenu,
        "Upgrades preview Bink handle stays in kMenu");

  GuestSnapshot main_menu_movie;
  main_menu_movie.memory_ready = true;
  main_menu_movie.main_menu_visible = true;
  main_menu_movie.movie_player_ptr = 0x01000000u;
  main_menu_movie.movie_state = 1;
  Check(ClassifyGuestState(main_menu_movie) == GameUiMode::kMenu,
        "Main menu background movie stays in kMenu");

  // Fullscreen story cutscene (no menu/pause/upgrade/dialog) still classifies as kCutscene.
  GuestSnapshot story_movie;
  story_movie.memory_ready = true;
  story_movie.movie_player_ptr = 0x01000000u;
  story_movie.movie_state = 1;
  Check(ClassifyGuestState(story_movie) == GameUiMode::kCutscene,
        "Fullscreen movie with no menu/pause/upgrade enters kCutscene");

  // Touch player inside Upgrades with preview movie keeps Upgrades touch controls (no Skip/Pause)
  // and keeps controller prompts in menu UI.
  ControlState state;
  state.SetEnabled(true);
  state.SetWindowSize(2400.0f, 1080.0f);
  state.SetOverlayHidden(false);
  state.SetUiPillsVisible(true);
  state.SetUiTouchAllowed(true);
  state.SetUiContext(ClassifyGuestState(upgrades_movie), upgrades_movie, 100);
  const DrawList touch_upgrades = state.SnapshotAt(100);
  bool has_back = false, has_lb = false, has_rb = false, has_auto = false, has_skip = false;
  for (const auto& p : touch_upgrades.ui_pills) {
    if (p.id == "ui_menu_back") has_back = true;
    if (p.id == "ui_menu_lb") has_lb = true;
    if (p.id == "ui_menu_rb") has_rb = true;
    if (p.id == "ui_menu_auto_upgrade") has_auto = true;
    if (p.id == "ui_cs_skip" || p.id == "ui_cs_pause") has_skip = true;
  }
  Check(has_back && has_lb && has_rb && has_auto && !has_skip,
        "Upgrades preview movie on touch keeps Back/LB/RB/Auto-Upg and never shows Skip/Pause");
  Check(state.WantsTouchPrompts(true),
        "Upgrades menu keeps Touch prompts in touch-only mode");

  // Physical controller inside Upgrades preview movie hides 100% of pills/buttons and locks prompts.
  state.SetPhysicalControllerConnected(true, "DualSense", "PlayStation 5",
                                       ControllerPromptSet::kXbox360, 5, 0x054c, 0x0ce6);
  state.SetUiContext(ClassifyGuestState(upgrades_movie), upgrades_movie, 200);
  state.PointerDown(1, 500.0f, 500.0f, 210);
  state.PointerUp(1, 220);
  const DrawList pad_upgrades = state.SnapshotAt(230);
  Check(pad_upgrades.items.empty() && pad_upgrades.ui_pills.empty(),
        "Physical controller hides all touch controls during Upgrades preview movie");
  Check(!state.WantsTouchPrompts(false) && state.Modality() == InputModality::kController,
        "Pointer tap does not break physical controller lock or flip prompts to Touch");
}

void TestHudHealthMigration() {
  // Regression for Poco X7 Pro (036.log): saved {0.255, 0.100} and old default {0.285, 0.105}
  // were skipped by the old exact {0.238, 0.095} migration and projected to (-353.20, 804.40).
  const wos::touch::Layout def_ui = wos::touch::DefaultLayout();
  Check(std::fabs(def_ui.hud_health.x - 0.795f) < 0.001f &&
            std::fabs(def_ui.hud_health.y - 0.870f) < 0.001f &&
            std::fabs(def_ui.hud_health.scale - 1.00f) < 0.001f,
        "hud_health default matches exact guest node baseline (0.795, 0.870, 1.0)");

  const std::string legacy_poco = R"({"version":7,"hud_widgets":{"health":{"x":0.255,"y":0.100,"scale":1.0}}})";
  const auto migrated_poco = wos::touch::LayoutFromJson(legacy_poco);
  Check(migrated_poco.has_value() &&
            std::fabs(migrated_poco->hud_health.x - 0.795f) < 0.001f &&
            std::fabs(migrated_poco->hud_health.y - 0.870f) < 0.001f &&
            std::fabs(migrated_poco->hud_health.scale - 1.00f) < 0.001f,
        "legacy top-left hud_health (0.255, 0.100) migrates to native baseline");

  const std::string legacy_default = R"({"version":7,"hud_widgets":{"health":{"x":0.285,"y":0.105,"scale":1.1}}})";
  const auto migrated_def = wos::touch::LayoutFromJson(legacy_default);
  Check(migrated_def.has_value() &&
            std::fabs(migrated_def->hud_health.x - 0.795f) < 0.001f &&
            std::fabs(migrated_def->hud_health.y - 0.870f) < 0.001f &&
            std::fabs(migrated_def->hud_health.scale - 1.00f) < 0.001f,
        "legacy default hud_health (0.285, 0.105) migrates to native baseline");

  const std::string old_bottom_default =
      R"({"version":7,"hud_widgets":{"health":{"x":0.900,"y":0.920,"scale":0.80}}})";
  const auto migrated_bottom = wos::touch::LayoutFromJson(old_bottom_default);
  Check(migrated_bottom.has_value() &&
            std::fabs(migrated_bottom->hud_health.x - 0.795f) < 0.001f &&
            std::fabs(migrated_bottom->hud_health.y - 0.870f) < 0.001f &&
            std::fabs(migrated_bottom->hud_health.scale - 1.00f) < 0.001f,
        "f64ec74 migrated health (0.900, 0.920, 0.80) returns to native baseline");

  const std::string valid_bottom = R"({"version":7,"hud_widgets":{"health":{"x":0.74,"y":0.84,"scale":0.95}}})";
  const auto kept = wos::touch::LayoutFromJson(valid_bottom);
  Check(kept.has_value() &&
            std::fabs(kept->hud_health.x - 0.74f) < 0.001f &&
            std::fabs(kept->hud_health.y - 0.84f) < 0.001f,
        "custom bottom-right hud_health position is preserved");

  // Moving health further right/down than native baseline would clip off-frame: clamp it.
  const std::string clipped =
      R"({"version":7,"hud_widgets":{"health":{"x":0.900,"y":0.930,"scale":1.0}}})";
  const auto clamped = wos::touch::LayoutFromJson(clipped);
  Check(clamped.has_value() && clamped->hud_health.x <= 0.7951f &&
            clamped->hud_health.y <= 0.8701f,
        "off-screen bottom-right hud_health positions clamp to native baseline bounds");
  wos::touch::ControlState hs;
  hs.SetLayout(wos::touch::DefaultLayout());
  hs.MoveHudWidget("hud_health", 0.890f, 0.910f);
  Check(hs.GetLayout().hud_health.x <= 0.7951f && hs.GetLayout().hud_health.y <= 0.8701f,
        "HUD editor cannot drag health off the bottom-right corner");
}

void TestSpecialWheelAllSuits() {
  using namespace wos::touch;
  using namespace wos::hooks;
  using UA = UnlockedAbilities;

  UnlockedAbilities all{};
  all.valid = true;
  for (const char* id : {"RISING_WEB_1", "MULTI_FURY_1", "WEB_BLIZZARD_1", "GROUND_POUND_1",
                         "BEATDOWN_1", "ICHOR_GRASP_1"}) {
    ApplyUpgradeIdToAbilities(id, 3, all);
  }
  Check(all.Has(UA::kRedSpecialRisingWeb) && all.Has(UA::kRedSpecialMultiFury) &&
            all.Has(UA::kRedSpecialWebBlizzard) && all.Has(UA::kBlackSpecialGroundPound) &&
            all.Has(UA::kBlackSpecialBeatdown) && all.Has(UA::kBlackSpecialIchorGrasp),
        "UpgradeMgr decodes all 3 Red + all 3 Black Special attacks");

  const float w = 2400.0f;
  const float h = 1080.0f;
  const Control* sp = DefaultLayout().Find("special");
  Check(sp != nullptr, "default layout has Special control");

  auto configure_state = [&](ControlState& st, bool black_suit, bool red_only, bool black_only,
                             IconTheme theme) {
    st.SetLayout(DefaultLayout());
    st.SetEnabled(true);
    st.SetWindowSize(w, h);
    st.SetSmartMorph(false);
    st.SetIconTheme(theme);
    GuestSnapshot snap{};
    snap.memory_ready = true;
    snap.gameplay_state_valid = true;
    snap.frontend_state = 4;
    snap.game_ptr = 0x40000000u;
    snap.world_ready_byte = 1;
    snap.spidey_mode = 1;
    snap.combo_count = 5;  // ground combat exposes Special
    snap.is_black_suit = black_suit;
    snap.abilities = all;
    if (red_only) {
      snap.abilities.bits &= ~(UA::kBlackSpecialGroundPound | UA::kBlackSpecialBeatdown |
                               UA::kBlackSpecialIchorGrasp);
    }
    if (black_only) {
      snap.abilities.bits &= ~(UA::kRedSpecialRisingWeb | UA::kRedSpecialMultiFury |
                               UA::kRedSpecialWebBlizzard);
    }
    st.SetUiContext(GameUiMode::kGameplay, snap, 1000);
  };

  auto banner_item = [](const DrawList& dl) -> const DrawItem* {
    for (const DrawItem& it : dl.items) {
      if (it.control && it.control->id == "special") return &it;
    }
    return nullptr;
  };

  // Red suit while cosmetic icon theme is locked to Symbiote: all 3 Red specials still work.
  {
    ControlState st;
    configure_state(st, false, true, false, IconTheme::kSymbiote);
    const DrawList dl = st.SnapshotAt(1010);
    Check(banner_item(dl) != nullptr, "Red suit Special stays visible with locked Symbiote theme");
    Check(dl.special_slots_unlocked[0] && dl.special_slots_unlocked[1] &&
              dl.special_slots_unlocked[2],
          "all 3 Red specials available regardless of cosmetic icon theme");
    st.SetSpecialWheelOpen(true);
    Check(st.SnapshotAt(1020).special_slots_unlocked[0] &&
              st.SnapshotAt(1020).special_slots_unlocked[1] &&
              st.SnapshotAt(1020).special_slots_unlocked[2],
          "Red special radial exposes RISING/FURY/BLIZZARD");
  }
  // Black suit while cosmetic icon theme is locked to Classic: all 3 Black specials still work.
  {
    ControlState st;
    configure_state(st, true, false, true, IconTheme::kClassic);
    const DrawList dl = st.SnapshotAt(1010);
    Check(banner_item(dl) != nullptr, "Black suit Special stays visible with locked Classic theme");
    Check(dl.special_slots_unlocked[0] && dl.special_slots_unlocked[1] &&
              dl.special_slots_unlocked[2],
          "all 3 Black specials available regardless of cosmetic icon theme");
    st.SetSpecialWheelOpen(true);
    Check(st.SnapshotAt(1020).special_slots_unlocked[0] &&
              st.SnapshotAt(1020).special_slots_unlocked[1] &&
              st.SnapshotAt(1020).special_slots_unlocked[2],
          "Black special radial exposes POUND/BEATDOWN/GRASP");
    // Hold-slide each Black petal emits exact LB+X / LB+Y / LB+B.
    const float r = std::min(w, h) * 0.155f;
    const float ox[3] = {-1.02f * r, -0.76f * r, 0.02f * r};
    const float oy[3] = {-0.10f * r, 0.72f * r, 0.98f * r};
    const uint16_t faces[3] = {kX, kY, kB};
    for (int i = 0; i < 3; ++i) {
      const int64_t t = 2000 + i * 400;
      st.PointerDown(100 + i, sp->x * w, sp->y * h, t);
      st.PointerMove(100 + i, sp->x * w + ox[i], sp->y * h + oy[i], t + 10);
      st.PointerUp(100 + i, t + 20);
      const PadState p = st.ReadAt(t + 25);
      Check((p.buttons & (kLeftShoulder | faces[i])) == (kLeftShoulder | faces[i]),
            "Black special petal fires atomic LB + X/Y/B");
    }
  }
}

void TestPromptSwitchingAndControllerLock() {
  wos::touch::ControlState state;
  state.SetEnabled(true);
  state.SetWindowSize(2400.0f, 1080.0f);
  // Touch-only mode keeps Touch prompts consistently across gameplay, QTEs, upgrades, menus, and
  // loading tips (eliminates Xbox glyph leaks and menu<->gameplay prompt eviction thrashing).
  Check(state.WantsTouchPrompts(false), "Touch mode uses Touch prompts in gameplay/QTE/loading");
  Check(state.WantsTouchPrompts(true), "Touch mode keeps Touch prompts on Start/Menus/Upgrades");

  // Physical controller mode (SDL3 or Android loose bridge): ALWAYS forces Xbox 360 prompts,
  // even across gameplay, QTEs, loading tips, and pointer taps.
  state.SetPhysicalControllerConnected(true, "Android controller bridge", "Android gamepad",
                                       wos::touch::ControllerPromptSet::kXbox360, 0, 0, 0);
  state.PointerDown(1, 300.0f, 300.0f, 100);
  state.PointerUp(1, 110);
  Check(!state.WantsTouchPrompts(false), "Physical controller forces Xbox 360 prompts in gameplay/QTE");
  Check(!state.WantsTouchPrompts(true), "Physical controller forces Xbox 360 prompts in menus");

  // Disconnecting restores Touch prompts immediately.
  state.SetPhysicalControllerConnected(false);
  Check(state.WantsTouchPrompts(false), "Disconnecting controller restores Touch prompts");

  // Device-name filtering: never reject real controllers that expose a touchpad, while still
  // rejecting our own virtual drivers and phone sensors.
  Check(!wos::touch::IsRejectedControllerDeviceName("Sony Interactive Entertainment DualSense Wireless Controller Touchpad"),
        "DualSense touchpad descriptor is not rejected");
  Check(!wos::touch::IsRejectedControllerDeviceName("Wireless Controller Touchpad"),
        "DualShock 4 touchpad descriptor is not rejected");
  Check(!wos::touch::IsRejectedControllerDeviceName("GameSir G8 Virtual Gamepad"),
        "OEM gamepad descriptor with 'virtual' is not rejected");
  Check(wos::touch::IsRejectedControllerDeviceName("touch"),
        "virtual touch HID driver rejected");
  Check(wos::touch::IsRejectedControllerDeviceName("Touch controls"),
        "Touch controls driver rejected");
  Check(wos::touch::IsRejectedControllerDeviceName("Android controller bridge"),
        "Android loose bridge name rejected");
  Check(wos::touch::IsRejectedControllerDeviceName("ft5x06_ts touchscreen"),
        "touchscreen device rejected");
  Check(wos::touch::IsRejectedControllerDeviceName("BMI160 Accelerometer"),
        "accelerometer rejected");
  Check(wos::touch::IsRejectedControllerDeviceName("Gyroscope"),
        "gyroscope rejected");
  Check(wos::touch::IsRejectedControllerDeviceName("uinput-fpc"),
        "fingerprint input device rejected");
  Check(wos::touch::IsRejectedControllerDeviceName("uinput-xiaomi"),
        "Xiaomi internal uinput daemon rejected");
  Check(wos::touch::IsRejectedControllerDeviceName("UINPUT-XIAOMI"),
        "Xiaomi internal uinput daemon rejected case-insensitively");
  Check(wos::touch::IsRejectedControllerDeviceName("uinput_xiaomi"),
        "Xiaomi underscore uinput daemon rejected");
  Check(wos::touch::IsRejectedControllerDeviceName("uinput-goodix"),
        "Goodix fingerprint uinput daemon rejected");
  Check(wos::touch::IsRejectedControllerDeviceName("uinput-silead"),
        "Silead fingerprint uinput daemon rejected");
  Check(wos::touch::IsRejectedControllerDeviceName("fpc1020"),
        "fpc1020 fingerprint device rejected");
  Check(wos::touch::IsRejectedControllerDeviceName("xiaomi_touch"),
        "xiaomi_touch internal node rejected");
  Check(wos::touch::IsRejectedControllerDevice("Android gamepad", 0x0666u, 0x0888u),
        "dummy Xiaomi uinput VID/PID 0666:0888 rejected even if renamed");
  Check(!wos::touch::IsRejectedControllerDevice("Xbox Wireless Controller", 0x045eu, 0x0b13u),
        "real Xbox controller is not rejected");
  Check(!wos::touch::IsRejectedControllerDevice("Backbone One", 0x358au, 0x0101u),
        "real Backbone One controller is not rejected");
  Check(!wos::touch::IsRejectedControllerDevice("Odin Controller", 0x0000u, 0x0000u),
        "built-in handheld controller is not rejected");
}

void TestSmartTouchAndQteSystem() {
  using namespace wos::touch;
  using namespace wos::hooks;

  // 1. Audited btn_id 8..11 mapping (Doc 03 §1).
  Check(guest_addrs::kGameBtnDPad == 8 && guest_addrs::kGameBtnLS == 9 &&
            guest_addrs::kGameBtnRS == 10 && guest_addrs::kGameBtnDPadAlias == 11,
        "btn_id 8..11 match verified default.xex table");
  Check(GameBtnIdToPadMask(guest_addrs::kGameBtnDPad) == kDPadDown &&
            GameBtnIdToPadMask(guest_addrs::kGameBtnLS) == kLeftThumb &&
            GameBtnIdToPadMask(guest_addrs::kGameBtnRS) == kRightThumb,
        "GameBtnIdToPadMask maps DPad/LS/RS accurately");
  Check(IsStickRotateAnim(guest_addrs::kQteAnimCircleFullCW) &&
            IsStickRotateCw(guest_addrs::kQteAnimCircleFullCW) &&
            IsStickRotateAnim(guest_addrs::kQteAnimCircleFullCCW) &&
            !IsStickRotateCw(guest_addrs::kQteAnimCircleFullCCW),
        "CW/CCW stick rotate anim classification exact");

  // 2. Exact +-7000 Xbox 360 deadzone pre-comp (Doc 04 §2).
  Check(ApplyGameDeadzonePrecomp(0.0f, true) == 0, "deadzone precomp keeps zero exact");
  Check(ApplyGameDeadzonePrecomp(0.05f, true) == 8288, "deadzone precomp 0.05 -> 8288");
  Check(ApplyGameDeadzonePrecomp(0.50f, true) == 19884, "deadzone precomp 0.50 -> 19884");
  Check(ApplyGameDeadzonePrecomp(1.00f, true) == 32767, "deadzone precomp 1.00 -> 32767");
  Check(ApplyGameDeadzonePrecomp(-0.50f, true) == -19884, "deadzone precomp preserves sign");
  CheckNear(ApplyStickCurve(0.5f, StickCurve::kLinear), 0.5f, 1e-4f, "linear stick curve");
  CheckNear(ApplyStickCurve(0.5f, StickCurve::kBalanced), 0.425f, 1e-4f, "balanced stick curve");
  Check(ApplyStickCurve(0.5f, StickCurve::kPrecise) < 0.4f, "precise stick curve softer near 0");

  // 3. UpgradeMgr string decoder + SmartContextResolver 15-level priority & debounce.
  UnlockedAbilities ab{};
  ab.valid = true;
  ApplyUpgradeIdToAbilities("WEB_BLAST_2", 3, ab);
  ApplyUpgradeIdToAbilities("MULTI_FURY_1", 3, ab);
  ApplyUpgradeIdToAbilities("UPPERCUT_UPGRADE_1", 3, ab);
  ApplyUpgradeIdToAbilities("CAR_THROW", 0, ab);  // Locked!
  Check(ab.Has(UnlockedAbilities::kWebBlast) && ab.web_blast_tier == 2, "WEB_BLAST_2 tier decoded");
  Check(ab.Has(UnlockedAbilities::kRedSpecialMultiFury) && !ab.Has(UnlockedAbilities::kRedSpecialRisingWeb),
        "only purchased Red Special decoded");
  Check(ab.Has(UnlockedAbilities::kUppercut) && !ab.Has(UnlockedAbilities::kCarThrow),
        "locked CAR_THROW stays false");

  SmartContextResolver resolver;
  SmartContextInputs in;
  in.ui_mode = GameUiMode::kCutscene;
  in.snapshot.memory_ready = true;
  in.snapshot.abilities = ab;
  in.now_ms = 1000;
  Check(resolver.Resolve(in) == SmartContext::kHidden, "passive cutscene resolves to kHidden");

  // ToA cutscene QTE overrides passive cutscene immediately (0 ms).
  in.snapshot.toa_active = true;
  Check(resolver.Resolve(in) == SmartContext::kQteCutscene, "ToA cutscene QTE overrides cutscene");
  in.snapshot.toa_active = false;
  in.ui_mode = GameUiMode::kGameplay;
  in.snapshot.combo_count = 4;
  in.now_ms = 1050;
  Check(resolver.Resolve(in) == SmartContext::kGroundCombat, "combat enters immediately");
  in.snapshot.combo_count = 0;
  in.now_ms = 1100;
  Check(resolver.Resolve(in) == SmartContext::kGroundCombat, "combat exit debounced (<200ms)");
  in.now_ms = 1300;
  Check(resolver.Resolve(in) == SmartContext::kCalmRoam, "combat exits after >=200ms debounce");

  // Web-Strike flight branch badges respect UpgradeMgr.
  in.snapshot.spidey_mode = 26;
  in.snapshot.abilities.bits |= UnlockedAbilities::kWebcastBounce | UnlockedAbilities::kWebcastThrow;
  in.now_ms = 1350;
  const SmartContext ws_ctx = resolver.Resolve(in);
  Check(ws_ctx == SmartContext::kWebStrikeFlight, "spidey_mode 26 -> kWebStrikeFlight");
  Check(resolver.DescribeButton("strike", ws_ctx, in).badge == "BOUNCE", "Web-Strike Y shows BOUNCE");
  Check(resolver.DescribeButton("shot", ws_ctx, in).badge == "THROW", "Web-Strike B shows THROW");
  Check(resolver.ShouldSuppressAutoSprint(in, SmartContext::kQteGameplay), "auto-sprint suppressed during QTE");

  // 4. Atomic ST[3] dual-button chord bridge (CheckResult == 3), Mash edges, ST[2] RS halo,
  //    Uppercut X->A slide, Allies gestures, and double-tap recenter.
  ControlState st;
  const float w = 1280.0f, h = 720.0f;
  st.SetWindowSize(w, h);
  st.SetLayout(DefaultLayout());
  st.SetEnabled(true);
  st.SetQteChordButton(true);
  st.SetDoubleTapRecenter(true);

  GuestSnapshot dual{};
  dual.memory_ready = true;
  dual.frontend_ptr = 0x40100000u;
  dual.frontend_state = 4;
  dual.game_ptr = 0x40002000u;
  dual.game_mission_state = 4;
  dual.world_ready_byte = 1;
  dual.qte_active = true;
  dual.qte_in_cutscene = true;
  dual.qte_is_dual_chord = true;
  dual.qte_prompt_count = 2;
  dual.qte_prompts[0].btn_id = guest_addrs::kGameBtnX;
  dual.qte_prompts[1].btn_id = guest_addrs::kGameBtnB;
  st.SetUiContext(GameUiMode::kGameplay, dual, 2000);
  // Tap center of cutscene chord bridge (0.50, 0.76) -> emits kX | kB in SAME PadState packet!
  st.PointerDown(1, 0.50f * w, 0.76f * h, 2010);
  st.PointerUp(1, 2030);
  const PadState chord_pad = st.ReadAt(2035);
  Check((chord_pad.buttons & (kX | kB)) == (kX | kB),
        "ST[3] chord bridge emits BOTH buttons atomically in same PadState packet");
  // Drain chord pulse.
  (void)st.ReadAt(2060);
  (void)st.ReadAt(2090);
  (void)st.ReadAt(2200);

  // Even with the optional chord bridge button disabled, each cutscene dual-QTE half stays
  // directly tappable (Visual == Hitbox invariant: both prompts are still drawn).
  st.SetQteChordButton(false);
  st.SetUiContext(GameUiMode::kGameplay, dual, 2201);
  st.PointerDown(11, 0.30f * w, 0.72f * h, 2210);
  st.PointerUp(11, 2230);
  Check((st.ReadAt(2235).buttons & kX) != 0,
        "Cutscene dual QTE first button is tappable with chord button disabled");
  for (int i = 0; i < 12; ++i) (void)st.ReadAt(2240 + i * 40);
  st.PointerDown(12, 0.70f * w, 0.72f * h, 2300);
  st.PointerUp(12, 2320);
  Check((st.ReadAt(2325).buttons & kB) != 0,
        "Cutscene dual QTE second button is tappable with chord button disabled");
  for (int i = 0; i < 12; ++i) (void)st.ReadAt(2330 + i * 40);
  st.SetQteChordButton(true);

  // ST[2] Dual Stick QTE: LS + RS independent multi-touch.
  GuestSnapshot dstick = dual;
  dstick.qte_is_dual_chord = false;
  dstick.qte_is_dual_stick = true;
  dstick.qte_prompts[0].btn_id = guest_addrs::kGameBtnLS;
  dstick.qte_prompts[0].anim_id = guest_addrs::kQteAnimCircleFullCW;
  dstick.qte_prompts[1].btn_id = guest_addrs::kGameBtnRS;
  dstick.qte_prompts[1].anim_id = guest_addrs::kQteAnimCircleFullCCW;
  st.SetUiContext(GameUiMode::kGameplay, dstick, 3000);
  const DrawList dstick_dl = st.SnapshotAt(3000);
  Check(dstick_dl.rs_halo_active && dstick_dl.ls_qte_rotate_active,
        "ST[2] dual-stick activates both LS rotate hint and RS halo");
  st.PointerDown(2, 0.80f * w, 0.66f * h, 3010);
  st.PointerMove(2, 0.86f * w, 0.66f * h, 3020);
  const PadState rs_pad = st.ReadAt(3025);
  Check(rs_pad.thumb_rx != 0 || rs_pad.thumb_ry != 0, "RS halo drives right stick directly");
  st.PointerUp(2, 3030);

  // Uppercut X -> A slide when UPPERCUT unlocked.
  GuestSnapshot gp{};
  gp.memory_ready = true;
  gp.frontend_ptr = 0x40100000u;
  gp.frontend_state = 4;
  gp.game_ptr = 0x40002000u;
  gp.game_mission_state = 5;
  gp.world_ready_byte = 1;
  gp.gameplay_state_valid = true;
  gp.can_summon = true;
  gp.ally_active = true;
  gp.abilities = ab;  // Has UPPERCUT!
  st.SetUiContext(GameUiMode::kGameplay, gp, 4000);
  const Layout l = st.GetLayout();
  const Control* atk = l.Find("attack");
  const Control* bst = l.Find("boost");
  st.PointerDown(3, atk->x * w, atk->y * h, 4010);
  st.PointerMove(3, bst->x * w, bst->y * h, 4020);
  const PadState upc = st.ReadAt(4025);
  Check((upc.buttons & (kX | kA)) == (kX | kA),
        "X->A slide emits Uppercut chord (kX|kA) atomically when unlocked");
  st.PointerUp(3, 4030);
  (void)st.ReadAt(4060);
  (void)st.ReadAt(4090);
  (void)st.ReadAt(4200);

  // Allies pill tap (D-Pad Down) and swipe Up dismiss (D-Pad Up).
  const Control* ally = l.Find("allies");
  st.PointerDown(4, ally->x * w, ally->y * h, 5000);
  st.PointerUp(4, 5040);
  Check((st.ReadAt(5045).buttons & kDPadDown) != 0, "Allies tap emits D-Pad Down (Summon/Focus)");
  (void)st.ReadAt(5200);
  st.PointerDown(5, ally->x * w, ally->y * h, 5300);
  st.PointerMove(5, ally->x * w, ally->y * h - 60.0f, 5320);
  Check((st.ReadAt(5325).buttons & kDPadUp) != 0, "Allies swipe Up emits D-Pad Up (Dismiss)");
  st.PointerUp(5, 5330);
  (void)st.ReadAt(5500);

  // Double-tap empty sky emits R3 recenter.
  st.PointerDown(6, 0.50f * w, 0.40f * h, 6000);
  st.PointerUp(6, 6040);
  Check((st.ReadAt(6045).buttons & kRightThumb) == 0, "single tap does not recenter");
  st.PointerDown(6, 0.50f * w, 0.40f * h, 6160);
  st.PointerUp(6, 6190);
  Check((st.ReadAt(6195).buttons & kRightThumb) != 0, "double-tap empty sky emits R3 recenter");

  // Icon theme override (auto_suit / classic / symbiote).
  st.SetIconTheme(IconTheme::kSymbiote);
  Check(st.SnapshotAt(6200).use_symbiote_icons, "symbiote theme forces RED'S/ icons");
  st.SetIconTheme(IconTheme::kClassic);
  Check(!st.SnapshotAt(6200).use_symbiote_icons, "classic theme forces BLUE/ icons");

  // Floating stick origin MUST stay anchored (never slide/flip direction when easing back).
  {
    const float sx0 = 0.18f * w;
    const float sy0 = 0.62f * h;
    const float sr = l.Find("lstick")->radius * std::min(w, h);
    st.PointerDown(7, sx0, sy0, 6300);
    st.PointerMove(7, sx0 + sr * 2.2f, sy0, 6310);  // Far right (> 1.25x radius)
    Check(st.ReadAt(6315).thumb_lx > 30000, "far right pull drives +LX");
    st.PointerMove(7, sx0 + sr * 0.6f, sy0, 6320);  // Ease back toward anchored origin
    Check(st.ReadAt(6325).thumb_lx > 10000, "easing back stays positive (no origin drift flip)");
    st.PointerUp(7, 6330);
    Check(st.ReadAt(6335).thumb_lx == 0 && st.ReadAt(6335).thumb_ly == 0,
          "anchored stick returns cleanly to neutral");
  }

  // QTE stick assist MUST track actual thumb angle directly (never blindly spin away from thumb).
  {
    GuestSnapshot qrot = dstick;
    qrot.qte_prompts[0].btn_id = guest_addrs::kGameBtnLS;
    qrot.qte_prompts[0].anim_id = guest_addrs::kQteAnimCircleFullCW;
    qrot.qte_prompts[1].btn_id = guest_addrs::kGameBtnRS;
    qrot.qte_prompts[1].anim_id = guest_addrs::kQteAnimCircleFullCCW;
    st.SetUiContext(GameUiMode::kGameplay, qrot, 6400);
    const float lx0 = 0.18f * w, ly0 = 0.62f * h;
    const float lr = l.Find("lstick")->radius * std::min(w, h);
    st.PointerDown(8, lx0, ly0, 6410);
    st.PointerMove(8, lx0, ly0 - lr * 0.9f, 6420);  // Straight UP -> +LY
    const PadState ls_q = st.ReadAt(6425);
    Check(ls_q.thumb_ly > 28000 && std::abs(ls_q.thumb_lx) < 2000,
          "LS QTE assist tracks real thumb angle (UP -> +LY)");
    st.PointerUp(8, 6430);

    const float rx0 = 0.80f * w, ry0 = 0.66f * h;
    const float rr = 0.135f * std::min(w, h);
    st.PointerDown(9, rx0, ry0, 6440);
    st.PointerMove(9, rx0 - rr * 0.9f, ry0, 6450);  // Straight LEFT -> -RX
    const PadState rs_q = st.ReadAt(6455);
    Check(rs_q.thumb_rx < -28000 && std::abs(rs_q.thumb_ry) < 2000,
          "RS QTE assist tracks real thumb angle (LEFT -> -RX)");
    st.PointerUp(9, 6460);
  }
}

}  // namespace

int main() {
  TestJson();
  TestLayout();
  TestState();
  TestContextUiModes();
  TestResponsiveTapsAndMenuHub();
  TestStateMatrixInvariants();
  TestV4TouchSystem();
  TestPolishAndQol();
  TestPhysicalControllerMode();
  TestUpgradesPreviewMovieAndControllerLock();
  TestHudHealthMigration();
  TestSpecialWheelAllSuits();
  TestPromptSwitchingAndControllerLock();
  TestSmartTouchAndQteSystem();
  if (g_failures != 0) {
    std::fprintf(stderr, "%d failure(s)\n", g_failures);
    return EXIT_FAILURE;
  }
  std::printf("touch tests passed\n");
  return EXIT_SUCCESS;
}
