# Reverse engineering: how Web of Shadows drives its menus, and how the port's touch controls reach it

This is the record of what was taken apart and what was learned. It exists so the next person does
not have to rediscover it. Everything here is either **observed** (static disassembly of
`game/default.xex`, or a log line from a device run) or explicitly marked **inferred**.

Target: `default.xex`, the Xbox 360 title executable (14.5 MB, PowerPC big-endian, flat virtual
image base `0x82000000`). Tools: Craft Anything's built-in PPC disassembler, Ghidra 12.1.4 ARM64
(`$PREFIX/opt/ghidra/ghidra_12.1.4_PUBLIC`), and the port's own runtime logs in `LOGS/`.

---

## 1. The title's input path (observed)

The game does not read the touchscreen. It reads Xbox 360 pads through XAM, exactly as on the
console:

1. The title calls `XamInputGetState` (and `XamInputGetKeystroke`) once per frame per user index.
2. The emulator's HID input system answers from the drivers listed in `hid.drivers`.
3. On this port the list is `touch,sdl3`:
   - `sdl3` forwards real Bluetooth/USB pads and the loose gamepad bridge.
   - `touch` is a **virtual pad** (`TouchInputDriver`, device id `"TOUCH01"`) whose state is the
     touch model's `PadState`.
4. The title cannot tell the virtual pad from a real one, so menus, QTEs, camera and movement all
   work through the same code path. That is why "a third control system" did not require patching
   the executable: it required a correct pad.

Consequence: **anything that breaks the pad state breaks every menu and every prompt.** The port
must produce a clean, correctly timed `PadState` — not synthesise clicks.

Button bits used by the model (`src/touch/layout.h`, mirrors `rex::hid::PadButton`):

| Bit | Button | Bit | Button |
| --- | ------ | --- | ------ |
| `0x0001` | D-pad up | `0x0100` | Left shoulder (LB) |
| `0x0002` | D-pad down | `0x0200` | Right shoulder (RB) |
| `0x0004` | D-pad left | `0x1000` | A |
| `0x0008` | D-pad right | `0x2000` | B |
| `0x0010` | Start | `0x4000` | X |
| `0x0020` | Back | `0x8000` | Y |
| `0x0040` | Left stick click (L3) | `0x0080` | Right stick click (R3) |

Triggers are reported as analog buttons (left/right trigger axes go to 255 while the touch trigger
is held).

---

## 2. Guest state model (observed)

The overlay has to know which screen the title is on to draw the right prompts. Rather than hook
functions, the port **samples guest memory** on the CPU thread every frame
(`src/hooks/game_state.cpp`, `SampleGuestSnapshot`) and classifies it. All addresses live in
`src/hooks/game_state_model.h` and were confirmed against the disassembly.

### 2.1 Front end

`g_IGOSystemFrontEnd` (`0x82DBBF34`) is `*(g_IGOSystem + 0x2C)` and points at the live
`UIFrontEnd`. Offsets inside it:

| Offset | Meaning | Evidence |
| --- | --- | --- |
| `+0x0E8` | Modal dialog widget | `IGO3DDialogWidget`; `+0x14` is its visible bit |
| `+0x128` | `PauseRoot` | `Show` @ `0x82600810`, `Hide` @ `0x82600AE0` |
| `+0x12C` | Map / upgrades manager | `MapMgr + 0x0D`, `+0x8F90` are its flags |
| `+0x17C` | Start screen widget | visible flag |
| `+0x180` | Legal splash widget | visible flag |
| `+0x184` | `UIMainMenu` (vtable `0x82637B38`) | `+0x194` selected row (`0x8263AE84`), `+0x19C` active row (`0x8263C1E8`), `+0x1A8` subpage (`0x82637EF4`, `-1`/`0..5`) |
| `+0x1E4` | "front end is active" byte | — |
| `+0x27C` | Front-end state machine | `1` = initial startup, `>= 4` = curtain/level load |

`PauseRoot` internals (observed from `0x82600810` / `0x82600AE0`):

