# RE: guest UI, menu and controls system

Unit `UI-1`. Companion files: `docs/RE_INPUT_AND_MENUS.md` (port-side input path and the SENSE
freeze), `docs/RE_CONTROLS.md` (glyphs + six-mode classifier), `docs/re_vtables_ui.txt`
(machine-readable vtable dump, 523 rows).

Everything below is marked **observed** (disassembly / device log / running code) or **inferred**.
Image is the flat 16 MiB `.text` blob at `0x82000000`..`0x83000000` (`wos2.asm`,
`wos_decoded2.img`). Above `0x82BDC41C` is **not code** (import thunk + export + RTTI/strings), so
never treat a value like `0x82C11590` as a function.

---

## 0. The one thing that unlocks the whole UI: RTTI is intact

The earlier note "RTTI is stripped" was wrong, and that wrong assumption is why the menu classes
could not be found by name. MSVC RTTI is fully present; it is just not referenced directly by code.

**Observed layout (Xbox 360 / MSVC, 32-bit, big-endian):**

```
TypeDescriptor  (.?AVName@@)  = { void* pVFTable = 0x822351C4; void* spare = 0; char name[]; }
                                -> name string is at  td + 8
CompleteObjectLocator (COL)   = { u32 signature = 0; u32 offset; u32 cdOffset = 0; u32 pTypeDescriptor }
vtable                        = [ -1 ] = COL      (i.e. the dword right before slot 0)
                                [  0 ] = deleting destructor
                                [  1..] = virtual methods
```

`offset` in the COL is the byte offset of the sub-object this vtable belongs to. `offset == 0` is
the primary vtable; non-zero means a secondary base/interface (see §2).

Recovery recipe (this produced 3 459 COL→vtable pairs; 523 are UI/menu/input classes):

1. regex all `.?AV...@@` strings in the image; `td = name_addr - 8`; accept only if
   `*(u32*)td == 0x822351C4`.
2. for every dword in the image equal to a `td`, candidate `col = that_addr - 12`; accept if
   `*(u32*)col == 0` and `*(u32*)(col+8) == 0`. The offset field is `*(u32*)(col+4)`.
3. for every dword equal to a `col`, the vtable starts at `that_addr + 4`. Sanity check:
   slot 0 is `0` or an address below `0x82BDC41C`.

Dump is in `docs/re_vtables_ui.txt` (`vtable  col  base-offset  class`); regenerate with
`$PREFIX/tmp/ppc.py` conventions if needed. Class names are the original Rare/Activision names and
are trustworthy: they match the strings the game itself uses (`ui_pausemenu`, `ui_mainmenu_nav_bar`,
`ui_button_xe_a`, …).

---

## 1. UI class inventory (observed)

Vtables live in `0x8203xxxx`..`0x8207xxxx` (read-only data), not next to the code.

### 1.1 Screens / front-end

| Class | vtable | base-offset | Notes |
| --- | --- | --- | --- |
| `UIScreen` | `0x8204283C` | 0 | base class for every full-screen UI; layout object at `this+16` |
| `UIPauseMenu` | `0x82042C24` | 0 | primary; thin pause root |
| `UIPauseMenu` (iface) | `0x82042BBC` | `0x150` | secondary interface sub-object |
| `UIStartScreen` | `0x820452AC` | 0 | primary (press-start / title) |
| `UIStartScreen` (iface) | `0x82045244` | ? | secondary |
| `UILegalScreen` | `0x82045394` | 0 | legal/copyright screen |
| `UIMainMenu` | `0x820454E4` | 0 | primary (the object the port calls "the menu") |
| `UIMainMenu` (iface) | `0x8204547C` | `0x160` | **all navigation/confirm/back lives here** |
| `UIFrontEnd` | `0x82045724` | 0 | front-end owner, drives screen transitions |
| `IGO3DLoadingScreen` | `0x8203E...` | 0 | see `re_vtables_ui.txt` |
| `IGO3DLetterbox` | `0x820423F...` | 0 | cinematic bars |

### 1.2 Pause / scrapbook (the tabbed menu)

`IGO3DScrapbook` is the pause-menu container; the tabs are subclasses.

| Class | vtable |
| --- | --- |
| `IGO3DScrapbook` | `0x8203BD34` |
| `IGO3DScrapbookTabPages` | `0x8203FEC4` |
| `IGO3DScrapbookSubTabPages` | `0x8203FFBC` |
| `IGO3DScrapbookTabPages_Skills` | `0x820417CC` |
| `IGO3DScrapbook_CharStats` | `0x82041344` |
| `IGO3DScrapbook_MissionLog` | `0x820414AC` |
| `IGO3DScrapbook_Skills` | `0x820418C4` |
| `IGO3DScrapbook_Skills_Status` | `0x82041A24` |
| `IGO3DScrapbook_Skills_Allies` | `0x82041B04` |
| `IGO3DScrapbook_Options` | `0x82041BE4` |
| `IGO3DScrapbook_Options_SubPanel` | `0x8204500C` |
| `IGO3DScrapbook_Options_BooleanSubPanel` | `0x82041F34` |
| `IGO3DScrapbook_Options_SliderSubPanel` | `0x82042124` |
| `IGO3DScrapbook_Options_GammaSubPanel` | `0x82042234` |
| `IGO3DScrapbook_Options_Controller` | `0x82042344` |
| `IGO3DScrapbook_Options_SaveLoadSubPanel` | `0x82041D44` |
| `IGO3DScrapbook_Options_VerifyDialog` | `0x82041E54` |
| `IGO3DScrapbook_Options_Indicator` | `0x82044DEC` |
| `IGO3DScrapbookStationWidget` | `0x8203FC74` |
| `IGO3DTabPageWidget` | `0x8203FDC4` |

