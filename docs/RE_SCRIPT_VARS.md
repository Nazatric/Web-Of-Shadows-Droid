# RE: SLIM script variables, the SENSE controller, and the screen curtain

Audience: whoever fixes the SENSE/curtain hang (or continues the RE). Unit `SCRIPT-1` of
`docs/COORDINATION.md`. Guest addresses are flat-image addresses (base `0x82000000`) against
`$PREFIX/tmp/wos2.elf` / `$PREFIX/tmp/wos2.asm` (16 MB image, 135 MB listing). Every claim is marked
**observed** (disassembly / device log) or **inferred**.

---

## 0. TL;DR (this supersedes the "root cause found" wording in `RE_INPUT_AND_MENUS.md`)

1. **`gv_hidden_spidey_sense_unlocked` (`0x8206167C`) has exactly one reader in the whole xex**:
   `0x82741044`–`0x82741060`, inside the *per-frame update of the Spider-Sense controller*
   (`0x82740E98`, state-0 branch). There is **no writer** anywhere in the image (verified by scanning
   the image for the string address, for a second copy of the string, and by `lis/addi` reference
   reconstruction). It is therefore created and set by **SLIM script data** (mission packs), not by
   code. *(observed)*
2. That variable does **not** gate the curtain in general. It gates **one of five** ways to lower it
   (`0x8274106C`), and that path is only reachable from the state-0 timeline. `Curtain_Hide`
   (`0x82606D20`) has five other call sites (`0x82739D2C`, `0x82739DC4`, `0x82739E58`, `0x82740E90`,
   `0x82741130`) that never look at the variable. *(observed)*
3. **`0x82DBBD56` (port: `fe_load_flag_b`) can only be set to 1 by one function in the whole image:
   `Curtain_Show 0x82606BE8`, whose only caller is `BeginSense 0x82739B88`.** It is *not* a loading
   flag. Whatever shows it, the Spider-Sense curtain is up. *(observed)*
4. Device log `LOGS/Spiderman Web Of Shadows_003.log`: at `17:31:00.451` the flag goes `0 → 1`
   (`fe_flags=0/1`) while `world_ready=1`, `busy_nodes=0`, `fe_state=4` and process I/O is flat
   (`io_read+≈35 kB/s`, no asset streaming). It stays `1` until the log ends 25 s later. So the
   **Sense curtain was up and no hide ran**. *(observed)*
5. On top of that, the port classifies curtain-up as `GameUiMode::kLoading`
   (`src/hooks/game_state_model.cpp:54`) and only offers the Continue/Back pills in that mode, so
   **every other touch is discarded** (`touch: pointer down in loading -> nothing`). Whatever the
   guest is waiting for, a touch-only player cannot provide it. *(observed: log + code)*
6. Ranked root cause (details in §7): the guest curtain is not lowered because the **sense stop path
   that the mission script is supposed to drive never runs**; the port's loading classification then
   removes the input that could have advanced the script. The variable is a plausible but *not yet
   proven* cause: it is one of five suppression points, and three of them do not touch it.

Do **not** poke `0x82DBBD56` or the variable from the port. §9 gives the instrumentation that settles
which of the five suppressions actually fired, with one build.

---

## 1. The script-variable manager

*(observed; summaries of `0x8296B6xx`–`0x8296B8xx` and `0x82974Cxx`–`0x82974Dxx`)*

```
*(0x82F71C78)  ->  manager (152 bytes, one per game object)
```

* Allocated in the game constructor `0x828B2188` (`alloc(152)` at `0x828B220C`), constructed by
  `0x8296D318` (`0x828B2228` stores it).
* Layout:

| off | type | meaning |
| --- | --- | --- |
| `+0x10` | map* | **current** variable map (`name -> value`) |
| `+0x14` | map* | **previous** map (survives a frame/level swap) |
| `+0x18` | map* | third map, null in practice |
| `+0x1C..+0x54` | 15 fn ptrs | API vtable written by the ctor |
| `+0x78` | shared-ptr tail | refcounted owner |

* Lookup / mutation API (all take `manager` in `r3`):

| address | purpose | miss behaviour |
| --- | --- | --- |
| `0x8296B7A8` | find in **current** map only (`lwz r3,16(r3); b 0x82974D28`) | returns `0` |
| `0x82974D28` | real map find (string compare at `node+0`) | `li 3,0` at `0x82974D9C` -> returns `0` |
| `0x8296B740` | find in current, then previous; third arg is a `bool*` "was in current" | returns `0` |
| `0x8296B6F0` | clear both maps | – |
| `0x8296B7B0` / `0x8296B7F8` | contains (current / both) | – |
| `0x8296B7E8` / `0x8296B830` | begin iterator | – |
| `0x8296B868` / `0x8296B880` | map helpers used by the above | – |

* A map node is `{key_ptr, value_ptr, ...}`; the **value lives at offset 0 of the returned pointer**.
  Bool variables are read with `lbz 0(r3)`, floats with `lfs 0(r3)`, ints with `lwz 0(r3)`.
* **Null dereference is real**: `0x82974D28` returns 0 on miss and several callers (including the
  SENSE gate) use the result without a check. The rexglue runtime keeps the first 64 KiB unmapped by
  default — `REX_SETTING(bool, protect_zero, true, "The first 64 KiB fault on any access",
  kLockedInGame)` in `rexglue-sdk/include/rex/kernel/runtime_settings.h` (pinned commit `80d48f4`,
  verified locally) and `docs/site/pages/runtime/memory.md` — so a miss faults the guest instead of
  silently reading 0. A *crash* therefore means "variable absent"; a *hang* means "variable present
  and zero" **or** "the gate was never reached". *(observed)+inferred*

### 1.1 Who creates/fills the maps

No code path registers a `gv_*` name. The eighteen `gv_*` strings in the xex are only *lookup keys*:

