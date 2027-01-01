# 02: Context and upgrade-adaptive control matrix

> **Sources:** `REA/13_ALL_PLAYER_CONTROLS_AND_COMMANDS.md`, `REA/14_ALL_ABILITIES_AND_UPGRADES.md`, `REA/data_upgrades_117.txt`, `REA/05_ANIMATION_PLAYER_AND_ENTITY_SYSTEM.md` (`[OBSERVED]`).

---

## 1. Context priority order (highest wins) `[OBSERVED in src/touch + smart_context; remaining adaptive morphs planned]`

| Priority | Context | Entry Condition (`GuestSnapshot` + QTE State) | Touch Controls Shown |
| :---: | :--- | :--- | :--- |
| **0** | `kHidden` | Boot / `kLoading` / Black Curtain / Bink Cutscene (no QTE) / Physical Gamepad Active | **NONE** (visuals + hitboxes completely off) |
| **1** | `kPortOptions` | Native C++ Options Menu open | **NONE** (direct touch on menu UI) |
| **2** | `kGameMenu` | Main Menu / Pause Menu / Load / Upgrades / Map / Dialog (`kMenu`, `kStartScreen`) | Clean Menu Pad (`D-Pad`, `A`, `B`, `Y`, `LB`/`RB`) |
| **3** | `kQteCutscene` | `(real_cutscene \|\| player_locked) && active_qte.count > 0` (incl. `ToaManager` `0x82E179C8+0x7CD == 1`, `btn_sys+0x14`, `ST[0..7]`) | **ONLY** the active 1–2 QTE prompt button(s) + stick-rotate/swipe zone if `btn_id` is `8`/`9`/`10` (QTE ALWAYS overrides cutscene!) |
| **4** | `kQteGameplay` | `active_qte.count > 0` (`btn_sys+0x14` / `ST[0..7]` / Boss or Car Finisher) | Gameplay layout dimmed (`0.35×`), matching QTE button(s) enlarged + glowing pulse + chord bridge if 2-button (Doc `03`) |
| **5** | `kStoryChoice` | Verified RVB `fe+0x164` widget (vtable `0x8203DA0C`/`0x8203D92C`): `+0x160 shown && !+0x161 confirmed`, suppressed while real Pause/Main/Map is open | **RED PATH** (`update/red.png`) & **BLACK PATH** (`update/black.png`) choice buttons + visible `SELECTED` state + bottom **CONFIRM** button; all other pills/hitboxes suppressed |
| **6** | `kCivilianRescue` | `grab_civ_button_begin` / `save_civ_button_begin` (`0x82004C64`/`0x82004CE8`) or carrying civilian | `shot` (`B`) morphs to **PICK UP / SAVE**; keeps `LS`, `Swing`, `Jump` |
| **7** | `kVehicleCar` | Near car in **Black Suit** + `CAR_THROW` unlocked (`spidey_mode` + prop/target check) | `shot` (`B`) morphs to `grab_car` (`RED'S/grab car.png`); damped camera drag aims throw |
| **8** | `kWebStrikeFlight` | `spidey_mode == 26` (Web-Strike lunge) | Highlights live branches: **`Y`** (Chain Bounce), **`X`** (Crush/Twist/Grind if unlocked), **`B`** (Throw if unlocked), **`A`** (Abort / break enemy blue-flash counter!) |
| **9** | `kWallCombat` | On wall (`spidey_mode == 2` or `7`) + enemy engaged (`combo_count > 0 \|\| is_locked_on`) | Wall `X` (+ hold ring `WALL_CRUSH`/`WALL_SMASH`), Wall `B` (`WEB_SWEEP` / `WEB_CRUSH`), `Y` (`Web-Strike`), `RB` (`Block`), `A` (`Wall Jump`) |
| **10** | `kWallTraversal` | On wall (`spidey_mode == 2` Crawl or `7` Wall-Sprint) | `shield` slot swaps to **`LB` Wall Sprint** (uses `run in building` simple icon); keeps `Jump (A)`, `Swing (RT)`, `Sense/Lock (LT)`, `Suit (L3)` |
| **11** | `kSwinging` | `spidey_mode == 3` / `is_swinging` | Primary **`RT` Swing** + **`LB` Climb/Boost** + **`X` Swing-Kick** + **`A` Jump/Release** + **`Y` Web-Strike**; hides Ground `Block`/`Dodge`/`Uppercut` |
| **12** | `kAirborne` | `spidey_mode == 5` (jump / free-fall) | **`A`** morphs to Jump/Double Jump; **`X`** shows `kick` / `Eagle-Kick` / timed hold ring (`AERIAL_FURY` Red, `TENTACLE_RAGE` Black); **`RT`** = Swing/Tap Zip |
| **13** | `kGroundCombat` | `spidey_mode == 9` or `19` or `combo_count > 0` or `is_locked_on` | Full arc: **`X`** (+ hold ring if Tornado/Tendril-Burst), **`B`** (Web-Shot / Tendril-Pull), **`Y`** (Web-Strike), **`RB`** (Block/Counter), **`A`** (Jump), **Slide `X→A`** = Uppercut (`X+A`), **`DODGE`** pill (`RB+A`), conditional **`SPECIAL`** wheel (`LB+X/Y/B`), conditional **`ALLIES`** pill |
| **14** | `kCalmRoam` | `spidey_mode == 1` or `4`, no combat/lock | Minimalist view: Floating `LS`, **`RT` Swing/Zip**, **`A` Jump**, **`Y` Web-Strike**, **`X` Attack**, **`LT` Sense/Lock**, **`L3` Suit** (gently dimmed on idle) |