This is the complete option set the shipped game exposes: **boolean, slider, gamma, controller,
save/load, verify**. There is no separate "video/audio" panel class — those knobs are the boolean
and slider panels. The port's built-in OPTIONS page mirrors this list.

### 1.3 Dialogs and prompts

| Class | vtable |
| --- | --- |
| `IGO3DMessageBox` / `...MessageBox` iface | `0x8203C534` / `0x8203C55C` |
| `IGO3DModalSaveDialog` (3 vtables) | `0x8203EA9C`, `0x8203EAAC`, `0x8203EB14` |
| `IGO3DGenericModalDialog` | `0x8203E9A...` (see dump) |
| `IGO3DControllerDisconnectDialog` | `0x8203E9C...` |
| `IGO3DOneButtonVerifyDialogWidget` | `0x8204500C` family |
| `IGO3DButtonTips` | `0x82045644` |
| `SimpleNavButton` / `SimpleTextNavButton` | `0x82048940` / `0x82048CE8` |
| `IGO3DDialogButton` / `_Okay` / `_Cancel` | `0x82049C08` / `0x8204B528` / `0x8204B578` |

Dialog buttons are separate widgets with their own vtables, so a "dialog is up" state can be
detected by scanning the live UI tree for these class vtables instead of guessing from log text.

### 1.4 HUD widgets (gameplay, not menus)

`IGO3DWidget` (`0x82049434`) is the base; ~90 subclasses: health, boss meter, radar, POI, combo,
timer, distance, unlock, hint text, objective text, RVB, zoom map, etc. Full list in
`docs/re_vtables_ui.txt`. These are relevant to the port only for glyph/HUD work, and they all use
the same widget protocol (§3).

---

## 2. Object model: the `+0x160` interface and where menu state actually lives

**Observed** in `UIMainMenu::Confirm 0x8263C208` and `UIMainMenu::OnBack 0x8263C600`:

- The vtable in the `0x8204547C` table is a **secondary interface at object `+0x160`**
  (COL offset `0x160`). Its methods receive `this = primary + 0x160` and convert back with literal
  `addi 3, 3, -352` (`-0x160`) before calling primary code (e.g. `0x8263C554`, `0x8263C63C`).
- Therefore a field read as `this+52` in `0x825E49E0`/`0x8263C208` is **primary + 0x194**.

Menu state on the primary object (observed, and it matches `src/hooks/game_state_model.h` exactly):

| Offset | Type | Meaning | Proof |
| --- | --- | --- | --- |
| `+0x18C` | f32 | repeat/axis timer, reset to the "0 impulse" constant on each confirm/back | `0x8263C23C`, `0x8263C61C` |
| `+0x194` | i32 | selected main-list index | `0x8263C1DC` (`stw 29,404`), `0x825E4B0C` clamp |
| `+0x19C` | i32 | active row / "sub-page open" state (0 = list, 1 = sub-page, …) | `0x8263C1E8` (`stw 1,412`) |
| `+0x1A8` | i32 | sub-page id (guest enum 0..6; port injects 7 for OPTIONS) | `0x8263C1E0`, `0x8263C550` |

Sub-object `+0x160` also caches: `+0x00` vptr, `+0x04` list widget pointer, `+0x08` flags
(`0x825E6DD0` is `flags |= (mask & arg)`), `+0x10` layout object.

**Implication for hooks:** writing `UIFrontEnd + 0x194/0x19C/0x1A8` (what the port already does) is
correct. Writing "widget + 52" only works if you already subtracted `0x160`.

---

## 3. Widget container protocol: how input reaches a menu (observed)

The generic container input dispatcher is `0x825F1B48` (`IGO3DScrapbook::...` iface slot `+0x3C`):

```
this+16   = begin of child array, this+20 = end
this+52   = selected child index
count     = (end - begin) / 4
child     = begin[selected]
if (child && child->vt[0x138]() /*can receive input*/)
    child->vt[0x11C](event);          // handle input, then return
else
    this->vt[0x0C](event);            // container's own handler
```

Child-liveness check per frame is `0x825DB640`: it walks the child array at `this+436/+440` and
`this+368/...`, and calls `child->vt[0x08](dt)` on each.

So:

- **`vt[0x138]` = "is this widget focusable/active"**, `vt[0x11C]` = "process one input event".
- A menu list is a container whose selected index is `+52`; the row widgets are separate objects.
- Input is *pulled*, not pushed: there is no global "menu handler" switching on a key code. That is
  why no `andi.`/button-mask compare exists near the menu code — the event object carries the
  already-mapped action.

**Practical hook for navigation:** intercept the event at `0x825F1B48` entry, or at the concrete
list's `vt[0x11C]`. Do not hook `0x825E49E0` expecting to catch every press; it is called by the
list only when the list is the focused child.

---

## 4. `UIMainMenu`: navigation, confirm, back (observed)

Control map, secondary vtable `0x8204547C`:

| Slot | Address | Role |
| --- | --- | --- |
| `+0x08` | `0x825CD9F8` | trampoline → own `+0x1C` (confirm) |
| `+0x0C` | `0x825E49E0` | **MoveUp** |
| `+0x10` | `0x825E4AC0` | **MoveDown** |
| `+0x14` | `0x825CDA08` | MoveLeft = empty |
| `+0x18` | `0x825CDA10` | MoveRight = empty |
| `+0x1C` | `0x8263C208` | **Confirm** |
| `+0x20` | `0x825E4BC8` | Confirm wrapper |
| `+0x28` | `0x8263C600` | **OnBack / Cancel** |

Primary vtable `0x820454E4`: `+0x00` dtor `0x8264A598`, `+0x04` `0x825FA9B0`, `+0x08` `0x8263ABA0`,
`+0x0C` `0x825E4CC0` (update guard).

### 4.1 MoveUp / MoveDown

- Both first check `*(0x82DBE214)` = `kMoviePlayerPtr`; if it exists and `movie+4 == 1` (playing),
  navigation is ignored (`0x8263C21C`..`0x8263C230`).
- `MoveDown 0x825E4AC0` clamps the selected index to 4 (`0x825E4B0C`), then clamps the sub-page
  index depending on the active sub-page: 3 for sub-page 1, 1 for sub-pages 2/3/6.
- Repeat timing uses `+0x18C` and the constant at `0x82001A5C`.

### 4.2 Confirm (`0x8263C208`) — the whole main-menu decision tree

1. If MoviePlayer exists and is `playing == 1` → return (no input in cutscenes).
2. Read `*(0x82D587B4)` = the **app/game singleton** (the object constructed at `0x828B2188`; the
   port calls this address `kProfileGlobalsAddr`, a misnomer — see `RE_SCRIPT_VARS.md` §8.4); take
   `game+440` (`+0x1B8`) = the `OptionWrapper*`. If the wrapper is **0** the gate is skipped
   (`0x8263C264`), otherwise `0x826C5390(wrapper)` returns `*(wrapper+4)+214` (a byte, `+0xD6`);
   if that byte is 0 → return (front-end not accepting confirms).
   *(Earlier revisions of this doc wrote `0x82D687D4`; that was a typo. The step-1 movie check reads a
   different global, `0x82DBE214`. See `RE_SCRIPT_VARS.md` §8.4.)*
3. Dispatch on the active sub-page: `0x8263C280 lwz 11,72(this)`; if `> 6` → common exit
   `0x8263C554`, else jump through the 7-entry table at `0x8263C2A8` =
   `{0x8263C2C4, 0x8263C46C, 0x8263C4B0, 0x8263C4F4, 0x8263C554, 0x8263C440, 0x8263C518}`.
   Sub-page 0 (`0x8263C2C4`) is the main-menu row switch: get the selected row from `this+24` →
   `vt[0x19C]()`; **row 0** is handled inline, rows `1..4` branch to the cases below, anything else
   exits. Switch:

| Row | Handler | Effect (observed) |
| --- | --- | --- |
| 0 | `0x8263C2C4` | checks app singleton `0x8293E6B8` `vt[0x28]`; on success sets sub-page **2** and active state 1 |
| 1 | `0x8263C354` | checks flow state `0x826C5620(flow,0) == 1`; sets save slot 0 → load path |
| 2 | `0x8263C380` | gate `0x825CDB08(base)`; sets sub-page **1**, active 0 |
| 3 | `0x8263C3AC` | sets sub-page **6**; active = 1 if `input_mgr+2046` (input suppressed) else 0 |
| 4 | `0x8263C40C` | CREDITS: compares a float at `0x82DBBDCC` area and calls `0x8269F500(ui_mgr, 0x82041xxx)` |
| 5 | port hook | built-in OPTIONS, sub-page **7** (`kMainMenuOptionsSubpage`) |

Row names are **inferred** from these handlers: 0 = new game, 1 = continue, 2 = load, 3 = extras /
scrapbook, 4 = credits.

Sub-page dispatch table is at **`0x8263C2A8`**, 7 entries (`sub-page 0..6`), read after
`if (sub-page > 6) goto common_exit`:

| Sub-page | Handler | Role (inferred) |
| --- | --- | --- |
| 0 | `0x8263C2C4` | new game |
| 1 | `0x8263C46C` | load game (picks save slot, then tail loads it) |
| 2 | `0x8263C4B0` | if active 0 → go back to parent, else reset flow |
| 3 | `0x8263C4F4` | back-to-parent guard |
| 4 | `0x8263C554` | common exit |
| 5 | `0x8263C440` | back-to-parent or set slot |
| 6 | `0x8263C518` | **extras**: toggles input suppression, resets sub-page 0 |

Confirm tail (`0x8263C554`..`0x8263C5B4`) always:
`0x82637ED0(base)` (rebuild/refresh list) → if a save slot was chosen: `0x826C5038`, `0x826C5648`,
app singleton `vt[0x34]`, `0x826C5298`, then `base+64 = 1`; finally plays UI sound id **`0x1000`**
via `0x828280F8`. That sound call is the cheapest "did the menu action fire" breakpoint.

### 4.3 OnBack (`0x8263C600`)

- `+0x18C = 0` timer reset.
- If sub-page is 0 → nothing; if it is 3 or 6 → sub-page = 0; then `0x82637ED0(base)` and sound
  `0x1000`.
- OnBack deliberately does **not** clear the active state (`+0x19C`), so the list redraws under the
  sub-page.

---

## 5. Pause menu and scrapbook tabs

`UIPauseMenu` itself is thin (primary `0x82042C24`: dtor `0x8264A168`, `0x825CE1F8`,
`0x82604E38`, `0x825B99B0`). Its interface vtable `0x82042BBC` has the real overrides:

| Slot | Address |
| --- | --- |
| `+0x08` | `0x825CE210` (init/show) |
| `+0x3C` | `0x82640640` |
| `+0x40` | `0x825A4708` |
| `+0x44` | `0x82640650` |
| `+0x48` | `0x82640660` |
| `+0x5C` | `0x825E6DD0` (flags) |

The pause screen content is the `IGO3DScrapbook` tree. `IGO3DScrapbook` vtable `0x8203BD34`
(own slots): `+0x08 0x825F1A90`, `+0x0C 0x825F1C00`, `+0x10 0x825F1D10`, `+0x14 0x825F1D68`,
`+0x18 0x825F1DC0`, `+0x1C 0x825F1E18`, `+0x20 0x825F1E70`, `+0x24 0x825F1EC8`, `+0x28 0x825F1F20`,
`+0x2C 0x825F1FC0`, `+0x30 0x825F2068`, `+0x34 0x82600D38`, `+0x38 0x82600E98`, `+0x3C 0x825F1B48`
(container input, §3), `+0x40 0x825F1C58`, `+0x60 0x8262B918`, `+0x64 0x826004B0`.

Tab pages (`IGO3DScrapbookTabPages`, `0x8203FEC4`) only overrides `+0x08 0x825DB640` (per-frame
child update) and `+0x0C 0x825C3BE8`; i.e. tab switching is data-driven by the page list, not a
hard-coded L/R handler.

Options panels (`0x82041BE4` family) each override exactly four slots, e.g.
`Options_SubPanel` = `+0x00 0x82648118`, `+0x08 0x825CD158`, `+0x0C 0x825B99B0`;
`BooleanSubPanel` adds `+0x08 0x825E3A08`; `GammaSubPanel` `+0x08 0x825E4238`;
`SliderSubPanel` `+0x08 0x825FA388`; `SaveLoadSubPanel` has six unique slots
(`0x825CB9D8, 0x8262FAB0, 0x825CC298, 0x825E3900, 0x825E3318`).
`Options_Controller` has **no** `+0x08` override (it is the shipped "controller" help panel).

`0x825E3A08` is a reusable "read a boolean option" helper: it branches on `this+0x15C`
(`348`) — mode 1 → ask the MoviePlayer object (`0x826C5220`); mode 0 → read the global byte at
`0x82F4FFC4`; then applies via `0x825CCBE8`/`0x825BA2B0`. Useful as a model if the port ever needs
to emulate an option without owning the panel.

---

## 6. `UIFrontEnd` and the screen transition machine

`UIFrontEnd` vtable `0x82045724`, 18 slots (`+0x00`..`+0x44`):

```
+00 8264A5E8  +04 825E6898  +08 825B7C08  +0C 82605630  +10 82638B70  +14 825B8210
+18 8263CA18  +1C 825D0180  +20 82605C68  +24 8260E570  +28 825E68A0  +2C 825FBEA0
+30 825B8600  +34 825B8820  +38 825B8828  +3C 82615960  +40 825B84C8  +44 825B8588
```

`sense`/curtain note: **`0x825E6A90`** (screen slide/fade transition, state field `this+636`, jump
table `0x825E6B18`) is only called from the curtain/transition code
`0x82606990/0x82606A00/0x82606A70/0x82606AE0` and from tail-branches at `0x825B8910` and
`0x825FC6CC`. In other words the "hidden spider-sense curtain" is implemented as an ordinary
`UIScreen` slide, which is why it can leave the front-end half-way between states when its gate
never fires. See `docs/RE_INPUT_AND_MENUS.md` for the gameplay-variable gate.

Menu list rebuild is `0x82637ED0(base)`; it is called from Confirm, OnBack, and the sub-page
handlers, and is the function to hook if you want "menu contents changed".

UI string table: `0x825E4C40` builds a label from `*(*(0x82DBE214)) + 152` (string-id table);
`0x825CDA18` fetches a row label from a list widget (`this+376`, `vt[0x1C4]`).

---

## 7. The input stack (observed end-to-end)

### 7.1 Import records (this is how to find every XAM call)

XEX import libraries (parsed straight out of `game/default.xex`, header key `0x000103FF`):
`xboxkrnl.exe` (319 records), `xam.xex` (120 records). Record format:
`{u32 guest_address, u32 value}`; value `0x00xxxxxx` = import slot, `0x01xxxxxx` = thunk.

Relevant xam ordinals in this build:

| Ordinal | Import slot | Thunk | Meaning |
| --- | --- | --- | --- |
| `0x190` | `0x82001044` | `0x82BDC41C` | XAM input get-state variant (used with `flags=1`) |
| `0x191` | `0x82001040` | `0x82BDC42C` | **`XamInputGetState`** |
| `0x192` | `0x8200103C` | `0x82BDC43C` | second input state variant |

The guest does not call them directly; it uses two wrappers:

- `0x82B15A18` → `mr r5,r4; li r4,1; b 0x82BDC42C` = `XamInputGetState(user=r3, flags=1, state=r5)`.
- `0x82B15A28` → XAM `0x82BDC41C` with `flags=1`, preceded by a check of the pad-descriptor global
  `0x82D...4444` (appears to be the "pad type / connected" record).

### 7.2 `xenon_input_device` (vtable `0x82075BFC`)