```
0x8203417c gv_number_steps_taken_literally      0x8206f010 gv_game_clock_timer
0x82052344 gv_real_world_timer                  0x8206f680 gv_upgrades
0x82061654 gv_total_time_spent_in_spider_reflexes 0x8206f68c gv_missions
0x8206167c gv_hidden_spidey_sense_unlocked      0x8206f698 gv_game_day_of_the_week
0x82061bb8..0x82061d50 gv_end_*_narration (8)   0x8206f6b0 gv_game_days
                                                0x82061d88 gv_longest_combo
```

Reference reconstruction over the whole listing gives, for the *sense* users:

| string | code references |
| --- | --- |
| `gv_total_time_spent_in_spider_reflexes` (`0x82061654`) | `0x82740C68` (reflex controller) |
| `gv_hidden_spidey_sense_unlocked` (`0x8206167C`) | `0x82741048` (**only**) |
| `gv_longest_combo` (`0x82061d88`) | `0x8274FF54` |
| `gv_real_world_timer` (`0x82052344`) | `0x826E7590`, `0x828AFA20`, `0x828B3450`, `0x828B3540` |
| `gv_upgrades` / `gv_missions` / `gv_game_*` | **none** |

The "no references at all" entries prove the point: those variables are *not* reached by a name
literal in code, so they must be reached by **index/slot** after the script registers them. The
registration data lives in the mission packs (`game/packs/*.XEPACK`, `NCH\0` container, 596 files);
`gv_hidden_spidey_sense_unlocked` does not appear as plaintext in them and no decompressor has been
found yet. **Unpacking the packs is the only way to answer "which mission sets it" statically.**

*(observed: scans above; unresolved: pack format)*

---

## 2. The SENSE controller (class + state machine)

*(observed: `0x82739B40`..`0x82739E90`, `0x82740E98`..`0x82741134`)*

The controller is a plain sub-object **inside the player object at `+0x3FC`**:

```
script command path: player = *( *( *(0x82F51288) + 0x120 ) + 0x1C )      (0x827D6908..0x827D6928)
                     sense  = player + 1020   (0x3FC)
frame path:          0x828D3070 -> 0x82740B88(this+980)   ; reflex controller  (+0x3D4)
                     0x828D3080 -> 0x82740E98(this+1020)  ; sense  controller  (+0x3FC)
```

Fields:

| off | type | meaning |
| --- | --- | --- |
| `+0x00` | ptr | owning entity (used for `vt[]` calls) |
| `+0x04` | f32 | current fade value |
| `+0x08` | f32 | fade start value |
| `+0x0C` | f32 | **timeline timer** (seconds, `+= dt` each frame in state 0) |
| `+0x10` | i32 | **state**: `0` idle/auto, `1` on (script), `2` stopping |
| `+0x14` | u8 | "showing" (set by `BeginSense`, cleared by every end path) |
| `+0x15` | u8 | "hide requested" (set by `0x82739C50`) |
| `+0x16` | u8 | third flag, always cleared with the other two |
| `+0x18` | f32 | fade duration/target (200.0 in state 1, 0.0 on stop, `elapsed*k` when hot) |
| `+0x1C` | f32 | elapsed sense time (only accumulated in state 0) |

### 2.1 API (all `r3 = sense`)

| address | name | behaviour |
| --- | --- | --- |
| `0x82739B40` | `Reset` | flags `+14/15/16 = 0`, timer `= 0`, **state `= 0`** (also the ctor tail) |
| `0x82739B88` | `BeginSense(bool)` | returns early if `state == 2`. Optional event via entity `vt[228]`, sets `+0x14 = 1`, `+0x04 = +0x08`, `+0x1C = 0`, entity `vt[172](1)`, then **`Curtain_Show(fe, arg)`** (`0x82739C2C`) and `0x82830058()`. |
| `0x82739C50` | `RequestHide(bool)` | returns if `state == 2`; posts an event, sets `+0x15 = 1` (**does not hide**) |
| `0x82739CE0` | `EndSense(r4=1, r5=0)` | returns if `+0x14 == 0`; returns if `state == 1 && r5 != 0`; clears `+14/15/16`, timer `= 0`, **`Curtain_Hide`** (r4 is unused by the body) |
| `0x82739D38` | `Start(bool)` | `BeginSense(bool)` then **state `= 1`** |
| `0x82739D70` | `Stop(bool)` | returns if `+0x14 == 0` **or `state == 1`**; otherwise clears flags/timer, **`Curtain_Hide`**, then **state `= 2`** (bool arg unused) |
| `0x82739E00` | `StopNow(bool)` | if `+0x14 == 0` **or `state == 1`**: only sets **state `= 0`** (no hide); otherwise clears flags/timer, **`Curtain_Hide`**, state `= 0` (bool arg unused) |
| `0x82739E88` | `IsActive()` | `state == 1 \|\| state == 2` (`bclr 4,26` is `bnelr`) |

Only `0x82739E88` has a code caller outside the class (`0x82547384`, a HUD/query site).

### 2.2 SLIM script commands that drive it

These are `slf__*` command implementations (arg block read as `*(*(4)-4)`, a float compared to 0 to
build the bool). **The handler↔name mapping below is now proven 1:1** (see §2.3.1):

| address | command (RTTI) | call |
| --- | --- | --- |
| `0x827D68D0` | `slf__spiderman_lock_spider_senses_on__num__t` | `Start(arg > 0)` |
| `0x827D6948` | `slf__spiderman_lock_spider_senses_off__num__t` | `Stop(arg > 0)` |
| `0x827D69C0` | `slf__spiderman_unlock_spider_senses__num__t` | `StopNow(arg > 0)` |
| `0x82795058` | `slf__spiderman_is_spider_senses_on__t` | returns `1.0f` if flag A (`0x82DBBD55`) is set or `sense+0x14` (showing) != 0, else `0.0f` |