> **Stealth Kill:** When `stealth_kill_button_begin` (`0x82004B00`) fires, surface a single pulsing **STEALTH** contextual button mapped to the live prompt ID.
> **Auto-Wall-Climb (`OFF`):** Keep `LB` (`Wall Sprint`) readily reachable when near walls so players attach intentionally.

---

## 2. `UpgradeMgr` unlock gating (`*(0x82F4F4CC)`) `[OBSERVED]`

Refresh the compact `UnlockedAbilities` bitset **only** when `*(u8*)(mgr + 0x5E) != 0` or every `~250 ms` (`mgr+0x04` count, `mgr+0x08` `UpgradeItem**`, `item+0x04` `char*` ID, `item+0xA0 == 3` means **PURCHASED**).

| Upgrade ID (`REA/data_upgrades_117.txt`) | Suit | State = `0` (Locked) | State = `3` (Purchased) Behavior |
| :--- | :---: | :--- | :--- |
| `WEB_BALLS`, `WEB_UPGRADE*`, `WEB_FLURRY_1..2` | Red | Basic tap `B` | Multi-tap cadence rim on `B` |
| `WEB_BLAST_1..3` | Red | No hold ring on `B` | **Hold Charge Ring** on `B` (1/2/3 tier notches matching highest purchased tier) |
| `SPIDEY_TORNADO_UPGRADE_1` | Red | No hold ring on ground `X` | **Hold Charge Ring** on ground `X` (Tornado) |
| `PUNCH_FLURRY_1..3` + `FLURRY_WEB_SLAM_1` | Red | Standard `X` combo | Pulses `X` rim at `combo_count >= 3` to cue **Mash Flurry** (+ hold cue for `FLURRY_WEB_SLAM_1`) |
| `AERIAL_FURY_1..3` | Red | No hold ring on air `X` | **Timed Hold/Release Ring** on air `X` (sweet-spot scales with tier `1..3`) |
| `EAGLE_KICK_1..3` | Red | Standard air `X` | Air `X` swaps to `kick` icon when descending toward target |
| `RED_COUNTER_2..3` / `BLACK_COUNTER_2..3` | Both | Basic `RB` Block | When `counter_attack_button_begin` fires, **pulses `X` gold** & expands hitbox `1.15×` |
| `WEBCAST_BOUNCE_1..3` | Both | Single `Y` strike | During `spidey_mode == 26`, pulses **`Y`** ("BOUNCE") for infinite chains |
| `WEBCAST_CRUSH`, `CRITICAL_SPIDEY_TWISTS`, `VARIABLE_TWIST_2..5` | Red | No `X` branch during `Y` flight | During `spidey_mode == 26`, lights **`X`** ("CRUSH/TWIST"); then subtly cues `X/Y/B/A` for twist chain |
| `CRITICAL_SPIDEY_GRIND`, `SPIDEY_GRIND_*` | Black | No `X` branch during `Y` flight | During `spidey_mode == 26` (Black), lights **`X`** ("GRIND") |
| `WEBCAST_THROW` | Both | No `B` branch during `Y` flight | During `spidey_mode == 26`, lights **`B`** ("THROW") |
| `UPPERCUT_UPGRADE_1`, `UPPERCUT_UPGRADE_2_RED/BLACK` | Both | `X+A` slide disabled | Enables atomic same-packet **Slide `X → A`** (`X + A` held `100 ms`) |
| `TOTAL_SUIT_CONTROL` | Both | `L3` dims during active combo | **`L3` stays bright & instant mid-combo** with crimson↔dark-crimson ring (no blue/indigo glow in Black Suit) |
| `RISING_WEB_1..3` / `GROUND_POUND_1..3` | Red / Black | Hidden in Special Wheel | Unlocks **Top Slot (`LB + X`)** in Special Wheel |
| `MULTI_FURY_1..3` / `BEATDOWN_1..3` | Red / Black | Hidden in Special Wheel | Unlocks **Right Slot (`LB + Y`)** in Special Wheel |
| `WEB_BLIZZARD_1..3` / `ICHOR_GRASP_1..3` | Red / Black | Hidden in Special Wheel | Unlocks **Left Slot (`LB + B`)** in Special Wheel |
| `WEB_PULL`, `ICHOR_PULL_1..3`, `ICHOR_SLAM_1..2`, `CHOKE_EXPLOSION_1..2` | Black | Basic `B` pull | `B` uses `grab`/`web attack`; after pull lands, pulses **`X`** (Slam) + **Hold Ring** (Choke-Explosion) |
| `CAR_THROW` | Black | Never morphs `B` near cars | Morphs `B` to `RED'S/grab car.png` near vehicles |
| `SYMBIOTE_CHARGE` (Tendril-Burst) | Black | No hold ring on ground `X` | **Hold-to-Aim Ring** on ground `X` (drag `LS` to aim, release `X` to trigger!) |
| `TENTACLE_RAGE_1..3` | Black | No hold ring on air `X` | **Timed Hold/Release Flash Ring** on air `X` |
| `TENTACLE_WHIP_1..2`, `TENTACLE_EXPLOSION` | Black | Standard 3-hit chain | Brief pause-cue rim after 3rd Black ground hit |
| `WALL_CRUSH_1..2`, `WEB_CRUSH_1..2`, `WALL_SMASH_1..2`, `WEB_SWEEP*` | Red / Black | No wall hold rings | Enables wall `X`/`B` hold rings & `WEB_SWEEP` morph |