| Slot | Address | Role |
| --- | --- | --- |
| `+0x00` | `0x8290A7B0` | ctor |
| `+0x04` | `0x8290A778` | ctor |
| `+0x08` | `0x8290A7E8` | `return this+4` (owner) |
| `+0x18` | `0x8290AA10` | axis/button query (id `24` special) |
| `+0x1C` | `0x8290A960` | `(this+64 - this+68)` as float |
| `+0x20` | **`0x8290B728`** | **poll one pad** |
| `+0x30` | `0x8290A938` | reset: zero `this+8..+36` (current *and* previous state) |
| `+0x44` | `0x8290AAE8` | dispatch on input id through table `0x82D0AB18` |

**Poll `0x8290B728`** (this is the function to hook for "is the guest reading input"):

```
if (*(0x82D587B4) == 0) return;                    // app/game singleton not created yet
if (this+64 != 0) return;                          // pad device disabled
if (this+68 == 0) this->vt[0x30]();                // optional re-init
*(u32*)(this+24)  = *(u32*)(this+8);               // previous = current
*(u32*)(this+28)  = *(u32*)(this+12);
*(u32*)(this+32)  = *(u32*)(this+16);
*(u32*)(this+36)  = *(u32*)(this+20);
XamInputGetState(this+72 /*user*/, 1, this+8);     // current state
this+88 = 0;
if (memcmp(this+12, this+28, 8) != 0 && *(u16*)(this+12) != 0)
    input_mgr[2060] = this+72;                    // "last active user", for button glyphs
```

Verified guard sequence (`0x8290B738`..`0x8290B760`): `lis 11,0x82D6` + `lwz 11,-30796(11)`
(→ `0x82D587B4`), `cmplwi`/`bt EQ` → epilogue when that global is **0**; then `lwz 11,64(this)` /
`cmpwi` / `bf EQ` → epilogue when `this+64 != 0`. So the poll silently produces no input whenever
the app object does not exist yet or the pad device is flagged off.

Layout of the pad block is the standard `X_INPUT_STATE`: `+8` packet, `+12` buttons (u16),
`+14` triggers, `+16` thumbLX/LY… so `this+8` is a 16-byte state copied to `this+24`.

### 7.3 The input manager singleton

`*(0x82F51388)` is the process-wide input manager (every UI/menu input query goes through it).
Observed fields:

| Offset | Type | Meaning |
| --- | --- | --- |
| `+0x04` | ptr | MoviePlayer (skip UI input while playing) |
| `+0x7FE` (2046) | u8 | **input-suppressed flag** (`0` normal, `1` swallowed) |
| `+0x808` (2056) | i32 | active user index |
| `+0x80C` (2060) | i32 | last active user (glyph source) |
| `+0x810` (2064) + `4*i` | ptr | `input_device*` per user |

Writers of `+0x7FE`:

| Function | Meaning |
| --- | --- |
| `0x8273FA38` | `ClearInputSuppress()` (store 0) |
| `0x8273FA50` | `SetInputSuppress()` (store 1) |

Callers (observed):

- `0x825E3B48/0x825E3B60` — `UIFrontEnd` update: keeps suppression in sync with playback state.
- `0x8263C540/0x8263C548` — main-menu sub-page 6 exit (extras): clear when leaving, set when
  entering.
- `0x826D8334/0x826D833C` — another transition path.
- `0x8290B050` — input-device init/shutdown (sets suppression while (re)initialising, then calls
  `XamInputGetState` variant `0x82B15AF0` with `flags = 0x2000`).

Reading `+0x7FE` gates a lot of UI logic (e.g. `0x825E3A54`, `0x8263C3DC`, `0x825E3B3C`) and is the
first thing to check when "the menu is drawn but ignores input".

### 7.4 What this means for the port's injected pad

The port's `TouchInputDriver` implements `rex::hid::IInputDriver::GetDeviceState` and the SDK's XAM
layer composes `X_INPUT_STATE`, so injected pills arrive through exactly this `0x8290B728` poll.
That means:

1. A touch tap on "Select" is indistinguishable (inside the guest) from an A press — good.
2. If the guest ignores it, the cause is **not** the injection path. Check, in order:
   `input_mgr+0x7FE` suppression, the MoviePlayer gate `movie+4 == 1`, the UI-flow byte
   `*(*(*(0x82D587B4)+0x1B8)+4)+0xD6`, and finally the port-side `ControlState::ReadAt` modal early
   return (`src/touch/state.cpp:872`).
3. Do **not** write `input_mgr+0x7FE` from the port to "force" menus to work; that flag is also used
   by the curtain transition, and clearing it during the SENSE curtain will change the script
   timing. Read it for diagnostics only.

---

## 8. Button glyphs, prompt strings, and the mapping gap

The UI string pool at `0x82045xxx` names every prompt glyph the game can draw:

```
ui_button_xe_a / _b / _x / _y / _lb / _rb / _lt / _rt / _dpad / _leftstick / _rightstick
ui_button_ok / ui_button_cancel / ui_button_up / ui_button_down / ui_button_deny
ui_button_arrow / _quarter / _half / _full
ui_shell_controller_dpad_text_xe / ui_shell_controller_rs_text_xe
ui_hud_controller_map_{top,bottom,left,right}_label_text
ui_shell_options_controller_xe, ui_shell_options_controller (panel names)
```

These are consumed by `IGO3DButtonTips` (`0x82045644`, own slot `+0x0C 0x82635848`),
`IGO3DFaceButtonWidget`/`...System`, and `IGO3DControllerMapWidget`. Glyph selection is driven by
`input_mgr+2060` (last active user) plus the prompt's action id, not by the raw pad.

