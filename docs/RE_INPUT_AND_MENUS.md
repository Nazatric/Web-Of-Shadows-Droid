# RE: input routing, the native menu/UI layer, and why "SENSE" freezes the screen

Audience: whoever continues the reverse engineering. Everything below is either **observed**
(static disassembly of `default.xex`, or a device log line) or marked **inferred**. Guest addresses
are flat-image addresses (base `0x82000000`); the decoded guest image used here is
`$PREFIX/tmp/wos2.elf` (`$PREFIX/tmp/wos2.asm` is the full `llvm-objdump` listing, ~135 MB).

**TL;DR**

1. The title has **no input lock**. It polls XAM every frame and always sees the virtual pad. What
   users call "controls stopped responding" is the title *ignoring the pad* while a front-end
   transition is up.
2. The Sense freeze is a **front-end curtain**: the script command
   `slf__spiderman_lock_spider_senses_on` → `SenseController::Start` → `BeginSense` →
   `Curtain_Show` sets `0x82DBBD56 = 1` and blacks the screen. It comes back down through one of five
   teardown paths (script `senses_off`/`unlock_spider_senses`, an external `EndSense`, the update teardown, or
   the state-0 auto timeline whose hide request is gated on `gv_hidden_spidey_sense_unlocked`).
   `Curtain_Show` has **one** caller and `0x82DBBD56` **one** setter, so flag B is the Sense curtain,
   *not* a loading flag — the port's `kLoading` mapping for it is wrong, and it is what discards the
   touch input the script may be waiting for. The Continue/Back pills are therefore a **false
   affordance**. See `docs/RE_SCRIPT_VARS.md` for the five paths and the ranked causes.
3. There is a second, port-only way to mute every control: `ControlState::ReadAt` returns an empty
   pad whenever `options_nav_active_ && options_consume_guest_nav_`, and that early return happens
   **before** the loading/contextual pills are applied. So if `IsMainMenuOptionsOpen()` ever stays
   true, taps are logged as hits but emit no buttons.

---

## 1. The input path, end to end (observed)

```
XamInputGetState / XamInputGetKeystroke            (guest, every frame)
        │
        ▼
rex::hid::InputSystem::GetState(user)              sdk src/hid/input_system.cpp:392
        ├── ui_blocks > 0  ──▶ neutral pad        sdk src/hid/input_system.cpp:418
        ├── hid.drivers = "touch,sdl3"            (module.cpp registers "touch")
        │      ├── sdl3 : Bluetooth/USB pads, loose-gamepad bridge
        │      └── touch: TouchInputDriver, device id "TOUCH01"
        │             └── ControlState::ReadAt(now_ms)      src/touch/state.cpp:867
        └── packet counter increments on change   (title sees a "new" XInput packet)
```

Key properties that matter for hooking:

- `InputSystem::GetState` is the **single choke point**: every pad read by the title passes through
  it, for all four users. `TakePadPresses` (same file) is the edge-triggered variant; presses made
  while a UI block is held are dropped, so a blocking overlay must not keep the block while it
  wants the title to see a tap.
- `AcquireUIBlock()` (`input_system.cpp:589`) is a refcount, not a bool. `ui_blocks > 0` makes every
  user neutral. Nothing in the touch path acquires it (verified earlier), so the port's own overlays
  never mute the title this way.
- The touch driver is a *real* pad: it answers `GetDeviceState` from `ControlState`, which is a
  latch/pulse machine. Everything the title does (menus, QTEs, camera, movement) therefore runs on
  the title's own code with no patching.
- `ControlState::ReadAt` short-circuits to an empty `PadState` in four cases, in this order:
  1. `!enabled_` (ON-SCREEN TOUCH CONTROLS = OFF) — `state.cpp:868`
  2. `editing_layout_` (reposition mode) — `state.cpp:869`
  3. `options_nav_active_ && options_consume_guest_nav_` — `state.cpp:872`
  4. nothing else: pills, latches and gameplay controls are applied after these gates.

Case 3 is the only port-side "everything is dead" state, and it is deliberately *before* the pill
application. See §3.