**Critical guard (why script `off` may not work):** `Stop` (`senses_off`) returns immediately when
`state == 1`, and `StopNow` (`unlock_spider_senses`) only sets `state = 0` without hiding when
`state == 1`. Only `EndSense(_, 0)` — external ability teardown, update state-2, or the 60 s
fallback — actually lowers the curtain while `state == 1`. So a mission that calls `senses_on` and
then waits for `senses_off` can leave the curtain up forever if the controller is still in state 1.

Related strings that exist in the image but are **not** referenced by code (so they are data / event
names used by script or by hash lookup): `ACTIVATE_SPIDEY_SENSE 0x82037FD0`,
`SENSES_ENTERED 0x8203805C`, `SENSES_EXITED 0x8203806C`, `HIDDEN_SENSES_ENTERED 0x8203807C`,
`SPIDEY_SENSE_ENABLE 0x8205EB08`, `start_spidersense 0x8203BAF0`, `exit_spidersense 0x8203BB04`,
`SpideySenseTransition 0x820916F4` (an FX name), `SM_SpideySense*` (FX/gameplay names).
`slf__spiderman_unlock_spider_senses__num__t` exists as an RTTI class
(`.?AVslf__spiderman_unlock_spider_senses__num__t` @ `0x82CC5DF8`) and resolves to handler
`0x827D69C0`, which force-clears the curtain (state `= 0`).

### 2.3 Per-frame update `0x82740E98`

Preamble gates (any failure jumps to the teardown at `0x827410EC`):

```
0x82740EB4  entity->vt[296]()            ; nonzero -> teardown
0x82740ED4  0x82520808(entity->[+8]); 0x823A4D98()   ; zero -> teardown
0x82740EF0  entity->vt[388]()            ; nonzero -> teardown
0x82740F10  0x82896F88(*(0x82F51288))    ; zero -> teardown
0x82740F28  entity->[+8]->vt[304]()      ; zero -> teardown
0x82740F4C  switch (+0x10)
```
(verified 2026-12-09: `lis -32011` = `0x82F50000` + `4744` = `0x82F51288`; the earlier
`0x82051288` in this doc was a typo. `entity->[+8]` is a *second* object embedded in the
owner, not the world.)

Teardown (`0x827410EC`): if `state != 1 && +0x14`, clear flags, timer `= 0`, `Curtain_Hide`.

Dispatch (PowerPC: `cmplwi cr6` -> BI 24 = LT, 25 = GT, 26 = EQ):

| state | address | body |
| --- | --- | --- |
| `0` | `0x82740FB8` | **auto timeline** (see below) |
| `1` | `0x82740F90` | if `+0x14 != 0`: `BeginSense(1)`; then `+0x18 = 200.0`. **No hide logic at all.** |
| `2` | `0x82740F64` | if `+0x14 != 0`: `EndSense(1,0)` (which hides); then `+0x18 = 0.0` |
| `>=3` | `0x82741134` | return |

**State 0 (auto timeline), the only place the variable appears:**

```
0x82740FB8  if (0x82660D70(entity->[0x520] + 0x1728, 0) != 0) { timer = 0; goto after; }   ; GATE A
0x82740FD8  if (timer <  0.30 && timer+dt >= 0.30) BeginSense(1);                         ; -> CURTAIN UP
0x82741004  if (!(timer < 1.00 && timer+dt >= 1.00)) goto after;                          ; GATE B
0x82741024  if (entity->vt[1220]() == 0)             goto after;                          ; GATE C
0x82741044  if (gv_hidden_spidey_sense_unlocked == 0) goto after;                         ; GATE D
0x8274106C  RequestHide(1);                                                               ; NOT a hide
after:
0x82741070  timer += dt;
0x8274108C  if (+0x14 == 0) return;
0x82741098  elapsed += dt;
0x827410A8  if (elapsed >= 60.0) { EndSense(1,0); return; }                               ; hides
0x827410C8  if (elapsed >  2.0)  { +0x18 = 200.0; return; }
0x827410D8  +0x18 = elapsed * *(0x820039EC);
```

Constants used above: `0x82061500 = 0.3f`, `0x82001A58 = 1.0f`, `0x82061508 = 200.0f`,
`0x82001A54 = 2.0f`, `0x82061510 = 60.0f` (all read as big-endian f32 from the image).

`0x82660D70` (GATE A) reads a flag word at `+0x4A` of the sub-object
`entity->[0x520] + 0x1728` and returns bit 0 / 0 through a small bit-twiddle; siblings
`0x82660DB8` / `0x82660E00` return floats `+0x24` / `+0x28` of the same object, i.e. it is a
generic "state block" getter. **Its exact meaning is unresolved** and it is the one gate that can
freeze the timeline forever (it resets the timer every frame). Note it only resets `+0x0C`
(the 0.3 s/1.0 s timeline); the elapsed/60 s fallback at `0x82741098` is **not** reset by it.

### 2.3.1 Instruction-level confirmation (2026-12-09, all observed in `wos2.asm`)

PowerPC branch decoding used below: `bt 24/25/26` = LT/GT/EQ of CR6, `bf 24/25/26` = not-LT/GT/EQ.

**GATE A** (`0x82660D70(entity->[0x520]+0x1728, 0)`) returns a bool only for this call shape:

```
0x82660D70  if (arg != 0) goto 0x82660DA8           ; arg==0 is the only tested path here
0x82660D7C  lhz 11, 0x4A(r3)                        ; 16-bit flag word
0x82660D84  rlwinm 10,11,0,20,27 ; rlwinm 10,10,0,27,20   ; r10 = word & 0x0810
0x82660D8C  if (10 != 0) return 0
0x82660D94  rlwinm 11,11,20,31,31                   ; r11 = bit 11 of word
0x82660D98  if (r11 != 0) return 0
0x82660DA8  return (bit0 of the word)
```

so for our call it is exactly `return (word & 0x001) && (word & 0x0810) == 0`, i.e. "**bit 0 set,
bits 4 and 11 clear**" (the second bit-11 test is redundant once `word & 0x810 == 0`). This is a
*generic* state-block flag, not a sense-specific one.