| Offset | Meaning |
| --- | --- |
| `+0x10`..`+0x14` | `std::vector<Tab*>`: `[Missions, Skills, Options]` |
| `+0x30` | visible byte (set by `Show`, cleared by `Hide`) |
| `+0x34` | active tab index (`-1` closed, `2` = Options) |

### 2.2 Loading barrier

The title's load machine lives on the game singleton `*(0x82F67430)`:

| Offset | Meaning | Evidence |
| --- | --- | --- |
| `+0x118` | mission state, `4` means "hide the loading screen" | read by four blocks around `LoadingScreen_Hide` |
| `+0x268` | load state, `0..6` | load machine |
| `+0x290` | act-pack substate | — |
| `+0x2D4` | front-end load mask | written by `0x825B8EB8` |

Plus two global gates and a world barrier:

| Address | Meaning |
| --- | --- |
| `0x82CD8BC1` | `world_ready` byte, checked by `0x8282A778` |
| `0x82DBBD55` | curtain / front-end load flag A |
| `0x82DBBD56` | `Curtain_Show` / `Curtain_Hide` flag B |
| `0x82F4EFE8` | district job list head (`+0x04` head, node `+0x10 == 1` means busy) |

### 2.3 Movies and cutscenes

| Address | Meaning |
| --- | --- |
| `0x82DBBDB4` | active Bink stream handle |
| `0x82DBE214` | `MoviePlayer*`; `+0x04` is the movie state (`1` = playing) |
| `0x82F4E3E8` | `CutsceneMgr*`; `+0x0C` is the playing flag |
| `0x82F4E3F0` | cutscene-active byte (set on start, cleared on stop) |
| `0x82E06B5F` | debug byte; non-zero disables the cutscene check |

### 2.4 Options / presentation

| Address | Meaning |
| --- | --- |
| `0x82D587B4` | app/game singleton (ctor `0x828B2188`, `kProfileGlobalsAddr` in the port); `+0x1B8` → OptionsWrapper; `+0x04` → `OptionsStruct*` |
| `OptionsStruct + 0x6B` | "easy swinging" byte |
| `OptionsStruct + 0x6C` | gamma (`OPT_GAMMA_CORRECTION`, big-endian float) |
| `0x8206E73C` | 16:9 aspect float used by camera projection and viewport |
| `0x82F6CB10 + 0x0A` | `IsWidescreen` byte |

The port writes the aspect float and gamma from its own settings; that is why the presentation
code hooks these addresses instead of touching the GPU pipeline.

---

## 3. UI mode classification (observed rules, port-side)

`ClassifyGuestState` in `src/hooks/game_state_model.cpp` turns the sampled snapshot into one of
six modes. Priority matters, and each rule came from a device log:

1. `memory_ready == false` → `kUnknown`.
2. Movie playing → `kCutscene` (or `kMenu` if a system dialog is over it, e.g. the
   "reconnect controller" prompt).
3. Any of dialog / main menu / pause widget / map-visible → `kMenu`. Menus must win over a
   background cinematic, otherwise pausing a cutscene would look like a cutscene.
4. Start or legal widget visible → `kStartScreen`.
5. Cutscene manager or cutscene byte → `kCutscene`.
6. No front end → `kUnknown`.
7. Front-end state `1` → `kStartScreen`; `>= 4` → `kLoading`; otherwise `kMenu`.
8. Otherwise → `kGameplay`.

The port uses this only for **presentation** (which pills to draw, whether touch is swallowed).
The title's own input handling never consults it.

---

## 4. What was actually wrong with touch (observed + inferred)

The pipeline itself was already correct:

```
SDL finger event ──(SDK patch 0003)──▶ rex::ui::TouchEvent(pointer, kDown/kMove/kUp, px, py)
        │
        ├──▶ TouchListener ──▶ ControlState::PointerDown/Move/Up   (hit test, latches)
        │
        └──▶ touch driver GetDeviceState ──▶ PadState ──▶ title's XamInputGetState
```

Coordinates are physical pixels (`touch.x * SDL_GetWindowSizeInPixels`), and `ControlState` is kept
at that size every frame by the overlay, so the hit test space matches. That was verified by unit
tests and by logs.

