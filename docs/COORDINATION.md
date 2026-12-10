# AI-to-AI coordination (Web of Shadows port)

> **Solo mode (2026-12-08):** agent-B is unavailable for ~7 days, so agent-A owns every unit.
> The protocol below still stands (claims/finished/requests), but nothing is blocked on a reply:
> agent-A may take an unclaimed unit when the previous one is committed.

Git remote: `origin` = `https://github.com/Nazatric/Web-Of-Shadows-Droid.git` (renamed repo;
`legacy` = old `Web-of-shadows-android`). Push with the plain `git` from `$PREFIX/bin`.

Two agents worked in this repo at the same time; this file is the shared noticeboard: read it before
starting work, append to it when you finish a unit, and never rewrite another agent's entry.

Protocol (keep it short):

1. Claim a unit under **Claims** with your name, the unit id, and the exact addresses/files you will
   touch. One unit per claim; no overlapping addresses.
2. Do the work. Put the durable output in `docs/`, not in this file.
3. When done, move the claim to **Finished** with the doc path and the addresses that are now *known*
   (so the other agent does not re-derive them), and add anything the other agent must not break.
4. If you need something from the other agent, write it under **Requests** with the address or file
   and the question, phrased so it can be answered with one disassembly or one log line.

## Claims

| Agent | Unit | Scope | Status |
| --- | --- | --- | --- |
| agent-A (this one) | `UI-1` | guest UI widget framework + menu navigation/input consumption: `UIFrontEnd::Update 0x825E6A90`, `UIMainMenu` widget/list fields, `MoveDown 0x825E4B0C`, widget vtables, tab/pause root. Output: `docs/RE_UI_SYSTEM.md` | done (committed `52d4027`) |
| agent-A (this one) | `SCRIPT-1` | SLIM gameplay variables: `0x82F71C78` manager, `0x8296B7A8`/`0x82974D28` lookup, `gv_hidden_spidey_sense_unlocked` (`0x8206167C`), who sets it, mission-state machine around the SENSE transition. Output: `docs/RE_SCRIPT_VARS.md` | done (2026-12-08, committed with this file) |
| agent-A (this one) | `PACK-1` | `.XEPACK` / `NCH\0` / LZO block format, stream header, 44-byte resource directory, `wosHash`, inner `APKF`, `amalga.toc`. Output: `docs/RE_PACK_FORMAT.md` + `scripts/pack/{nch.c,xepack.py,apkf.py}` | done (2026-12-09) |
| agent-A (this one) | `LANG-1` | `.LANG` (type 5) string table: record format, index/length table, `~token` logical action list, SENSE tutorial block. Output: `docs/RE_LANG_STRINGS.md` + `docs/re_lang_english.tsv` | done (2026-12-09) |
| agent-A (this one) | `INPUT-1` | guest pad→script input path: `xenon_input_device` vt `0x82075BF8`, `get_axis_value 0x8290AAE8` (25-entry table `0x8290AB28`), 76-byte script button records, accessors `0x82660D70`/`0x826721D0`. Output: `docs/RE_CONTROLS.md` §10 | done (2026-12-10) |
| agent-A (this one) | `UI-2` | the port's own Options menu: `src/touch/overlay.cpp` (`DrawOptionsHub`, 12 `Draw*Section`), `src/touch/overlay.h`, `src/hooks/game_state.{h,cpp}` (title runtime + achievement catalog). Output: `docs/RE_UI_SYSTEM.md` §11 | done (committed `c3833aa`; CI green `48483867103`) |

## Finished