**State-0 constants** are big-endian f32 in `.rdata`; re-read from `wos_decoded2.img`:

| address | value |
| --- | --- |
| `0x82061500` | `0.3f` |
| `0x82001A58` | `1.0f` |
| `0x82061510` | `60.0f` |
| `0x82001A54` | `2.0f` |
| `0x82061508` | `200.0f` |
| `0x820039EC` | `100.0f` |
| `0x82001A5C` | `0.0f` |

**GATE D polarity (important):** `0x82741044` loads `*(0x82F71C78)` and the address
`0x8206167C` (`gv_hidden_spidey_sense_unlocked`), calls `0x8296B7A8`, then
`lbz 9,0(3)` + `cmplwi 9,0` + `bt 26` -> skips `RequestHide`. So

```
if (vt[1220](owner) != 0 && *gv != 0) RequestHide(sense, 1);
```

i.e. the auto-hide **requires the variable to be nonzero**. If the mission never creates that global
(or creates it as 0), the state-0 timeline can only end via the 60 s `EndSense` fallback, and a
controller left in **state 1 has no timeline at all**.

**Who can put the controller in state 1:** only `Start 0x82739D38` (it calls `BeginSense(sense,bool)`
then writes `+0x10 = 1`), and `Start` has exactly **one** caller: `0x827D692C`, inside the SLIM
command handler `0x827D68D0`. That handler:

```
0x827D68D0  pop 1 float arg;  bool show = (arg > 0.0f)        ; 0x820039D8
            player = get(*(*(0x82F51288)+288) + 28, 11)       ; 0x822C65F0
            if (player + 0x3FC != 0) Start(player+0x3FC, show)
```

Siblings in the same command block (same shape, same player lookup):

| handler | RTTI command | effect |
| --- | --- | --- |
| `0x827D68D0` | `slf__spiderman_lock_spider_senses_on__num__t` | `Start(sense, arg > 0)` -> state 1 + `BeginSense` (curtain **shown**) |
| `0x827D6948` | `slf__spiderman_lock_spider_senses_off__num__t` | `Stop(sense, arg > 0)` -> state 2 (teardown next frame, curtain hidden now) |
| `0x827D69C0` | `slf__spiderman_unlock_spider_senses__num__t` | `StopNow(sense, arg > 0)` -> state 0 via `0x82739E00` |
| `0x82795058` | `slf__spiderman_is_spider_senses_on__t` | returns `1.0f` if flag A (`0x82DBBD55`) is set or `sense+0x14` (showing) != 0, else `0.0f` |
| `0x82794FD8` | `slf__spiderman_is_spider_reflexes_on__t` | returns `1.0f` if the **reflexes** controller (`+0x3D4`) has `+0x24 != 0`, else `0.0f` |

**Handler -> RTTI name table (verified 2026-12-09).** The command table at `0x82067294..` is an array
of 8-byte records laid out **`{descriptor_ptr, handler_ptr}`** (descriptor first!). Each descriptor's
`+0x0C` points 8 bytes before a `".?AVslf__…@@"` type name. The sense/reflexes records are:

| descriptor | name | handler |
| --- | --- | --- |
| `0x82272B78` | (precedes `set_desired_mode`) | `0x827D6778` |
| `0x82272BC4` | `slf__spiderman_set_desired_mode__num__vector3d__t` | `0x827D67E0` |
| `0x82272C10` | `slf__spiderman_get_mode__t` | `0x82794DC0` |
| `0x82272C5C` | `slf__spiderman_lock_mode__num__t` | `0x827D6850` |
| `0x82272CA8` | `slf__spiderman_is_mode_locked__t` | `0x82794E38` |
| `0x82272CF4` | `slf__spiderman_lock_spider_reflexes_on__t` | `0x82794EC0` |
| `0x82272D40` | `slf__spiderman_lock_spider_reflexes_off__t` | `0x82794F18` |
| `0x82272D8C` | `slf__spiderman_unlock_spider_reflexes__t` | `0x82794F78` |
| `0x82272DD8` | `slf__spiderman_is_spider_reflexes_on__t` | `0x82794FD8` |
| `0x82272E24` | `slf__spiderman_lock_spider_senses_on__num__t` | `0x827D68D0` |
| `0x82272E70` | `slf__spiderman_lock_spider_senses_off__num__t` | `0x827D6948` |
| `0x82272EBC` | `slf__spiderman_unlock_spider_senses__num__t` | `0x827D69C0` |
| `0x82272F08` | `slf__spiderman_is_spider_senses_on__t` | `0x82795058` |
| `0x82272F54` | `slf__set_spider_reflexes_depletion_rate__num__t` | `0x827D6A38` |
| `0x82272FA0` | `slf__set_spider_reflexes_recharge_rate__num__t` | `0x827D6A98` |

Every row was cross-checked against the handler body: `lock_mode` stores a bool at player `+0x250`;
`is_mode_locked` reads it; `get_mode` reads the mode word (`+0x244`); the sense trio calls
`Start/Stop/StopNow` exactly as named. This resolves the earlier apparent contradiction (the
`{handler,descriptor}` reading was shifted by one word).

**Consequence for the freeze (facts only):** the shipped game can only raise the Sense curtain from
script code (there is no native "sense button" call site into `Start`). Once `Start` ran, `state == 1`
and the Update never times out; only a later script command, player teardown, or the four preamble
gates can drop the curtain. A port that (a) maps flag B to a loading state that swallows input and
(b) cannot deliver the script event that follows the L2 hold will therefore sit behind the curtain
**forever** — exactly the observed `fe_flags=0/1` + flat input. Fixing the port mapping of flag B is
the correct fix; poking `0x82DBBD56` is not (it desyncs `state`).

### 2.4 The sibling controller (Spider-Reflexes, `+0x3D4`)

`0x82740908` enter / `0x82740A50` stop / `0x82740B88` update. It logs/enter-events
`enter_reflexes 0x82061634` (`0x827409F4`) and `exit_reflexes 0x82061644` (`0x82740B28`), and it is
the only code that touches `gv_total_time_spent_in_spider_reflexes`:

```
0x82740C54  lis 30, 0x82E1 ; *(0x82E17358) is a cached value pointer
0x82740C64..0x82740C88   0x8296B740(*(0x82F71C78), "gv_total_time_spent_in_spider_reflexes", 0)
0x82740C9C  if (ptr) *ptr += dt          ; <- null-checked here, unlike the SENSE gate
```

So the engine *does* tolerate a null lookup elsewhere in the same class; the SENSE gate simply
forgot the check. That is a latent crash in the original title, not a port bug.

The ability layer that engages it is `0x8284A0B0` (engage) / `0x8284A138` (disengage) /
`0x8284A1C8` (per-frame drain) on the player; they call player `vt[1220]`/`vt[1224]`/`vt[1228]`,
the same vtable region the SENSE update uses.

---

## 3. The curtain: flags, owners, and what actually covers the screen

*(observed)*

```
*(0x82DBBF34) = UIFrontEnd*                     ; port: guest_addrs::kIGOSystemFrontEnd
fe + 0x27C = UIFrontEnd state (0..11)           ; port: kFrontEndStateOffset
fe + 0x284..0x29C = fade/transition block       ; 0x825B93B8 is its "kick"
fe + 0x288 = u8, "run the fade" bool
0x82DBBD55 = flag A (FE/loading curtain)        ; port: kFrontEndLoadFlagA
0x82DBBD56 = flag B (SENSE curtain)             ; port: kFrontEndLoadFlagB
```

| address | what it does |
| --- | --- |
| `0x825E6A90` | UIFrontEnd state dispatcher: `switch (fe->[0x27C])`, jump table at `0x825E6B18`, 12 entries (0..11) |
| `0x82606A88` | fade + `fe->[0x27C] = 9` |
| `0x82606AF8` | **flag A = 1**, `fe->[0x27C] = 4` if arg, dispatch |
| `0x82606B78` | **flag A = 0**, `fe->[0x27C] = 0` if arg, dispatch |
| `0x82606BE8` | **`Curtain_Show(fe, bool)`: flag B = 1**, `fe->[0x27C] = 4` if arg, dispatch. Callers: **`0x82739C30` (BeginSense) only** |
| `0x82606D20` | **`Curtain_Hide(fe, bool)`: flag B = 0**, `fe->[0x27C] = 0` if arg, dispatch. Callers: `0x82739D2C`, `0x82739DC4`, `0x82739E58`, `0x82740E90`, `0x82741130`, `0x827475C8` — all SENSE teardown |
| `0x8263EB4C` | FE init: clears **both** flags and `fe+0x278/0x279/0x27C/0x280` |

Readers of the flags:

* `0x825B8E38` — returns early when **either** flag is set (so it only runs when no curtain).
* `0x82795058` — reads flag A, then works on the player's `+0x3FC` (sense controller).
* port: `src/hooks/game_state.cpp` reads both (`fe_load_flag_a/b`) and
  `src/hooks/game_state_model.cpp:54` turns `fe_state >= 4 && (… || flag_b || …)` into `kLoading`.

**Consequence inside the port:** while the SENSE curtain is up, `GameUiMode == kLoading`, the touch
overlay keeps only the Continue (`kA`) and Back (`kB`) pills (`src/touch/state.cpp:421`) and drops
everything else. A touch-only player has no way to satisfy a "press X / move" script step, so the
script can never reach `sense_off`.

### 3.1 Correction to `RE_INPUT_AND_MENUS.md`

* `RE_INPUT_AND_MENUS.md` §3.2 says the hide gate is "the variable"; in fact `0x8274106C` only calls
  `RequestHide` (sets `+0x15`), and four other hide paths are independent of the variable.
* §2.1 calls flag B a loading flag. It is set *only* by `BeginSense`. Loading screens use flag A and
  the load mask (`fe+0x2D4`, written by `0x825B8EB8`).
* The confirm gate note in `COORDINATION.md` / `RE_UI_SYSTEM.md` §7.3 wrote the globals address as
  `0x82D687D4`; that is a typo for **`0x82D587B4`**, the value `src/hooks/game_state_model.h` already
  uses. The disassembly at `0x8263C24C`..`0x8263C278` reads `*(0x82D587B4)` → `+0x1B8` (440 decimal,
  the `OptionWrapper*`, null-checked at `0x8263C264`) → `0x826C5390` → `*(wrapper+4)+0xD6`. The check
  just *before* it (`0x8263C214`..`0x8263C230`) reads a **different** global, `0x82DBE214`
  (movie/cutscene player), and drops the confirm while `*(that)+4 == 1`. `0x82D587B4` is the app/game
  singleton (`0x828B2188`), and the pad poll returns early when it is 0 (§8.4). No port change needed.

---

## 4. Who can start the curtain, and who can stop it

Start (only one route):

```
SLIM command slf__spiderman_lock_spider_senses_on(num)   0x827D68D0
   -> Start(bool)  0x82739D38 -> BeginSense(bool) 0x82739B88 -> Curtain_Show 0x82606BE8
   -> state = 1
```

Stop routes, in order of likelihood during gameplay:

1. `SLIM slf__…_senses_off(num)` -> `Stop 0x82739D70` -> state 2 -> next frame state-2 branch ->
   `EndSense` -> `Curtain_Hide`. **No variable involved.**
2. `SLIM slf__…_unlock_spider_senses(num)` -> `StopNow 0x82739E00` -> state 0 (+ hide if it was showing).
3. `EndSense 0x82739CE0` from outside: `0x827615DC`, `0x828A9100`, `0x828BC2E0` (other ability/state
   teardowns), plus `0x82740F7C`, `0x827410C0` in the update.
4. Update teardown `0x827410EC` (preamble gate fails while `state != 1`).
5. The state-0 auto timeline: `RequestHide` at `t = 1.0 s` (`GATE A..D` above) and
   `EndSense` at `elapsed >= 60 s`.