---

## 2. The frame the title is in decides everything (observed)

`ClassifyGuestState` (`src/hooks/game_state_model.cpp:12`) maps sampled guest memory to six modes.
The rules that matter for input:

| Priority | Condition | Mode |
| --- | --- | --- |
| 1 | `MoviePlayer+4 == 1` or Bink handle | cutscene (menu if a dialog is up) |
| 2 | dialog / main menu / pause root / map visible | menu |
| 3 | start or legal widget visible | start_screen |
| 4 | cutscene mgr playing, or cutscene byte | cutscene |
| 5 | no `UIFrontEnd` pointer | unknown |
| 6 | front-end state `1` | start_screen |
| 7 | front-end state `>= 4` **and** any load gate set | **loading** |
| 8 | front-end state `>= 4`, all load gates clear | **gameplay** |
| 9 | front-end state `2/3` | menu |
| 10 | otherwise | gameplay |

The load gates for rule 7 are (`game_state_model.cpp:52`):

```
game_load_state != 0 || world_busy_nodes != 0 || fe_load_flag_a != 0 ||
fe_load_flag_b != 0 || fe_load_mask != 0 || !world_ready_byte
```

Rule 5–8 was derived from `UIFrontEnd::Update` (`0x825E6A90`): state **4 is normal in-game
monitoring**, not "loading". State 4 + a gate is loading; state 4 + no gate is gameplay.

### 2.1 What the two front-end flags actually are (observed, new)

> **Correction 2026-12-08 (unit `SCRIPT-1`, see `docs/RE_SCRIPT_VARS.md`).** The table below is right
> about the mechanics but wrong about flag B's owner. A full-image store scan for `0x82DBBD56`
> yields **three** stores: `0x82606C0C` (`Curtain_Show` sets 1), `0x82606D44` (`Curtain_Hide`
> clears 0) and `0x8263EB50` (front-end init, writes 0). `Curtain_Show 0x82606BE8` has **one**
> caller in the whole image: `0x82739C30` inside `BeginSense 0x82739B88`, the Spider-Sense
> controller. So flag B means "the **Spider-Sense** curtain is up" — it is not a loading flag at
> all. Loading uses flag A plus the load mask at `fe+0x2D4`.
> The functions named "CurtainUI::Show/Hide/Update" further down are really
> `SenseController::BeginSense / RequestHide / EndSense / Update`; `RequestHide` (`0x82739C50`)
> only sets `+0x15`, it does not hide. Full mapping and the five independent hide paths are in
> `docs/RE_SCRIPT_VARS.md` §2–§3.