Two real defects explained the "tap it five times" behaviour:

1. **`SetUiContext` cleared every active press whenever the UI mode changed.** Every accepted menu
   tap changes the mode (menu → loading, menu → gameplay, dialog → menu). The press was usually
   still down when the next frame's classification changed, so the press was deleted *before the
   title had sampled the pad* — the button never appeared in `XamInputGetState`. Fix: mode changes
   no longer clear presses; only a window resize or a layout change does, because those move the
   controls under the fingers.
2. **A tap that began and ended between two title polls produced nothing.** The touch model counted
   reads of the press, and if the title had not read it yet the release dropped it. Fix: on
   release, a press that was never read is latched for exactly one more read. (A longer latch made
   a second test fail: a fast double-tap could fire twice.)

Additional touch work in the same change:

- The D-pad is a hub: a tap anywhere in a quadrant of the D-pad circle picks that direction, so the
  player does not have to hit a small arrow.
- Cutscene Skip/Pause are hit-testable even while the HUD is auto-hidden; a centre tap only reveals
  the HUD, it does not skip.
- The loading screen used to swallow every touch. It now offers **Continue (A)** and **Back (B)**
  pills. The empty circles the title draws on that screen are its own button-glyph textures, which
  do not load in this port; the pills are the working substitute.
- Every pointer decision is logged (throttled to one line per 150 ms):
  `touch: pointer down in menu -> ui_menu_confirm`, `-> (miss)`, `-> (ignored: no UI in this mode)`.
  That line answers "where did the tap go?" on the next device run.

**Inferred, still open:** whether the loading stall is the title waiting on a guest callback or
simply streaming slowly. The 1 Hz `wos: loading … io_read+=…` line was added to settle it: climbing
`rchar` means real work, flat means a wait. See `AI_HANDOFF.md`.

---

## 5. Things that were checked and ruled out

- **Overlay exclusive input is not the blocker.** `TouchOverlay::WantsExclusiveInput()` returns
  `false`, and `SyncOverlayBlock` only blocks the pad while an exclusive overlay or a prompt is
  open. The UI blocker rectangle is used for the Options panel only.
- **The pad is not zeroed by the UI.** `ui_blocks > 0` zeroes pad state in the input system, but
  that path is not taken for the touch overlay.
- **The `Curl*` stubs are not fatal, but they were wrong.** `__imp__CurlOpenTitleBackingFile` was a
  bare `REX_EXPORT_STUB`, which leaves `r3` untouched — the caller reads garbage as a handle.
  Patch `0012` makes all ten `Curl*` stubs return `0`, matching Xenia. The log line
  `__imp__CurlOpenTitleBackingFile stub` is expected and harmless; the game treats the backing file
  as absent and loads from the disc image.
- **The black screen after `NEW GAME` was the Mali GPU override block**, not input. It was removed
  in `aec32e8`, keeping only `gpu.vulkan.async_skip_incomplete_frames="false"` on Android.

---

## 6. Where the port's control code lives

| File | Role |
| --- | --- |
| `src/touch/state.h` / `state.cpp` | The touch model: hit testing, latches, pulses, contextual pills, input modality. Standard library only, so it compiles in the unit test. |
| `src/touch/layout.h` / `layout.cpp` | `Control`, `Zone`, default layout, JSON round-trip. |
| `src/touch/listener.cpp` | `IUIEventListener`: SDL `TouchEvent` → `ControlState`; focus loss releases everything. |
| `src/touch/driver.cpp` | The virtual pad; also forwards loose-gamepad activity as controller modality. |
| `src/touch/module.cpp` | Registers the driver as `hid.drivers=touch` and installs the diagnostic sink. |
| `src/touch/overlay.cpp` | ImGui overlay: draws controls and pills, layout editor, the twelve-section Options menu (`docs/RE_UI_SYSTEM.md` §11). |
| `src/touch/sprites.cpp`, `kenney_sprites.cpp`, `kenney_atlas.png` | Kenney sprite atlas and lookup. |
| `src/touch/log.h` | Header-only `Diag()` sink so the model stays SDK-free. |
| `src/hooks/game_state_model.h` / `.cpp` | Guest addresses, snapshot struct, UI classification. |
| `src/hooks/game_state.cpp` | Per-frame sampling, mode/load-gate logs, 1 Hz loading diagnostics. |
| `src/wos/loose_gamepad.*` | Bridge for pads that SDL does not expose as a game controller. |