Nothing in the port can start or stop it: it is pure guest script + guest state.

---

## 5. Reconstructing the frozen session from `LOGS/Spiderman Web Of Shadows_003.log`

```
17:29:58.948  ui mode loading -> gameplay      state=4 mission=4 world_ready=1 busy=0
17:30:00..    touches: camera / lstick / a / b / y / x / rb / lb / l3 / rt (touch only)
17:31:00.451  ui mode gameplay -> loading      fe_flags=0/1  mask=0x0  world_ready=1  busy=0
17:31:00.451  load gate state=0 sub=0 mission=4 world_ready=1 busy_nodes=0 fe_flags=0/1 mask=0x0
17:31:22..25  loading 22629/23728/24755 ms: io_read+=37k/38k/36k  cpu+=301/281/268  busy_nodes=0
17:31:22      touch: pointer down in loading -> nothing   (x3)
```

Observations:

* The transition into `loading` is caused by **flag B alone** (`fe_flags=0/1`, `mask=0x0`,
  `world_ready=1`, `busy_nodes=0`, `state=4` which is the normal in-game value).
* Flag B has exactly one writer (`Curtain_Show`), whose only caller is `BeginSense`. So the
  **Spider-Sense controller ran `BeginSense` at 17:31:00.451**, i.e. the script executed
  `spiderman_lock_spider_senses_on`.
* 25 s later the flag is still 1 and I/O is flat, so no `Curtain_Hide` ran. Not a load, not a
  streaming stall.
* No fault, abort or tombstone anywhere in the log (`logcat.txt` has no signal/backtrace), so the
  `lbz 9,0(3)` at `0x82741058` did not dereference null during those 25 s — either the variable
  exists (and is 0) or `GATE B/C` never opened.

*(observed)*

---

## 6. What the port does with it (and why it makes it worse)

| port behaviour | effect |
| --- | --- |
| `ClassifyGuestState`: `fe_state >= 4 && (… \|\| flag_b \|\| …)` -> `kLoading` | any SENSE curtain is treated as a load |
| `kLoading` UI: only `Continue (A)` / `Back (B)` pills, everything else dropped | a tutorial step that wants X / stick / RT is impossible on touch |
| `game_state.cpp` "loading …" reporter prints every second | this is why we can see the flat I/O |

Whether the guest itself also stops accepting input while flag B is up is **not** established; the
port drops input before the guest sees it, so the log cannot tell the two apart. A physical
Bluetooth/USB pad bypasses the touch overlay and would show whether the guest is still listening.
That is the cheapest experiment available without a rebuild (see §9.0).

---

## 7. Root-cause analysis (ranked, with what is excluded)

**Excluded**

* *"The port broke the pad path."* No: the guest polls XAM every frame (`0x8290B728`), and the log
  shows the touch driver delivering pointers; the drop is a *policy* drop in `kLoading` only.
* *"The variable lookup returns null and the game keeps running."* No: `protect_zero` is on by
  default and locked, so a null read faults; there is no fault in the log. If the guard at
  `0x82741058` executed, the variable was present.
* *"Loading screen never completes."* No: flag B is not the loading flag (flag A/mask are), and the
  load state machine is idle (`state=0`, `busy_nodes=0`, flat I/O).

**Hypothesis 1 (most likely): the mission script never reaches `sense_off`.**
`Start` puts the controller in state 1, whose update has **no hide path at all**; the only ways out
are the script's `senses_off`/`unlock_spider_senses` commands or an external `EndSense`. A script that waits
for player input therefore hangs forever once the port stops delivering input (touch) or if the
script's condition references something this port breaks. Predicts: curtain stays up indefinitely,
guest keeps animating underneath, no fault. Fits the log exactly.

**Hypothesis 2: the state-0 auto timeline ran and the hide was suppressed.**
Then `BeginSense` came from `0x82741000` and the hide was skipped at `t = 1.0 s` by `GATE A/B/C/D`.
The 60 s fallback (`0x827410A8`) would then have lowered it at ~61 s; a "permanent" freeze needs the
player to give up before that or `GATE A` to keep resetting the timer. Fits the log only if the
freeze was shorter than 60 s — the log ends at 25 s, so this is not excluded.

**Hypothesis 3: the variable is the whole story.** Only true if H2 holds *and* `GATE A` and
`GATE C` both pass. Keep it as a sub-case, not as the conclusion: nothing in the log proves the
state-0 branch executed, and three of the five hide paths do not read the variable.