| Address | Meaning | Writers |
| --- | --- | --- |
| `0x82DBBD55` | **loading screen visible** (the title's "Loading" panel) | `0x82606AF8` sets 1; siblings `0x82606A18`/`0x82606A80` set 1 too. Other writers: `0x8260E168`, `0x8263EB4C` |
| `0x82DBBD56` | **SENSE curtain visible** (black fade, no panel) | `0x82606BE8` sets 1 (only caller: `BeginSense 0x82739C30`), `0x82606D20` clears 0, `0x8263EB50` clears 0 at front-end init |

Disassembly of the writers:

- `0x82606AF8(frontend, u8 flag)`: `stb 1 → 0x82DBBD55`, then
  `frontend+0x27C = 4` if `flag != 0`, else it falls through to the state-8 path
  (`stw 11, 636(3)` is the same `+0x27C` store), then `UIFrontEnd::Update`.
  Two siblings (`0x82606A18`, `0x82606A80`) set the state to `8`/`9` and the same flag.
- `0x82606BE8(frontend, u8 flag)`: `stb 1 → 0x82DBBD56`, `frontend+0x27C = 4` when `flag != 0`,
  then a `+0x120` sub-object (a string/list op) and `0x828280F8(..., 0x1000)`.
- `0x82606D20(frontend, u8 flag)`: `stb 0 → 0x82DBBD56`, `frontend+0x27C = 0`, same `+0x120` op.

So flag A = "the loading *screen* is up", flag B = "the screen is covered by the *curtain*".
`0x82DBBD55/56` are confirmed by the reads at `0x825B8E3C`/`0x825B8E4C` (the function that recomputes
`frontend+0x2D4`, the load mask) and at `0x82795078`.

Note on pointers: `UIFrontEnd` is **heap allocated**, so the sampled pointer is a low address
(`0x00BD4FA0` in every log), not `0x82……`. Any "plausible pointer" check must accept addresses below
the image base. The only `0x82……` value in the sampler is the global slot
`0x82DBBF34` that *holds* the pointer.

---

## 3. Case study: the SENSE (LT) freeze — the curtain is one of five gates, not one variable

> **Correction 2026-12-08 (unit `SCRIPT-1`).** This section was written from a partial read of the
> update. What survives: the device evidence (§3.1) and the variable read at `0x82741044`. What does
> not: the claim that the variable is *the* gate. The real structure is
> `SenseController::Update 0x82740E98` with a state at `+0x10`
> (`0` idle/auto, `1` on, `2` stopping); the variable appears only in the **state-0** branch, and the
> call at `0x8274106C` is `RequestHide` (sets `+0x15`), not a hide. `Curtain_Hide` has five other
> call sites that never read the variable. Read `docs/RE_SCRIPT_VARS.md` §2.2–§3 instead of the
> "Therefore…" paragraph below.

### 3.1 Device evidence (`LOGS/Spiderman Web Of Shadows_003.log`, 17:30:59)

```
17:30:59.594  touch: pointer down in gameplay -> lt
17:31:00.451  wos: ui mode gameplay -> loading (fe=0x00BD4FA0 state=4 ... movie=2/0x0 cs=0/0)
17:31:00.453  wos: loading 0 ms: fe_state=4 state=0 sub=0 mission=4 world_ready=1
              busy_nodes=0 fe_flags=0/1 mask=0x0 io_read+=10000996 ...
17:31:03.941  touch: pointer down in loading -> ui_load_continue
17:31:04.970  touch: pointer down in loading -> ui_load_continue
...
17:31:07.676  touch: pointer down in loading -> ui_load_back
...
17:31:09.332  touch: pointer down in loading -> nothing        (panel closed by then)
```

`fe_flags=0/1` = flag A `0`, flag B `1`. Nothing ever changes it; the log keeps printing
`fe_state=4 state=0 sub=0 mission=4 world_ready=1 busy_nodes=0 fe_flags=0/1 mask=0x0` with a steady
~34 KB/s `io_read` and ~32 % of a core on the render thread. So:

- The **load has already finished**: every slot job is state `4` (done), `mask=0x0`,
  `state=0`, `world_ready=1`, `mission=4`.
- The only gate still set is **flag B** — the curtain. The title is behind a black fade that it
  refuses to lift, and it ignores the pad while that state is up. That *is* the "all controls stop
  responding". The port did not swallow anything: the taps were hit-tested and logged, and the
  driver emitted `A`/`B`; the title had no consumer.

For contrast, the *loading screen* path in the same session:

```
17:29:51  ui mode gameplay -> loading   (fe_flags=0/0 mask=0x8 -> 0xA -> 0x8)
17:29:58  touch: pointer down in loading -> ui_load_continue
17:29:58  ui mode loading -> gameplay   (state=4)
```

A reaches the title and dismisses it — because flag A / mask is the loading *screen*, which has a
"continue" handler. Flag B has none.

### 3.2 Why the curtain never lifts (observed disassembly)

Curtain show/hide is **front-end state**, not the mission loader, and it is owned by the
Spider-Sense controller (player `+0x3FC`):

```
0x82739B88  SenseController::BeginSense(bool)   +0x14=1, fades in, calls
                                                Curtain_Show(*(0x82DBBF34), flag) -> flag B = 1
0x82739C50  SenseController::RequestHide(bool)  posts an event, sets +0x15 = 1 (does NOT hide)
0x82739CE0  SenseController::EndSense(r4, r5)   clears flags, timer = 0, calls Curtain_Hide
0x82740E98  SenseController::Update()           state at +0x10: 0 idle/auto, 1 on, 2 stopping
```

`Curtain_Show` is called from **one** site (`0x82739C30`, inside `BeginSense`); `BeginSense` is
reached from `Start` (`0x82739D38`, driven by the SLIM command
`slf__spiderman_lock_spider_senses_on`) and from two sites inside the update. `Curtain_Hide`
(`0x82606D20`) is reached from **five** independent teardown paths (`0x82739D2C`, `0x82739DC4`,
`0x82739E58`, `0x82740E90`, `0x82741130`) plus `0x827475C8`; none of them needs the variable.

The state-0 timeline is the only place the variable appears, and there are **four** gates before the
"hide request" at `0x8274106C`:

1. `0x82660D70(*(owner+0x520) + 0x1728, 0)` — a bitfield getter on a state block. If non-zero the
   timer is reset and the whole timeline is skipped (so a permanently-true result freezes it too).
2. a fade timer (`+0x0C`) crossing `0.3f` (`0x82061500`) → re-runs `BeginSense`, and crossing `1.0f`
   (`0x82001A58`) → the hide block.
3. `[owner->vtbl + 0x4C4]()` must be **non-zero** (`0x82741034`).
4. finally:

```
0x82741044  lwz 3, *(0x82F71C78)          ; gameplay-variable manager
0x8274104C  addi 4, 10, 5756              ; 0x8206167C
0x82741054  bl 0x8296B7A8                 ; get variable by name
0x82741058  lbz 9, 0(3)                   ; no null check: a miss faults the guest
0x8274105C  cmplwi 6, 9, 0
0x82741060  beq 0x82741070                ; value == 0  →  skip the hide request
0x8274106C  bl 0x82739C50                 ; value != 0  →  RequestHide(1)
```

and `0x8206167C` is:

```
gv_hidden_spidey_sense_unlocked
```

(`0x8296B7A8` = `manager+0x10` → tail call `0x82974D28`, a name→variable lookup that returns `0` on a
miss, `li 3,0` at `0x82974D9C`.)

**Therefore (revised):** the state-0 timeline is *designed* to request the recede only once the
gameplay script variable `gv_hidden_spidey_sense_unlocked` is non-zero — but the normal end of the
sense is `Stop`/`EndSense` from the mission script, which is unconditional. If the script never
issues it, the curtain stays whatever the variable says. That is a **script/state deadlock** (or the
state-0 sub-case), not proof of a variable bug; §3.3 is how to tell them apart. Also note the lookup
has no null guard, so "variable missing" would show up as a **fault**, not as a silent freeze — and
`runtime.protect_zero` defaults to true and is locked, so the miss really does fault.

**Inferred (needs one device run to confirm):** the LT press is what starts it. The fade began 0.86 s
after `pointer down -> lt`, at a point where `mission=4`, `state=0`, no movie, no cutscene. Note that
the script path `Start → BeginSense` is *instantaneous*, while the state-0 timeline shows the curtain
at its `0.3 s` crossing, so the gap slightly favours the timeline; it does not settle it. To rule out
coincidence, press SENSE in free roam away from objectives and watch for flag B.

### 3.3 Cheap confirmation experiments (in priority order)

0. **No rebuild: connect a physical pad and repeat.** The touch overlay's `kLoading` policy drop is
   port-side, so a Bluetooth/USB pad reaches the guest directly. If the curtain lifts after pressing
   the button the tutorial asks for, the freeze is the port's input policy (see `RE_SCRIPT_VARS.md`
   §7 H1); if it does not, the guest really is stuck in `SenseController` state 1.