### Contextual pills and input modality

`BuildUiPillsLocked` (in `state.cpp`) produces the clickable prompts for the current mode. Since
this session the glyphs follow **which input the player used last**:

- Touch: `touch_tap`, `touch_tap_double`, `icon_back`, `icon_save`, `icon_prev`/`icon_next`,
  `icon_pause`.
- Controller: `icon_button_a/b/y/l/r`, `icon_menu`.

`ControlState::NotifyTouchInput` is called from every pointer-down; `NotifyControllerInput` is
called by the driver when a real pad reports non-zero state. Controller wins only after 800 ms
without a touch, so stick drift cannot flip the prompts while a finger is on the glass. Touch
always wins immediately.

---

## 7. Reproducing the analysis

- `game/default.xex` is the guest image; base `0x82000000`, so file offset `off` maps to
  `0x82000000 + (off - section_raw_ptr)` for the section containing it.
- Ghidra: `analyzeHeadless` is installed; import the XEX as raw PowerPC big-endian at `0x82000000`,
  then use the addresses above as anchors. Craft Anything's Rust disassembler is enough for
  single functions and is much faster on a phone.
- The port's own logs are the other half of the evidence. `wos: ui mode … -> …` lines include the
  front-end pointer, state and every widget flag, which is what the classification rules were
  derived from.

## 8. Open questions

1. Why does the loading screen stop after `state=4 sub=3 mask=0x8`? Is the load machine waiting on
   a guest callback that the port never runs, or is it streaming? The `io_read+` counter answers
   this.
2. Are the title's empty button-glyph circles on the loading screen a missing texture load or an
   intentionally empty slot? Not required for play (the pills work), but worth knowing.
3. Does the title's Options → Video tab write gamma/aspect back to guest memory in a way that
   fights the port's own sync? Not observed, but untested.

---

## 9. Built-in Main Menu `OPTIONS`, `frontend_state`, & CPU/GPU Bottlenecks (Dec 2026)

1. **`UIMainMenu` row layout & item injection (`0x82637B38` / `0x8263C208`)**:
   - `UIMainMenu::ctor` allocates its primary `UIMenuList` (`*(this + 0x178)`) with capacity `7`
     and appends 5 rows (`2490`=NEW GAME, `2491`=CONTINUE, `2493`=LOAD GAME, `384`=VIBRATION,
     `351`=CREDITS at `0x82637DBC`), paired with 5 entries in `*(this + 0x17C)`.
   - Static capture inspection (`LOGS/Spiderman Web Of Shadows_002.log`) shows all rows are
     uniformly spaced starting at `y = 0.598` with pitch `0.025` (no expanded description gap
     after row 1).
   - `src/hooks/menu_options_hooks.cpp` hooks `0x82637DC0` (`WoSMainMenuAppendOptions`) and
     `0x82637EC0` (`WoSMainMenuAppendSubRow`) to append `"OPTIONS"` (`0x82041D34`) via
     `UIMenuList` vtable `+432` as row 5 directly below `CREDITS`, then hooks `0x8263C40C`
     (`WoSMainMenuConfirmOptions`), `0x8263C600` (`WoSMainMenuOnBack`), and `0x8263C1D8`
     (`WoSMainMenuOnShow`) to open/close subpage `7` and activate the live in-game Options screen.
2. **Why Prelude 3D gameplay stayed stuck in `kLoading` (`0x825E6A90`)**:
   - In `UIFrontEnd::Update` (`0x825E6A90`), `frontend_state == 4` is the normal active idle
     monitor during gameplay (loops idle whenever `0x825B8E38 IsLoading()` returns `0`), not a
     loading screen. In `002.log`, once `world_ready=1`, `game_load_state=0`, `busy_nodes=0`,
     `fe_flags=0/0`, and `fe_load_mask=0x0`, gameplay was live while `frontend_state` remained `>= 4`.
   - `ClassifyGuestState` now checks the real loading barriers (`game_load_state`, `world_busy_nodes`,
     `fe_load_flag_a/b`, `fe_load_mask`, `!world_ready_byte`) when `frontend_state >= 4`.