**What would make it a real code bug (and worth patching):** if instrumentation shows `state == 1`
and the script has no pending `sense_off` (i.e. the tutorial's next step needs input), then the
correct port fix is to **stop mapping flag B to `kLoading`** and keep gameplay controls (or at least
all buttons) available while flag B is up. That is a behaviour change for a later unit, not part of
this RE doc.

---

## 8. Answers to the `COORDINATION.md` questions

1. **Value of `gv_hidden_spidey_sense_unlocked` when the curtain shows?** Not statically knowable;
   it is a script-created global with no code writer. What *is* known: if the gate at `0x82741058`
   executed with a missing variable the guest would fault (no fault in the log), so either it is
   present and 0, or the gate never ran. Log `*(0x82F71C78)` + the lookup on the device to settle it
   (§9.1, probe P3).

2. **Which script/mission sets it, and under what condition?** No code writes it. The mechanism is
   SLIM script data plus the command family
   `slf__spiderman_unlock_spider_senses__num__t` / `..._lock_spider_senses_on/off`, so the setter is
   in a mission pack (candidate: `game/packs/ACT1_SPIDERSENSE_TRAINING.XEPACK`, and the training
   mission is the only place the sense is force-driven). The packs are `NCH\0` containers with no
   found decompressor, so **this stays open until the pack format is cracked** (see §10).

3. **Is the variable manager alive and returning a valid slot?** The manager object is created in the
   game ctor `0x828B2188` and lives as long as the game object; `*(0x82F71C78)` is therefore valid
   whenever gameplay is running. Whether the *slot* exists is a different question: the maps start
   empty and are filled from script data, and `0x82974D28` returns `0` for an absent name (no
   auto-create). Probe P3 distinguishes "manager null / name absent / name present with 0".

4. **`0x82D687D4` liveness (from `UI-1`)** — the address in `RE_UI_SYSTEM.md` §4.2/§7.3 is a typo
   for **`0x82D587B4`**, which is exactly what `src/hooks/game_state_model.h` already defines as
   `kProfileGlobalsAddr`. Verified by decoding the immediates (not by the listing text):

   ```
   0x8263C214  lis 11, -32036        ; 0x82DC0000
   0x8263C21C  lwz 11, -7660(11)     ; -> *(0x82DBE214) = movie/cutscene player (DIFFERENT global)
   0x8263C220  cmplwi cr6, 11, 0     ; null -> continue
   0x8263C228  lwz 11, 4(11)         ; player+4 == "playing"
   0x8263C22C  cmpwi cr6, 11, 1
   0x8263C230  bf cr6+2(EQ), ...     ; != 1 -> continue
   0x8263C234  stfs ... +44(31); return     ; playing == 1 -> confirm dropped (cutscene)

   0x8263C24C  lis 29, -32042        ; 0x82D60000
   0x8263C25C  lwz 10, -30796(29)    ; -> *(0x82D587B4) = app/game singleton (port: kProfileGlobalsAddr)
   0x8263C260  lwz 28, 440(10)       ; +0x1B8 = 440 -> OptionWrapper* (port: kProfileOptionsWrapperOffset)
   0x8263C264  cmplwi cr6, 28, 0     ; wrapper == 0 -> branch past the gate (0x8263C280)
   0x8263C270  bl  0x826C5390        ; -> *(wrapper+4) + 0xD6
   0x8263C27C  bf  0x8263C5F8        ; nonzero -> drop the confirm
   ```

   Note `-30796` is a *signed* 16-bit displacement: `0x82D60000 - 30796 = 0x82D60000 - 0x784C =
   0x82D587B4`. Treating the low half as an unsigned offset (`+0x87B4`, or a slip to `+0x87D4`)
   produces `0x82D687B4` / `0x82D687D4` — that is where the earlier wrong address came from. The pad
   poll `0x8290B728` uses the same global (`0x8290B738 lis 11,-32042` + `0x8290B740 lwz 11,-30796(11)`)
   and **returns early when it is 0**, which is independent corroboration.
   So the port only needs to log `*(0x82D587B4)` and `*(*(0x82D587B4)+0x1B8)`; the byte is
   `*(*(*(0x82D587B4)+0x1B8)+4)+0xD6`. `0x826C5390` is a shared "UI interaction allowed" helper used
   by 17 sites, so a `0` there is not SENSE-specific.

   **What that global actually is.** `0x822EDCF8 bl 0x828B2188` followed by
   `0x822EDD14 stw 3,-30796(10)` stores the newly constructed object into `0x82D587B4`; the shutdown
   path clears it (`0x822ED66C stw 0,-30796(10)`). `0x828B2188` is the same constructor that creates
   the SLIM variable manager (`0x828B2228 lis 11,-32009` + `0x828B222C addi 11,11,7288` →
   `0x82F71C78`, then `stw 3,0(11)`), so `0x82D587B4` is the **game/app singleton**, not a
   "profile globals" table; `+0x1B8` is simply a field of that object. Two consequences:
   (1) the port constant `kProfileGlobalsAddr` still points at the right address, but the name is
   misleading; (2) because the pad poll early-returns while this pointer is 0, `0x82D587B4` must be
   non-zero for any input at all — log it next to `input_mgr+0x7FE`.


---

## 9. Instrumentation plan (one build, settles §7)

### 9.0 Zero-build experiment (do this first)

Connect a Bluetooth/USB gamepad and reproduce. If the curtain still will not come down, the guest is
genuinely stuck in `state 1` and H1 holds. If it *does* come down after pressing the requested button
on the pad, the whole freeze is the port's `kLoading` input policy, and no guest hook is needed.

### 9.1 Guest probes (read-only, one log line per second, no writes)

Resolve the chain exactly as the script commands do:

```
p_gl  = u32(0x82F51288)        ; global
p_ctx = u32(p_gl + 0x120)      ; 0x827D6908
p_plr = u32(p_ctx + 0x1C)      ; 0x827D6918
sense = p_plr + 0x3FC
```

Then log:

| probe | expression | tells you |
| --- | --- | --- |
| P1 | `u8(0x82DBBD56)` | curtain up (already logged as `fe_flags`) |
| P2 | `u32(sense+0x10)`, `u8(sense+0x14)`, `u8(sense+0x15)`, `f32(sense+0x0C)`, `f32(sense+0x1C)` | H1 (`state==1`, `+0x15==0`) vs H2 (`state==0`, timer advanced) |
| P3 | `mgr=u32(0x82F71C78)`; if `mgr`: `slot = call 0x8296B7A8(mgr, "gv_hidden_spidey_sense_unlocked")` (host-side: replicate `0x82974D28` by reading the map, or simply log `u32(mgr+0x10)` count and search the map nodes for the name) | manager/slot liveness, Q3 |
| P4 | `u32(0x82E17358)` | reflexes time slot; if it is 0, the maps are empty and P3 will be 0 too |
| P5 | `u32(*(sense+0x00))` and its `vt[1220]` **cannot** be evaluated from the host (it is a code call) — instead log the player object `u32(p_ctx+0x1C)` and its vtable `u32(p_plr)`, so the next run knows whether `vt[1220]` is even sane | GATE C |

Minimal logging snippet shape (matches `src/hooks/game_state.cpp` style; **do not add this to
`src/` as part of the RE unit** — it is the first step of the fix unit):

```cpp
const auto gl  = TryLoadU32(*mem, 0x82F51288u);
const auto ctx = gl  ? TryLoadU32(*mem, *gl + 0x120u) : std::nullopt;
const auto plr = ctx ? TryLoadU32(*mem, *ctx + 0x1Cu) : std::nullopt;
if (plr) {
  const uint32_t sense = *plr + 0x3FCu;
  REXLOG_INFO("wos: sense st={} show={} hide={} t={} elapsed={} flagB={} gv={:08X}",
              TryLoadU32(*mem, sense + 0x10u).value_or(0),
              TryLoadU8(*mem, sense + 0x14u).value_or(0),
              TryLoadU8(*mem, sense + 0x15u).value_or(0),
              TryLoadF32(*mem, sense + 0x0Cu).value_or(0.f),
              TryLoadF32(*mem, sense + 0x1Cu).value_or(0.f),
              TryLoadU8(*mem, 0x82DBBD56u).value_or(0),
              TryLoadU32(*mem, 0x82E17358u).value_or(0));
}
```

### 9.2 Guest-side breakpoints (if static probes are not enough)

The rexglue port already has address-hook infrastructure (`src/hooks/unresolved.cpp` validates
`0x82000000..0x90000000`). Three breakpoints pin the branch exactly:

| breakpoint | fires when |
| --- | --- |
| `0x82741000` | state-0 timeline reached the `t = 0.3 s` BeginSense (=> H2) |
| `0x82741058` | the variable read executed (=> implies non-null value; log `r3`) |
| `0x8274106C` | `RequestHide` was issued (=> `+0x15` set, hide still pending) |

If `0x82741000` never fires and `state == 1`, H1 is proven.

---

## 10. Open questions / next units

1. **`0x82660D70` semantics (GATE A)** — what bit of `entity->[0x520]+0x1728+0x4A` it tests. Needs
   either a live `r3` dump or tracing one of its other 12 call sites.
2. **`entity->vt[1220]` identity** — the same vtable slot is used by the reflexes engage path
   (`0x8284A0E0` uses `vt[1224]`), so `vt[1220]` is a neighbouring player query. Find the vtable that
   contains `1220/4` for the player class and name the slot.
3. ~~**Pack format** (`NCH\0`, 596 files)~~ — **answered 2026-12-09** in `docs/RE_PACK_FORMAT.md`
   (`scripts/pack/{nch.c,xepack.py,apkf.py}`). The 596 `.XEPACK`s decompress to the port's amalga
   streams; the 44-byte resource directory and `wosHash` recover every resource name. The SENSE
   mission script is `ACT1_SPIDERSENSE_TRAINING.XEPACK` type 9 hash `0x89D0BB68` (`0x0A0CA0`,
   186,192 B). Consequence: **globals and `slf__*` calls inside a `.PCSX` are hashes/indices, not
   strings**, so the setter of `gv_hidden_spidey_sense_unlocked` must be found by searching for
   `wosHash("gv_hidden_spidey_sense_unlocked") = 0xDEB74206` (or by tracing the SLIM dispatch),
   not by grepping text. Also note `gs_*`/`gv_*` may live in a type-10/11 `.PCGV`/`.PCSV`
   container instead of the mission script. Remaining sub-item: decode the `.PCSX` section headers
   (see `RE_PACK_FORMAT.md` §9 and §12.4).
4. **`state == 1` never times out** — confirm that no native code lowers the curtain while
   `state == 1` (looks true: the state-1 branch only re-`BeginSense`s and sets `+0x18`).
5. SLIM command dispatch: how `slf__*` classes are invoked (RTTI table layout at `0x82272EC8` /
   `0x82272F14` is `{pTD, self+8, …, self+0x18 -> COL, self+0x1C -> dtor}`, i.e. one vtable slot plus a
   separate dispatch table) — only needed if a handler body must be located.

---

## Appendix: address index

```
; script variables
82F71C78  manager pointer               8296D318  manager ctor
828B2188  game ctor (allocates it)      8296B7A8  find(current)
82974D28  map find (0 on miss)          8296B740  find(current, previous)
8296B6F0  clear   8296B7B0/B7F8 contains  8296B7E8/B830 begin  8296B868/B880 helpers
8206167C  "gv_hidden_spidey_sense_unlocked"   82061654  "gv_total_time_spent_in_spider_reflexes"
82E17358  cached reflexes-time slot     82061634/82061644  "enter_reflexes"/"exit_reflexes"

; sense controller (player+0x3FC)
82739B40  Reset (+state=0)              82739B88  BeginSense(bool) -> Curtain_Show
82739C50  RequestHide (+0x15=1)         82739CE0  EndSense(r4,r5) -> Curtain_Hide
82739D38  Start -> BeginSense, state=1  82739D70  Stop -> state=2
82739E00  StopNow -> state=0            82739E88  IsActive (1|2)
82740E98  per-frame update              82741044..8274106C  variable gate
827410EC  update teardown (hide)        82740808..82740D18  reflexes controller
828D3070/828D3080  frame call sites (+0x3D4 / +0x3FC)
827D68D0 / 827D6948 / 827D69C0  SLIM senses on / off / unlock
8284A0B0 / 8284A138 / 8284A1C8  player ability engage / disengage / drain

; curtain
82DBBF34 -> UIFrontEnd                82DBBD55  flag A      82DBBD56  flag B
825E6A90  UIFrontEnd state dispatcher (table 825E6B18, states 0..11)
82606AF8  flag A=1  82606B78 flag A=0  82606BE8 flag B=1 (Show, 1 caller)  82606D20 flag B=0 (Hide)
8263EB4C  FE init clears both           825B8E38  "either flag set" reader   82795058 flag A reader

; menu confirm correction
82D587B4 -> app/game singleton (kProfileGlobalsAddr; written 822EDD14, cleared 822ED66C)
            +0x1B8 -> OptionWrapper*   *(wrapper+4)+0xD6  (0x826C5390)
```