**Still open (do not guess):** the logical-action → XInput-mask table. It is **not** in the strings
(`game_shared.ini` in `game/` only has `[SKU] AVAILABLE_LANGUAGES`; the guest looks for
`gamepad_shared.ini` by name at `0x82075BE4` but the port ships no such file). Candidates:
`0x8290AAE8`'s jump table at `0x82D0AB18`, and the action ids used by the animation/attack names
(`light_melee_button_begin`, …). Recorded as an open question in `docs/COORDINATION.md`.

---

## 9. Ranked hook points for the port (all guest addresses)

| Rank | Address | Why |
| --- | --- | --- |
| 1 | `0x825F1B48` | single container input dispatch; catches every menu list press once, sees the selected child |
| 2 | `0x8263C208` | main-menu confirm; the port already hooks it — keep it, it is the only place sub-page 7 exists |
| 3 | `0x825E49E0` / `0x825E4AC0` | MoveUp/MoveDown incl. clamp and repeat timer |
| 4 | `0x8263C600` | OnBack; clears sub-pages 3/6, resets timer |
| 5 | `0x82637ED0` | menu rebuild; the correct place to re-inject the OPTIONS row after any refresh |
| 6 | `0x8290B728` | pad poll; sees the exact `X_INPUT_STATE` the guest consumes (read-only diagnostics) |
| 7 | `0x8273FA38` / `0x8273FA50` | input-suppression toggles; trace calls to find which state swallows input |

Do **not** hook `0x8264A498` (empty stub), `0x825CDA08`/`0x825CDA10` (intentional no-ops), or any
`0x82C1xxxx` value (RTTI/strings, not code).

---

## 10. Open questions (for agent-B / next unit)

1. Logical action → XInput mask table (see §8). Needed only if the port wants to expose remapping.
2. Which sub-page id corresponds to which visible row label; resolve by stepping `0x8263C208` with
   the string table at runtime (row names are string ids, not ASCII). **Partial answer 2026-12-09:**
   the label table itself is now extracted — `docs/RE_LANG_STRINGS.md` + `docs/re_lang_english.tsv`
   (5050 ordered strings from `GLOBALTEXT_ENGLISH.XEPACK` type 5). The shipped `.LANG` carries a
   **zeroed 5050×4 id table** at `+0x30`, i.e. ids are resolved at load time; the remaining unknown is
   only the mapping rule the loader uses to fill that table (likely "index = load order").
3. `input_mgr+0x7FE` during the SENSE curtain: does the curtain set it before showing? If yes, the
   port must ensure its own "back" path clears it via `0x8273FA38` rather than writing the byte.
4. `*(0x82D587B4)+0x1B8` (the `OptionWrapper*`) is null-checked in both the confirm path
   (`0x8263C264`) and the wrapper `0x825E4BC8` (`0x825E4C04`); a **null** wrapper *skips* the
   interaction gate (confirm proceeds), while a non-null wrapper whose `*(wrapper+4)+0xD6` byte is 0
   silently drops every confirm. So log the wrapper, `*(wrapper+4)` and that byte; the failure mode
   is "wrapper present but byte 0", not "wrapper missing".
5. Exact semantics of `xenon_input_device+64/+68/+72` (device index vs enabled flag vs user index).

Cross-check with the other agent before implementing anything from §7.3/§8: those are the two areas
where a wrong write can regress the Sense fix.

---

## 11. The native Options menu (UI-2, implemented)

The port does **not** re-implement the guest's Options pages. It replaces them with one overlay menu
drawn by ImGui above the guest frame, and it is the only UI the port owns. This section records how
the menu is wired so the next unit does not re-derive it.

**Files.** `src/touch/overlay.cpp` (`TouchOverlay::DrawOptionsHub` + one `Draw*Section` per page),
`src/touch/overlay.h` (`MenuSection`, `MenuFocus`, menu state), `src/touch/state.cpp`
(`ReadUiNavPad`, `SetOptionsNavActive`, `SetUiBlockerRect`, `PulseButton`).

**Two ways in, one menu — and Start belongs to the game.**

| Entry | Test | Where it comes from |
| --- | --- | --- |
| In game: move onto the pause menu's OPTIONS tab | `snapshot.pause_visible_byte` + `pause_active_tab == kPauseOptionsTabIndex`, **edge only** | `PauseRoot+0x10..0x14` tabs, `+0x30` shown, `+0x34` tab index (see §5) |
| In game: Y while the pause menu is up | one-frame rising edge on `kY` | the pause menu has no Y action, so it is a free button there |
| Main menu: the OPTIONS row | `wos::hooks::IsMainMenuOptionsOpen()` | `UIMainMenu::confirm 0x8263C208` was hooked; sub-page stored at `UIMainMenu+0x1A8` |

There is **no floating gear button** in gameplay any more: every touch control is hidden outside
gameplay, so a settings shortcut pinned over the HUD only competed with the title's own prompts. The
pause menu and the main menu are the two entries, exactly as on the console.

The port menu has an **explicit open flag** (`TouchOverlay::options_open_`). Before UI-3 the menu
opened whenever `PauseRoot+0x34 == 2`, which meant pressing Start never showed the game's own pause
menu — the port menu replaced it. Now Start always reaches the guest: the flag is only raised when
the player *moves onto* the OPTIONS tab (the tab changes to 2 while the pause menu was already up),
when they press Y there, or from the main menu row. The flag drops as soon as the pause menu and main
menu are both closed, so closing the game's pause menu closes ours too, and it survives a one-frame
drop of the guest's own flags (`options_last_seen_ms_`, 400 ms) so rebuilding the pause page cannot
flash the artwork behind the menu.