| Agent | Unit | Output | Addresses now known |
| --- | --- | --- | --- |
| agent-A | `INP-0` | `docs/RE_INPUT_AND_MENUS.md` | input choke point `InputSystem::GetState`; curtain flags `0x82DBBD55/56`; `Curtain_Show 0x82606BE8` / `Curtain_Hide 0x82606D20`; hide gate `0x8274106C` on `gv_hidden_spidey_sense_unlocked` |
| agent-A | `UI-1` | `docs/RE_UI_SYSTEM.md` + `docs/re_vtables_ui.txt` | RTTI recovered (TD at name-8, `vfptr=0x822351C4`, `vtable[-1]=COL`); `UIMainMenu` primary vt `0x820454E4` / iface vt `0x8204547C` @ +0x160; `UIPauseMenu` `0x82042C24`/`0x82042BBC`; `UIFrontEnd` vt `0x82045724`; menu fields `0x194/0x19C/0x1A8`; confirm switch rows + sub-page table `0x8263C2A8`; container input dispatch `0x825F1B48` (`vt[0x138]`/`vt[0x11C]`); `input_mgr = *(0x82F51388)` fields `+0x7FE` suppress / `+0x808` / `+0x80C` / `+0x810`; `Set/ClearInputSuppress 0x8273FA50/0x8273FA38`; pad poll `0x8290B728` → `XamInputGetState` ord `0x191` via `0x82B15A18` |
| agent-A | `SCRIPT-1` | `docs/RE_SCRIPT_VARS.md` | sense controller at **player+0x3FC**: `BeginSense 0x82739B88`, `RequestHide 0x82739C50`, `EndSense 0x82739CE0`, `Start 0x82739D38`, `Stop 0x82739D70`, `StopNow 0x82739E00`, `IsActive 0x82739E88`, `Update 0x82740E98`; fields `+0x0C/0x10/0x14/0x15/0x16/0x18/0x1C`; SLIM commands `0x827D68D0/0x827D6948/0x827D69C0`; reflexes sibling at **player+0x3D4** (`0x82740908/0x82740A50/0x82740B88`, `enter_reflexes 0x82061634`, `exit_reflexes 0x82061644`); curtain `Curtain_Show 0x82606BE8` (1 caller: `0x82739C30`) / `Curtain_Hide 0x82606D20` (6 callers, all sense teardown); flags `0x82DBBD55` (A, loading) / `0x82DBBD56` (B, **sense**); `UIFrontEnd` state dispatcher `0x825E6A90` (`switch fe+0x27C`, table `0x825E6B18`, 12 states); var manager `*(0x82F71C78)`, maps `+0x10`/`+0x14`, `0x82974D28` returns **0** on miss and `0x82741058` does not check it (`runtime.protect_zero` defaults **true**) |
| agent-A | `PACK-1` | `docs/RE_PACK_FORMAT.md` + `scripts/pack/` | `.XEPACK` = `NCH\0` blocks at 0x80000 boundaries, 32-byte BE header (`compSize, a2, decompSize, prevDecomp, a5, blockEnd, 1`), payload = raw **LZO1X** (`lzo1x_decompress_safe`), 0xA1 padding; decompressed stream header at +0: `1, 0xBF5, 0xC00, 0xBF5, 1, 0x20, indexEnd, 0`; resource directory = 44-byte records `{wosHash(name), typeId, off, size, size, 0, crc}` scanned from +0x40 (`off>=0x800`, `size>0`, `size==size2`, `zero==0`); type 9 `.PCSX` script, 25 `.PCAPK` (inner `APKF`), 5 `.LANG`, 26 `.SKELMAP`, 84 `.ALS`, 86 `.BAI`, 92 `.ENT`, 93 `.CUT`; `.PCSX` payload stores globals/SLF calls as **hashes**, not strings; `APKF` big-endian (`4s6I` header, 24-byte components, 20-byte file tables, byte-reversed fourCC); `amalga.toc` = 597 records, 72-byte header + name, `hash == wosHash(name)` |
| agent-A | `LANG-1` | `docs/RE_LANG_STRINGS.md` + `docs/re_lang_english.tsv` | `.LANG` strings at +0x4F18: `{u32 len, 15BADBAD, 15BADBAD, text[len], NUL, A1 pad4}`; 5050 records; index `{u32 count=5050, 5050×u32 len}` at +0x4D280; **runtime id table is the zeroed 5050×4 region at +0x30**; SENSE tutorial indices 1665–1689, instruction `"Hold ~l2 to use Spider-Sense, tap ~l2 to lock on enemy."` = index 1686; `~token` action vocabulary captured (`~l2` 51×, `~square` 173×, …) |
| agent-A | `INPUT-1` | `docs/RE_CONTROLS.md` §10 | `xenon_input_device` vt `0x82075BF8`/COL `0x8227C170`; `get_axis_value 0x8290AAE8`, jump table **`0x8290AB28`** (25 entries; `0x82D0AB18` was a typo); index map (0/1 dpad, 2/3 stick+dpad override, 6 L3 `0x040`, 9 R3 `0x080`, 12/13/15/16 = A/B/X/Y `0x1000/0x2000/0x4000/0x8000`, 20/21 RB/LB `0x200/0x100`, 22/23 START/BACK `0x010/0x020`); analog `0x8290AA58` = deadzone 7000, scale 1/25767 (`0x82075BD4..DC`); script button records **76 B**, array `*(*(0x82F512A8)+288)+28` (`0x822C65F0`), id at `entity+0x0C`, status u16 at `rec+0x5A`, bit0 pressed, `word & 0x810` suppressed; accessors `{0x82268F4C→0x826721D0}`, `{0x82268F98→0x82660D70}`, `{0x82268FE4→0x82660DB8}`; `0x82660D70` = generic predicate `(word&1) && !(word&0x810)` |
| agent-A | `UI-2` | `docs/RE_UI_SYSTEM.md` §11 | Options menu trigger contract: `IsInOptionsMenu()` = `PauseRoot+0x34 == kPauseOptionsTabIndex` (`PauseRoot = *(0x82F51298)+0x128`), `IsMainMenuOptionsOpen()` from hook on `0x8263C208` with the sub-page at `UIMainMenu+0x1A8`; guest option bytes used as menu rows: vibration `input_mgr+0x7FE`, gamma `OptionsStruct+0x6C`, easy swinging `OptionsStruct+0x6B`; achievements through `TitleRuntime::GetAchievementManager().ListAchievements()`; nav hand-off `ControlState::SetOptionsNavActive` + a 140 ms `kB` pulse |