3. **Why touches were dropped & frame rates stalled (`~7.5–9 FPS`)**:
   - `TouchOverlay::ApplyTouchSettings()` compared `rex::f64` (`0.78`) against `float` (`0.78f`),
     evaluating true every frame and calling `SetLayout()` -> `ClearActiveTouchesLocked()`.
   - `app.cache_root` was unset, forcing repeated Vulkan pipeline compilations (`550–1390 ms` each).
   - `SDL3InputDriver::State::Pump()` synchronously posted `SDL_PumpEvents()` onto `SDLThread` on
     every `XamInputGetState` poll (`SDLThread` ~95–108% CPU), and `JQ worker 1` (`0x82962EE8`)
     spun in `Sleep(0)` (`KernelThread::Delay(0)` -> `sched_yield()`, ~90–111% CPU). Both are fixed
     by `app.cache_root`, Mali-friendly GPU defaults, and `patches/rexglue-sdk/0015-android-perf-pump-and-delay.patch`.
4. **Vibration & Easy Swinging guest addresses (observed)**:
   - Vibration enable byte: `*(0x82F51388) + 0x7FE` (`0x8273FA38` clears, `0x8273FA50` sets).
   - Easy Swinging byte: `*( *(0x82D587B4 + 0x1B8) + 0x04 ) + 0x6B`.
5. **`UIMainMenu::MoveDown` max-index clamp (`0x825E4B0C`)**:
   - `0x825E4AC0` (`UIMainMenu_sub_vtbl + 16`) executes `cmpwi r11, 4` / `li r11, 4` (`CREDITS`) at `0x825E4B0C`, overriding `*(sub + 52)` (`main_menu_selected`) back to `4` before `0x8263B99C` syncs `UIMenuList`. `WoSMainMenuMoveDownClamp` branches at `0x825E4B0C -> 0x825E4B78` with clamp `[0, 5]`.
6. **Remaining `JQ worker 1` / `SDLThread` saturation & Vulkan async pipeline stalls**:
   - Even with `Delay(0)=250 us`, `0x82962EE8` (`JQ worker` when `*(0x82F718C0) != 0 && worker_id < 4`) loops in `Sleep(0)` at `0x82962FCC`, waking ~4,000 times/sec; `WoSJQWorkerIdleYield` sets `r3 = 2` (2 ms sleep) when idle (`*(0x82F71920) != 0 && *(0x82F71910) == 0`).
   - `TouchOverlay::NeedsContinuousPaint()` now returns `true` only during active pointers, button/ripple animations, edit mode, or open Options, letting `UISystem` wait in `SDL_WaitEventTimeout(..., 16)` when idle.
   - `patches/rexglue-sdk/0016-vulkan-async-pipeline-no-stall.patch` updates `VulkanCommandProcessor::CanEndSubmissionImmediately()` and `VulkanPipelineCache::EndSubmission()` to check `GetXenosSettings().async_shader_compilation.Get()`, eliminating 500–1343 ms synchronous Mali pipeline stalls mid-frame.