> **Passive Upgrades (`GROUND_UPGRADE_*`, `ELBOW_SMASH_*`, `ICHOR_UPGRADE_*`, `ICHOR_RANGE/DAMAGE_*`, `WEB_UPGRADE_POWER/RANGE_*`, `AERIAL_COMBO_*`, `RED/BLACK_WALL_UPGRADE_*`):** Add **zero** extra buttons.

---

## 3. One-thumb atomic chords (no one-frame packet skew) `[OBSERVED in src; device QA pending]`

1. **Special Attacks Radial Wheel (`SPECIAL`, `LB + X/Y/B`):** Visible whenever the radial is enabled and `>= 1` suit Special is unlocked (no synthetic `special_ready` gate). Thumb-down fans out unlocked slots; slide & release emits **`LB + button` atomically for `160 ms`**. (Traditional multi-touch `LB` + `X/Y/B` also works.)
2. **Uppercut (`X + A`):** Slide finger from `X` directly onto `A` (emits **`X + A` together for `100 ms`**) OR press both with 2 thumbs.
3. **Evade (`RB + A + LS`):** Compact combat `DODGE` pill emits **`RB + A` together** while preserving active `LS` direction.
4. **Allies Pill (`D-Pad`):** Shown only when `can_summon || ally_active`. Tap = Summon/Focus (`D-Pad Down`), swipe Left/Right = cycle (`D-Pad L/R`), swipe Up (when active) = Dismiss (`D-Pad Up`).
5. **Dual-Suit Instant Icon Swap:** When `is_black_suit` changes (`0 ↔ 1`), swap button textures cleanly between `BLUE/` (**Classic Red/Blue Suit**) and `RED'S/` (**Black/Symbiote Suit**) with a `150 ms` crossfade; never drop an active held finger!
   - **No Black→Blue fallback:** if a Symbiote sprite is missing, fall through to the monochrome legacy silhouette tinted by the active suit color — never borrow the Classic blue sheet (that caused blue icons/hints while playing the Black Suit).
   - **Black Suit accent palette:** all Symbiote accents, story black path, special-wheel/total-suit rings, and press/active halos use crimson/red (`~#E0243A`..`#E83A4C`), never bluish lavender (`216,220,255`).

### `kStoryChoice` interaction contract `[OBSERVED]`

- **Detection** (`src/hooks/game_state_model.h` + `src/hooks/game_state.cpp`): `UIFrontEnd+0x160` = `IGO3DConversation*`, `UIFrontEnd+0x164` = 448-byte RVB choice widget. Validate RVB vtable `0x8203DA0C` (derived at `+0x00`) or base `0x8203D92C` (`+0x10`). Read `+0x160 shown`, `+0x161 confirmed`, `+0x162 selected` (`0=Red, 1=Black`), `+0x163 path_arg`, `+0x164 state`, `+0x17C active`.
- **Why not `dialog_visible`:** `UIFrontEnd+0xE8` stayed `true` across Pause/Menu in device log 073; only the RVB widget flags reliably identify the active story choice.
- **Guest input mapping:** D-pad Left/Right toggles `+0x162` parity (`0x825D5B68` slot 6; wrappers `0x825BCA78/88/98`, `0x82640640/50/60`); Select/`A` commits `+0x161` (`0x825D5BD8` slot 7) and `0x827909b0` then returns the Red/Black script constant (`0x82001A58`/`0x82001A5C`).
- **Touch layout** (`ResolveStoryChoiceTapAction`, `PointerDown`): Red path circle center `(0.325, 0.680)`, Black `(0.675, 0.680)`, hit radius `0.120 * min(w,h)`; tapping the unselected side queues one D-pad pulse toward it, tapping the selected side is a no-op; bottom visible `CONFIRM` rect `x 0.38..0.62, y 0.815..0.925` queues Select/`A` (`130 ms`, 2 reads).
- **Priority:** handled before generic `ui_mode_ != kGameplay` pills and `BuildUiPillsLocked` returns no Skip/Pause pills while the choice is active; suppressed when Pause/Main/Map opens.
