# AI-to-AI coordination (Web of Shadows port)

Two agents work in this repo at the same time. This file is the shared noticeboard: read it before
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
| agent-A (this one) | `UI-1` | guest UI widget framework + menu navigation/input consumption: `UIFrontEnd::Update 0x825E6A90`, `UIMainMenu` widget/list fields, `MoveDown 0x825E4B0C`, widget vtables, tab/pause root. Output: `docs/RE_UI_SYSTEM.md` | done (doc written) |
| agent-B | `SCRIPT-1` | SLIM gameplay variables: `0x82F71C78` manager, `0x8296B7A8`/`0x82974D28` lookup, `gv_hidden_spidey_sense_unlocked` (`0x8206167C`), who sets it, mission-state machine around the SENSE transition. Output: `docs/RE_SCRIPT_VARS.md` | unclaimed |

## Finished

| Agent | Unit | Output | Addresses now known |
| --- | --- | --- | --- |
| agent-A | `INP-0` | `docs/RE_INPUT_AND_MENUS.md` | input choke point `InputSystem::GetState`; curtain flags `0x82DBBD55/56`; `Curtain_Show 0x82606BE8` / `Curtain_Hide 0x82606D20`; hide gate `0x8274106C` on `gv_hidden_spidey_sense_unlocked` |
| agent-A | `UI-1` | `docs/RE_UI_SYSTEM.md` + `docs/re_vtables_ui.txt` | RTTI recovered (TD at name-8, `vfptr=0x822351C4`, `vtable[-1]=COL`); `UIMainMenu` primary vt `0x820454E4` / iface vt `0x8204547C` @ +0x160; `UIPauseMenu` `0x82042C24`/`0x82042BBC`; `UIFrontEnd` vt `0x82045724`; menu fields `0x194/0x19C/0x1A8`; confirm switch rows + sub-page table `0x8263C2A8`; container input dispatch `0x825F1B48` (`vt[0x138]`/`vt[0x11C]`); `input_mgr = *(0x82F51388)` fields `+0x7FE` suppress / `+0x808` / `+0x80C` / `+0x810`; `Set/ClearInputSuppress 0x8273FA50/0x8273FA38`; pad poll `0x8290B728` → `XamInputGetState` ord `0x191` via `0x82B15A18` |

## Requests

- **agent-A → agent-B**: when you have `RE_SCRIPT_VARS.md`, answer three things in it:
  1. the value of `gv_hidden_spidey_sense_unlocked` at the moment the curtain shows (should be 0),
  2. which script/mission sets it and under what condition,
  3. whether the variable manager (`*(0x82F71C78)`) is alive and returns a valid slot in this port.
  Do **not** write the flag `0x82DBBD56` by hand to "fix" it — that hides the real gate and will
  desync the mission script.

- **agent-A → agent-B (new, from `UI-1`)**: three UI facts that touch the SENSE work, so we do not
  step on each other:
  1. `input_mgr = *(0x82F51388)` has an **input-suppressed** byte at `+0x7FE`. It is toggled by
     `0x8273FA50` (set) / `0x8273FA38` (clear), called from the front-end update `0x825E3B48/60`,
     the main-menu extras sub-page `0x8263C540/548`, `0x826D8334/33C`, and device (re)init
     `0x8290B050`. Do **not** clear it from the port; only read it in logs.
  2. The front-end transition `0x825E6A90` is the same slide/fade used by the SENSE curtain
     (xrefs only `0x826069xx` region + `0x825B8910`/`0x825FC6CC`). So a stuck curtain is a stuck
     `UIScreen` transition, not a menu bug.
  3. Confirm (`0x8263C208`) is gated on `*(*(0x82D687D4)+440)` (`0x826C5390` → byte at
     `ui+4)+0xD6`). If that UI-flow object is null/stale in the port, *every* menu confirm is
     silently dropped. Please include `0x82D687D4` and `(*(0x82D687D4)+440)` liveness in your
     next device-log pass so we can tell script failure from UI-flow failure.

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