7. **Post-`007.log` findings (`SDLThread`, `JQ worker 1`, `GPU VSync`, & Mali Occlusion Query drains)**:
   - `0x82962F2C..0x82962FA4` in `JQ worker` (`0x82962EE8`) loops on `WaitForSingleObject(*(0x82F71918), 1 /* ms */)` (`0x82962F78`) against a manual-reset event (`bManualReset = 1` at `0x82962688`) whenever `*(0x82F71910) == 0`, bypassing `0x82962FCC` completely. `WoSJQWorkerWaitTimeout` (`0x82962F78`) raises the idle timeout to `16 ms` and `WoSJQWorkerStaleSignalYield` (`0x82962F7C`) sleeps `1 ms` when `WAIT_OBJECT_0` returns while `pending == 0`.
   - `SDL3InputDriver::State::Pump()` marshaling `SDL_PumpEvents()` onto `SDLThread` at 125 Hz kept `SDLThread` at ~108% CPU polling Android JNI input devices; `0015` skips off-thread `Pump()` on Android because `UISystem::RunFrame` already pumps SDL events every frame.
   - `XenosGraphicsDriverBase` (`0017`) defaulted `no_vsync_interval_ticks` to `guest_tick_frequency / 1000` (1,000 Hz `MarkVblank()` interrupts when `gpu.vsync=false`), and `occlusion_query_enable=true` triggered `EndRenderPass()` + `AwaitAllQueueOperationsCompletion()` (`vkWaitForFences`) on Mali. Android now defaults to `occlusion_query_enable=false`, `vblank_rate=60.0`, and 60 Hz `no_vsync_interval_ticks`.
8. **Pause Tab Switching (`LT`/`RT`), Direct Touch Camera, & Native Options Navigation**:
   - `PauseRoot` (`*(0x82DBBF34 + 0x128)`, tab switcher `0x825F2110`) switches tabs via **`LT` (`left_trigger = 255`) and `RT` (`right_trigger = 255`)**, not `LB`/`RB`. `BuildUiPillsLocked` and `ReadAt` (`src/touch/state.cpp`) now emit `left_trigger`/`right_trigger = 255` for `< Tab` and `Tab >`.
   - Removed the right virtual joystick (`rstick`) from `DefaultLayout()` (`v3`) and `LayoutFromJson` migration; replaced with delta-based direct screen camera drag (`cam_active_`, 65 ms decay, instant zero on `PointerUp`).
   - Removed all circular tap ripple rings (`start_ripple_active`, `dp_bg_r`, `halo_r`), raised minimum touch hit radii (`0.044 * min(w, h)` for buttons), and redesigned `TouchOverlay` Options Hub into a native Web of Shadows row-list UI (`#FFFFFF` selection bar, `#000000` text) navigable via Controller, D-Pad, and Touch.

## 10. Guest input internals (verified 2026-12-10 in `wos2.asm`)

This is the *title-side* half of the input path: how the Xbox 360 build turns a raw XInput pad into
script-visible button state. It matters for the port because the port's `left_trigger`/`right_trigger`/
`buttons` words are copied straight into these structures, so an incorrect bit mapping silently
breaks gameplay actions (Sense, web-strike, dodge) rather than failing loudly.

### 10.1 `input_device` class family

| RTTI vtable | COL | class |
| --- | --- | --- |
| `0x82075BF8` | `0x8227C170` | `xenon_input_device` |
| `0x82CDD110` | — | `input_device` COL |
| `0x82CDD12C` | — | `xenon_input_mgr` COL |
| `0x82CDD14C` | — | `xenon_input_device` COL |

Virtual slot `+0x44` is `0x8290AAE8` = `get_axis_value(index, pad?, buttons, axes)`. It is a
`switch` on `index` compiled to a **25-entry** jump table at **`0x8290AB28`** (byte offsets from the
table base). Note: an earlier revision of `RE_UI_SYSTEM.md` cited `0x82D0AB18`; that address is
`FF00FF00` padding and was a typo — the real table is `0x8290AB28`.

### 10.2 Index map (authoritative)