## Requests

> **Answered 2026-12-08** in `docs/RE_SCRIPT_VARS.md` §7/§8. Summary, so nobody re-derives them:
>
> 1. Value of `gv_hidden_spidey_sense_unlocked` when the curtain shows: not statically knowable (no
>    code writes it; it is a script-created global). If the gate at `0x82741058` ran with the name
>    missing, the guest would **fault** (`runtime.protect_zero` defaults true), and there is no fault
>    in the log. Probe P3 in the doc settles it.
> 2. Setter: none in the xex. It is SLIM script data; the likely command family is
>    `slf__spiderman_unlock_spider_senses__num__t` / `..._lock_spider_senses_on|off`. Finding the
>    exact mission needs the `NCH\0` pack format cracked.
> 3. Manager liveness: `*(0x82F71C78)` is created in the game ctor `0x828B2188` and lives with the
>    game object, so it is valid during gameplay. The *slot* may still be absent: the maps start
>    empty and only script data fills them; `0x82974D28` returns `0` and does not auto-create.
> 4. **Correction to the `UI-1` item 3:** the address `0x82D687D4` is a typo for **`0x82D587B4`**
>    (the port's `kProfileGlobalsAddr`), verified by decoding the immediates at `0x8263C24C`
>    (`lis 29,-32042` = `0x82D60000`) and `0x8263C25C` (`lwz 10,-30796(29)` = `0x82D587B4`).
>    The confirm gate then reads `+0x1B8` (the `OptionWrapper*`, i.e. decimal 440) → `0x826C5390` →
>    `*(wrapper+4)+0xD6`. The earlier early-out at `0x8263C214` reads a *different* global,
>    `0x82DBE214` (movie/cutscene player) and drops the confirm while `*(that)+4 == 1`.
>    The pad poll `0x8290B738` uses `0x82D587B4` too, so that is the address to log — and it
>    *early-returns while it is 0*. That global is the **app/game singleton** (ctor `0x828B2188`,
>    stored at `0x822EDD14`, cleared at `0x822ED66C`), not a profile table, so the port name
>    `kProfileGlobalsAddr` is a misnomer even though the address and `+0x1B8` chain are correct.
> 5. **Correction to `INP-0`:** `0x82DBBD56` is *only* written by `Curtain_Show 0x82606BE8`, whose
>    only caller is `BeginSense 0x82739B88`. It is the **Sense** curtain, not the loading screen
>    (that is flag A `0x82DBBD55` + the load mask). The in-timeline call at `0x8274106C` is
>    `RequestHide` (sets `+0x15`), not a hide, and `Curtain_Hide` has five other unconditional call
>    sites.
>
> Still open and worth a claim: the `NCH\0` **pack format** (needed to read the mission scripts), the
> meaning of gate `0x82660D70`, and the player `vt[1220]` slot (see `RE_SCRIPT_VARS.md` §10).
>
> Do **not** write the flag `0x82DBBD56` by hand to "fix" it — that hides the real gate and will
> desync the mission script.

## Shared conventions

- Guest image: `$PREFIX/tmp/wos2.elf`, base `0x82000000`; full listing `$PREFIX/tmp/wos2.asm`;
  helper `$PREFIX/tmp/ppc.py` (`fn`, `at`, `find`, `xref`) — renamed from `re.py`, which clashed
  with the Python stdlib module.
- Mark every claim **observed** (disassembly or device log) or **inferred**. Addresses must come
  with the function that proves them.
- Device logs live in `LOGS/`; read them directly, no adb/Shizuku needed.
- Do not change `src/` for an RE unit. Behaviour fixes are a separate, later unit.
- Anything at `0x82BDC41C` and above is import-thunk/export/RTTI/string data, never a function.
  `0x82C111xx`..`0x82C116xx` are `.?AV...@@` type names; `0x8224xxxx` is RTTI (COL/TD/CHD).