1. **Log the flag pair + state every second** (already partly there): add `fe_flags`, `mask`,
   `state`, `frontend+0x27C` to the 1 Hz `wos: loading` line even when the mode is not loading, and
   log transitions of `0x82DBBD55/56` with a backtrace-free "who" hint (call site address is not
   available without a write watchpoint, so log the frame's mode + pad state instead).
2. **Log the SenseController fields** (`player+0x3FC`: `+0x10` state, `+0x14` showing, `+0x15` hide
   requested, `+0x0C` timer, `+0x1C` elapsed). `state == 1 && +0x15 == 0` ⇒ the script never stopped
   it (H1); `state == 0` with the timer past 1.0 ⇒ one of the four state-0 gates suppressed it (H2).
   The player pointer is `*(*(*(0x82F51288)+0x120)+0x1C)` exactly as `0x827D6908` computes it.
3. **Read the variable live**: hook `0x82741054` (at `REX_MIDASM_AT … 0x82741058, before`) and log
   `*(u8*)ctx.r3.u32` for `gv_hidden_spidey_sense_unlocked`. If it is `0` while curtained, gate 4 is
   satisfied — but that alone does not prove it is the *firing* gate, because three others precede
   it.
4. **Force the variable** (diagnostic only): after the lookup, write `1` to that byte and see whether
   `RequestHide` alone lowers the curtain. `RequestHide` only sets `+0x15`; whether anything consumes
   `+0x15` is itself an open question (§2.2 of `RE_SCRIPT_VARS.md`), so a negative result here is not
   conclusive either.
5. Only then decide policy: a root-cause fix is to make the mission script run (or to keep gameplay
   input alive while flag B is up), **not** to clear `0x82DBBD56` unconditionally.

### 3.4 Why the pills are a false affordance in this state

`BuildUiPillsLocked` (`src/touch/state.cpp:426`) offers `ui_load_continue` (A) and `ui_load_back` (B)
for `kLoading`. That is right for flag A, wrong for flag B: a curtain has no handler. Either the
classifier needs a seventh mode (`kCurtain`) or the pills must be suppressed when
`fe_load_flag_a == 0 && fe_load_flag_b != 0`. Right now the UI advertises two buttons that cannot
work, which is why the freeze *looks* like a broken Continue prompt.

---

## 4. Second lock: the port's own Options modal can mute the pad

`src/touch/overlay.cpp:415`:

```cpp
} else if (in_options) {
    // Our menu owns the pad and the whole screen while it is up: no guest nav, no touch drops.
    controls_.SetOptionsNavActive(true, true);
    DrawOptionsHub(io, true);
```

and `src/touch/state.cpp:872`:

```cpp
if (options_nav_active_ && options_consume_guest_nav_) {
    // Options UI owns navigation; do not leak D-pad/stick/face inputs into background game menus.
    return out;                       // ← empty PadState, before pulses and pills
}
```

`g_main_menu_options_open` is set by the `WoSMainMenuConfirmOptions` midasm hook
(`menu_options_hooks.cpp:228`) and cleared only by `WoSMainMenuOnBack` (`0x8263C600`),
`WoSMainMenuOnShow` (`0x8263C1D8`), or the port's own `CloseMainMenuOptions()` (BACK row).
So:

- If the title leaves the injected OPTIONS subpage without calling `OnBack` — or if the port
  re-enters the options branch while the flag is stale — **every pad button is dropped** while the
  port's panel is on screen. That matches "the panel is up and nothing responds", including the
  game's own menu behind it.
- The early return also suppresses the **loading pills**. If a load starts while the Options modal
  is considered open, Continue/Back are drawn, taps are logged as hits, and nothing is emitted.
  This is a genuine ordering bug: lucky the reported Sense freeze was the guest curtain, but this
  path can produce the same symptom.

Recommended instrumentation (no behaviour change): log `options_nav_active_`, `consume`,
`IsMainMenuOptionsOpen()`, `IsInOptionsMenu()` on every transition, plus when `ReadAt` returns
empty because of the modal gate. That single line would have distinguished the two locks.

---

## 5. Guest menu/UI layer: what is known and where the hooks are

### 5.1 Main menu

- `UIMainMenu::ctor` `0x82637B38`: list widget at `this+376` (cap 7) gets 5 items —
  `2490 NEW GAME`, `2491 CONTINUE`, `2493 LOAD GAME`, `384 VIBRATION`, `351 CREDITS` — plus paired
  column-2 blanks (`this+380`). Confirmed by the port's injection hook at `0x82637DC0`.
- `UIMainMenu` selected row `+0x194` (written by `0x8263AE84`), active row `+0x19C`
  (`0x8263C1E8`), subpage `+0x1A8` (`0x82637EF4`, `-1`/`0..5`).
- Confirm dispatch `0x8263C208`: `r3 == 4` selects CREDITS; the subpage is written at
  `*(r31+72)` with `r31 = this + 0x160`.
- Back `0x8263C600`: returns subpage > 0 to 0.
- The port injects its OPTIONS row by appending a string at `0x82637DC0` and a blank sub-row at
  `0x82637EC0`, confirms by hooking `0x8263C40C` (`r3 == 5`), and raises the `MoveDown` clamp
  (`0x825E4B0C`) from 4 to 5. All of this runs *inside guest code*; the title still owns focus,
  highlight and callbacks.

### 5.2 Pause root / in-game options

- `UIFrontEnd + 0x128` = `PauseRoot`; `Show` `0x82600810`, `Hide` `0x82600AE0`.
- `+0x10..+0x14` = `std::vector<Tab*>` `[Missions, Skills, Options]`; `+0x30` visible byte;
  `+0x34` active tab index (`-1` closed, `2` = Options).
- Device log proof: pressing START in gameplay yields
  `ui mode gameplay -> menu (pause=1 tab=2 opt=1 map=1)` — i.e. all three flags latch together.

### 5.3 Where the title reads the pad (for a custom-input hook)

The title never calls the HID drivers directly; it goes through XAM. Two practical hook points:

| Point | What it gives | Cost |
| --- | --- | --- |
| `rex::hid::InputSystem::GetState` / `TakePadPresses` (SDK, `src/hid/input_system.cpp`) | the exact pad state the title sees, per user, after deadzone; packet counter | one SDK patch, no guest addresses |
| `TouchInputDriver::GetDeviceState` (`src/touch/driver.cpp`) | the same, but before the input system merges drivers/UI blocks | port-local, testable in unit tests |
| guest `XamInputGetState` thunk (XAM export) | per-title-call view, useful to see which user index the title polls and when | midasm/import hook |
| guest menu callback (`0x8263C208` etc.) | direct menu activation without the pad | brittle; used already for OPTIONS injection |

For "always-on virtual gamepad", the correct shape is a second HID driver (or a mode of
`TouchInputDriver`) that always reports a neutral-but-present pad, so `GetState` never returns
`kNotFound` and menus see a pad even when the user has not touched the screen. Do **not** fake
presses at the XAM layer: `TakePadPresses` drops edges made during a UI block, and the title
debounces on the packet counter.

---

## 6. Settings audit: which rows can actually do something

Every key below exists in the SDK (checked in `rexglue-sdk/src/base/settings/aliases.cpp`,
`xenos_settings.h`), so none is a typo. The risk is *when* the value is consumed.

| Row | Key | Consumed | Verdict |
| --- | --- | --- | --- |
| INTERNAL RESOLUTION | `gpu.resolution_scale_x/y` | per frame (driver base, `GetResolutionScale`) | live |
| NATIVE 2X MSAA | `gpu.xenos.native_2x_msaa` | pipeline/RT creation | likely next-frame; may need pipeline rebuild |
| ANISOTROPIC FILTERING | `gpu.anisotropic_override` | sampler creation (cached) | may be no-op until sampler cache flush |
| OCCLUSION QUERIES | `gpu.xenos.occlusion_query_enable` | per draw (`vulkan/command_processor.cpp:609`) | live |
| REFRESH GPU PAGES | `gpu.xenos.clear_memory_page_state` | per draw (`:3272`) | live |
| ASYNC SHADER COMPILE | `gpu.xenos.async_shader_compilation` | per pipeline (`:2156`, `:3647`) | live |
| POST-PROCESS AA | `gpu.xenos.swap_post_effect` | CP, re-applied via `xenos_graphics_driver_base.cpp:154` | live if that runs on change |
| SWAPCHAIN DITHERING | `gpu.xenos.present_dither` | `host/presenter.cpp:36` (desktop presenter) | **suspect no-op on Android** |
| LETTERBOX (16:9 classic) | `gpu.xenos.present_letterbox` | `host/presenter.cpp:419` (desktop presenter) | **suspect no-op on Android** — the port also writes `present_aspect` and the guest aspect float itself |
| ASPECT RATIO MODE | `wos.video.aspect_mode` | port: overlay + `SyncGuestAspectRatio` → `0x8206E73C` | live, but the two mechanisms overlap |
| EXPAND 16:9 CUTSCENES | port aspect plan (`fmv_fill`) | port | live |
| MAILBOX PRESENT | `gpu.vulkan.allow_present_mode_mailbox` | swapchain creation | **restart required** |
| VSYNC | `gpu.vsync` | present selection | live |
| FPS LIMIT | `gpu.frame_limit` | port/CP | live |
| VBLANK RATE | `gpu.xenos.vblank_rate` | per frame | live |
| IN-GAME GAMMA / BRIGHTNESS | `OptionsStruct + 0x6C`, game singleton | port writes guest memory | live |
| 16-BIT GAMMA TARGET | `gpu.xenos.gamma_render_target_as_unorm16` | RT creation | restart |
| CONTROLLER VIBRATION | `hid.vibration` | input system | live |
| EASY WEB SWINGING | `OptionsStruct + 0x6B` | guest | live |

The two "suspect no-op on Android" rows are the ones to test first: the Android surface path does not
go through `host/presenter.cpp`, so `present_letterbox`/`present_dither` may simply never be read.
That would make three of the delivered VIDEO rows inert (they change a setting nothing consumes),
which matches "some of the settings we added do nothing". Fix direction: either drop those rows or
route them through whatever the Android presenter actually uses.

The TOUCH rows (`wos.touch.*`) are all applied every frame by `ApplyTouchSettings()` and
`SyncAspectSettings()`, so they cannot lock input by themselves — a Touch-related freeze must come
from §3 or §4, not from the setting write.

---

## 7. Open questions, in the order they should be answered

1. **Does LT always start the curtain?** Press SENSE in free roam, first and second time, and log
   `0x82DBBD55/56` at 1 Hz. (§3.3 probe 1)
2. **What is `gv_hidden_spidey_sense_unlocked` doing here?** Value while curtained, and who writes
   it in the title (only one `.text` reference — the setter is SLIM script data, so search the
   mission `.pak`/script bundles, not `.text`).
3. **Does the hidden-sense transition need assets the port never loads?** If forcing the variable
   lifts the curtain but the screen is still wrong, the transition is a real feature that needs
   its effect pipeline, not just the flag.
4. **Is `IsMainMenuOptionsOpen()` ever stale?** Log every transition + the `ReadAt` modal gate; a
   stale flag would explain menu freezes after closing the port's OPTIONS page with the title's B
   instead of the port's BACK row.
5. **Do `present_letterbox` / `present_dither` reach the Android presenter at all?** One grep in the
   Android surface code settles the "dead settings" audit.
6. **Should `kLoading` be split?** A `kCurtain` mode would make the overlay stop offering
   Continue/Back when there is nothing to continue, and would make future bug reports read
   correctly.

## 8. Reproduction recipe

```
# guest image and listing
$PREFIX/tmp/wos2.elf                      # decoded image, base 0x82000000
$PREFIX/tmp/wos2.asm                      # llvm-objdump -d --triple=powerpc-unknown-linux-gnu
llvm-objdump -d --triple=powerpc-unknown-linux-gnu --start-address=… --stop-address=… wos2.elf

# evidence logs (device)
LOGS/Spiderman Web Of Shadows_003.log     # new build: camera drag, load, SENSE freeze at 17:31
LOGS/Spiderman Web Of Shadows_002.log     # old build: gameplay, load completes, touch accepted
LOGS/Spiderman Web Of Shadows_001.log     # pause menu (pause=1 tab=2 opt=1 map=1), menu taps
```

Useful log greps:

```
grep -a "ui mode" LOGS/*.log
grep -a "loading .* fe_state" LOGS/*.log
grep -a "pointer down" LOGS/*.log
```