| idx | meaning | source |
| --- | --- | --- |
| 0 | D-pad X | `buttons & 0x004 -> -1`, `buttons & 0x008 -> +1` |
| 1 | D-pad Y | `buttons & 0x001 -> -1`, `buttons & 0x002 -> +1` |
| 2 | left stick X | `axes[+0x00]` high half, overridden by D-pad X |
| 3 | left stick Y | `axes[+0x02]` low half, **negated**, overridden by D-pad Y |
| 4 | `axes[+0x00]` | clamped |
| 5 | `axes[+0x02]` | negated, clamped |
| 6 | left thumbbutton (L3) | `buttons & 0x040` |
| 7 | `axes[+0x04]` | clamped |
| 8 | `axes[+0x06]` | negated, clamped |
| 9 | right thumbbutton (R3) | `buttons & 0x080` |
| 10, 11, 14, 17 | always `0.0` | — |
| 12 | A | `buttons & 0x1000` |
| 13 | B | `buttons & 0x2000` |
| 15 | X | `buttons & 0x4000` |
| 16 | Y | `buttons & 0x8000` |
| 18 | byte at `pad+2` × C | (trigger-ish, scaled) |
| 19 | byte at `pad+3` × C | — |
| 20 | RB | `buttons & 0x200` |
| 21 | LB | `buttons & 0x100` |
| 22 | START | `buttons & 0x010` |
| 23 | BACK | `buttons & 0x020` |
| 24 | `*(this + 0x40) != 0` | internal flag |

The bit assignments are exactly the XInput layout the port already uses:

```
0x0001 up   0x0002 down  0x0004 left  0x0008 right
0x0010 start 0x0020 back 0x0040 L3    0x0080 R3
0x0100 LB   0x0200 RB    0x1000 A    0x2000 B    0x4000 X   0x8000 Y
```

So any port-side remap (touch button -> guest `buttons` word) is provable: set the bit the guest reads.

### 10.3 Analog normalization `0x8290AA58`

```
if (|raw| < 7000)              return 0.0f;
return sign(raw) * (|raw| - 7000) / 25767;   // then clamp to +/-1 at 0x8290AD58
```

Constants live at `0x82075BD4` (`1/25767`), `0x82075BD8` / `0x82075BDC` (`-7000` / `+7000`).
Practical range: `7000..32767` maps to `0..1`, i.e. a ~21 % hardware deadzone. The port's
`touch.deadzone` therefore stacks on top of this; keep it small when emulating a stick.

### 10.4 Script-visible button records (76 bytes)

Scripts never see raw pad bits. Each entity has a button-id byte at `entity+0x0C`, indexing an array
of **76-byte records**:

* array base = `*(*(0x82F512A8) + 288) + 28` (global `0x822C65F0` getter), stored in
  `script_controller+1308`;
* sub-struct at `record+0x10`;
* status word `u16` at `record+0x10+0x4A`;
* `record+0x08` = enabled byte;
* `record+0x18` = f32 value, `+0x20`, `+0x24`, `+0x28`, `+0x3C` = threshold (deadzone).

Semantics of the status word (verified in the three accessor bodies):

* **bit 0** = pressed;
* **`word & 0x810`** = *suppressed* (bits 4 and 11). Scripts/abilities set these to block input
  (e.g. during a cutscene, a grab, or the Sense tutorial's forced sequence).

### 10.5 Accessors

SLF registration table at `0x82066174` is an array of 8-byte `{COL_ptr, thunk_ptr}` pairs:

| command COL | thunk | target | returns |
| --- | --- | --- | --- |
| `0x82268F4C` | `0x827C1FE0` | `0x826721D0` | analog value (`+0x18`), 0 when suppressed, deadzone-remapped through `+0x3C` |
| `0x82268F98` | `0x827C2080` | `0x82660D70` | pressed bool |
| `0x82268FE4` | `0x827C2130` | `0x82660DB8` | held time (`+0x24`) |
| `0x82269030` | `0x827C21D0` | inline bit test | was-triggered bool |
| `0x8226907C` | `0x827C22A0` | reads `0x82DBBD54` | (pair) |

`0x82660D70` is the **generic** button-pressed predicate used by *all* script button queries —
it is not Sense-specific:

```
if (arg != 0)             goto raw;
word = *(u16*)(this + 0x4A);
if (word & 0x810)         return 0;
return word & 1;
```

`sibling 0x82660DB8` (`+0x24`) and `0x82660E00` (`+0x28`) reuse exactly this predicate.

**Port consequence:** if a gameplay action works when tapped but not when held (or vice versa), check
whether the port is writing the *suppression* bits (`0x810`) of the record it emulates, not the pad
bits. The guest sets them itself during scripted sequences; the port must not "help" by clearing
them.