**The look is the shipped UI.** `src/wos/ui_assets.{h,cpp}` decodes the game's own textures and bitmap
font out of `game/packs/GAME.XEPACK` (`wos/asset_pack`, see `docs/RE_PACK_FORMAT.md` §13) and
registers them as ImGui user textures. Nothing is drawn with the Android system font any more:
`TouchOverlay`'s helpers (`MenuText`, `MenuNote`, `MenuParagraph`) draw every string per-glyph from
the `i_positec` atlas, with `ImGui`'s text path kept only as a fallback for an unreadable pack.

| Element | Source |
| --- | --- |
| Banner | `ui_hud_pattern_hive` tiled over `spiderbg`, then darkened towards the edges |
| Wordmark (left) / character art (right) | `ui_shell_legal_title_en` / `ui_shell_loading_murals` |
| Banner rule | solid `ui_shell_red` (191,32,0) plus a 1 px white hairline |
| Sidebar | `ui_shell_panel_black_opa` with a dark vertical gradient, 1 px frame |
| Selected row | `ui_shell_white_opa` lifted to white, `MenuPx(4)` red accent bar, black ink |
| Selected sidebar item | crimson wash that falls off to the right + the same red edge rule, white label |
| Selector boxes | `ui_shell_panel_black_opa` + hairline border, `<` `>` arrows in the font |
| Scrollbar | charcoal track, muted crimson thumb, full `ui_shell_red` while dragged |
| Legend bar | real 360 glyphs cropped from `ui_buttons_flat_1..4` (d-pad, A, B, LB), switching to words when the last input was a tap/drag |
| `BACK` chip | bottom-bar hit target, one finger wide, right of the section counter |

**Sharp text at panel resolution.** The overlay draws in the host's logical space, which the presenter
projects onto the swapchain: on a 2712-pixel-wide phone one ImGui unit is three device pixels, so a run
drawn at the default 15.5 units lands 46.5 pixels tall. The `i_positec` atlas is 42 pixels (its em is
`baseline - top`), so drawing it at that size magnified every stem and interpolated every edge.

`TouchOverlay::DrawOptionsHub` therefore measures `window.width_px / io.DisplaySize.x` once per frame
and hands it to `ui::Skin::SetPixelRatio`. `MenuBase()` = `min(ImGui font size, Skin::CrispSize())`,
where `CrispSize()` is one em in logical units (14 on this panel), and every helper clamps through
`MenuFit()`. Glyphs are snapped to whole device pixels before the quad is emitted, so nothing is ever
magnified; text below one em is minified, which the linear sampler handles cleanly. Rules and accents
go through `MenuPx(device_pixels)` (`1/ratio` units) instead of counting logical units, which is why a
hairline is a hairline rather than nine pixels. Art is capped the same way: the 512x128 wordmark is
never drawn taller than 128 device pixels, and the backdrop/mural keep their aspect.

Because one em is the ceiling, hierarchy comes from colour and case rather than from size: headings
are uppercase white, rows are 0.94 em, notes and paragraphs 0.84 em, all derived from `MenuBase()`.
The FPS/resolution readout is gone from the menu: `DrawFpsHud` is not called while it is up.


The menu is a full-screen modal: the sidebar lists GAME, SAVES, DISPLAY, GRAPHICS, AUDIO, CONTROLS,
TWEAKS, MODS, EXIT (`MenuSection`, `kCount = 9`), the right pane carries the section title, the
crimson underline, the scrollable rows and the CLOSE row, and the bottom bar repeats
`ARROWS NAVIGATE / ENTER SELECT / (B) BACK / (LB/RB) SECTION` plus the tappable `BACK` chip.

Three sections were removed rather than filled with placeholders: `PLAY` duplicated `GAME`'s close
and save-and-close pair, `ACHIEVEMENTS` had no artwork to show (no per-achievement icons exist in
`GAME.XEPACK`, and the runtime catalog was never bound, so it always rendered empty), and `CHEATS`
never had a guest write to call its own. The working assists moved into `GAME` under `ASSISTS`:
`EASY WEB SWINGING` (`OptionsStruct+0x6B`) and `AUTO-SPRINT ON STICK RIM` (`touch.auto_sprint`).

**Navigation model.** `PollOptionsNav` builds one mask from the loose gamepad, the touch nav pad and
the keyboard, with a 340 ms first repeat and a 115 ms tail, then reports `delta_x/delta_y`,
`tab_delta` (LB/RB **and** LT/RT), `confirm` (A/Enter) and `back` (B/Escape). Focus starts on the
sidebar: up/down changes the section, A drops into the pane, left/right steps the focused row's
value, B returns to the sidebar and a second B closes. While the menu is up the overlay calls
`SetOptionsNavActive(true, true)`, which makes `ControlState::Read` return zero for the guest, so the
pause menu behind never sees the same press. Every row is also an `InvisibleButton`, so touch works
with no separate code path.

**Rows are real data only.** Nothing in the menu is a placeholder:

| Section | Source |
| --- | --- |
| GAME | `CLOSE OPTIONS MENU`, `ReadGuestVibration` (`input_mgr+0x7FE`), `ReadGuestGamma` (`OptionsStruct+0x6C`), `ReadGuestEasySwinging` (`OptionsStruct+0x6B`), `touch.auto_sprint` |
| SAVES | filesystem scan of `REX_PATHS().user_root` for `save*` files (size + mtime), rescan button |
| DISPLAY | `wos.aspect_mode` + `SyncAspectSettings`, `wos.fmv_fill`, `wos.fps_overlay`, `gpu.resolution_scale_x/y`, `ui.video_mode_refresh_rate` |
| GRAPHICS | `wos.perf_preset` (writes the group below), `gpu.xenos.native_2x_msaa`, `gpu.xenos.swap_post_effect`, `gpu.anisotropic_override`, `gpu.xenos.gamma_render_target_as_unorm16`, `gpu.vsync`, `gpu.vulkan.allow_present_mode_mailbox`, `gpu.frame_limit`, `gpu.xenos.async_shader_compilation`, `gpu.xenos.occlusion_query_enable`, `gpu.xenos.clear_memory_page_state`, `gpu.xenos.present_dither` |
| AUDIO | `apu.mute`, `apu.gain`, `apu.mute_unfocused`, `apu.peak_limit`, `apu.center`, `apu.surround`, `apu.lfe`, `apu.force_stereo` |
| CONTROLS | `touch.*` (overlay, opacity, scale, deadzone, camera sensitivity, layout/editor), `hid.left_stick_deadzone`, `hid.right_stick_deadzone` |
| TWEAKS | `gpu.xenos.vblank_rate`, `wos.developer_diagnostics`, and — only while that switch is on — the guest snapshot (UI mode, front-end/load state, curtain flags, load mask, busy nodes, movie) and `REX_PATHS().cache_root` |
| MODS | directory listing of `<config_file dir>/mods` |
| EXIT | `rex::app::RequestRestart()`, `rex::app::RequestShutdown(0)`, each armed by a second press within 4 s |

Every section that writes a setting also carries `SAVE SETTINGS TO CONFIG`; closing the menu calls
`SaveAllSettingsToConfig()` unconditionally.

**Handing the screen back in game.** The guest's own pause menu never went away: our menu is drawn on
top of it, so closing it is just `options_open_ = false`. No Back pulse is generated, because one
would also step the guest's pause menu back a page (and, from the root page, close it entirely).
`swallow_until_release_` keeps `SetOptionsNavActive(true, true)` in force until the B/Back press that
closed the menu is released, so the guest never sees that press either. The main-menu case calls
`CloseMainMenuOptions()`, which writes the sub-page back to 0.

The overlay is *not* hidden behind a timer any more: there is no `menu_hidden_` state to fall out of
sync with the guest. `IsInOptionsMenu()` (the pause tab test) is now only an input signal, so it can
stay true for as long as the guest page does without dragging the port menu back on screen.

**Values that need a relaunch** are flagged in code (`restart_needed_`) and the underlying settings
declare it themselves: `kRequiresRestart` on `gpu.resolution_scale_x/y`, `ui.video_mode_*`,
`gpu.xenos.swap_post_effect`; `kInitOnly` on `apu.force_stereo`. Writing them live is still safe —
the registry keeps the value and reports restart-pending.

**Validating on device (needs a real run).** The menu needs no guest write to show, so the checks are
all observation:

1. Pause menu → `OPTIONS` tab: the port menu must cover the guest page and the log must show no
   `wos: could not set …` lines while stepping rows. A warning here means a wrong setting key.
2. D-pad moves the sidebar; `A` enters the pane; left/right steps the focused value; `B` returns to
   the sidebar and a second `B` hands the screen back (the guest's `PauseRoot+0x34` leaves
   `kPauseOptionsTabIndex`). LB/RB and LT/RT cycle sections.
3. Main menu → `OPTIONS` row: the same menu opens, and `CLOSE` writes `UIMainMenu+0x1A8` back to 0
   without pulsing Back, so the main menu reappears on the same row.
4. `GAME → CLOSE OPTIONS MENU` and the bottom-bar `BACK` chip are the touch paths out; the guest
   pause menu must still be on its OPTIONS tab afterwards, with no artwork flash and no reopen loop.
5. `SAVES` must list the real `save_data_*` files under `REX_PATHS().user_root`, with an mtime that
   matches the date the game shows for the same file (`M/D/YYYY HH:MM`, converted through
   `std::chrono::clock_cast` rather than a guessed file-clock epoch).
6. `TWEAKS` must show only `XENOS VBLANK RATE` and `DEVELOPER DIAGNOSTICS` until the switch is turned
   on; no raw paths, guest state or byte flags may appear on a fresh install.
7. `EXIT → QUIT TO ANDROID` needs a second press within 4 s; a single press only arms it.

**Known gap: the pause entry is the OPTIONS tab, not an extra row in the guest list.** The pause
page's rows are not built in `default.xex`: the labels (`VIDEO OPTIONS`, `AUDIO OPTIONS`,
`STORAGE DEVICE`, string ids 393/449/3282 in `docs/re_lang_english.tsv`) live in the pack's scrapbook
layout, and no immediate table in the executable references them, so the row list cannot be appended
to the way `UIMainMenu`'s is (`menu_options_hooks.cpp`, proven). Adding a `SYSTEM OPTIONS` row at the
pack level would mean rewriting an `IGO3DScrapbook` page blob; until that is decoded, moving onto the
pause `OPTIONS` tab or pressing `Y` there is the entry, and it lands on the same menu.
