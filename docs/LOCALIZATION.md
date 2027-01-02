# Game text languages

The port can select the language of the game's `GLOBALTEXT` strings from its native Options menu (`DISPLAY` -> `GAME TEXT LANGUAGE`, setting `wos.language`). The setting is restart-scoped, so the menu stages the choice and shows the relaunch note; the value is saved to the WOB config file. English is the default.

| Choice | Value | Source |
| :--- | :--- | :--- |
| English | `en` | Game's `GLOBALTEXT_ENGLISH.XEPACK` |
| Português (Brasil) | `pt_br` | Embedded translation table in `src/wos/lang_ptbr.bin`, applied over the English pack at runtime |
| Español | `es` | Game's `GLOBALTEXT_SPANISH.XEPACK` |
| Français | `fr` | Game's `GLOBALTEXT_FRENCH.XEPACK` |
| Deutsch | `de` | Game's `GLOBALTEXT_GERMAN.XEPACK` |
| Italiano | `it` | Game's `GLOBALTEXT_ITALIAN.XEPACK` |
| Auto (system) | `auto` | Leaves the game's own locale/config mapping in control |

No file under `game/` is modified.

## Verified guest addresses

All addresses come from `game/default.xex` (`0x82000000` base).

| Address | Role |
| :--- | :--- |
| `0x82DBBD50` | `u32` active globaltext language id (`0=ENGLISH`, `1=FRENCH`, `2=GERMAN`, `3=SPANISH`, `4=ITALIAN`) |
| `0x82DBBD74` | `u8` one-time language init flag (set at `0x825E09B4`) |
| `0x82C0FA68` | Pack-name table: `globaltext_ENGLISH`, `globaltext_FRENCH`, `globaltext_GERMAN`, `globaltext_SPANISH`, `globaltext_ITALIAN`, `globaltext_PIGLATIN` |
| `0x825E0898` | Language init: maps the XConfig code from `0x82B13B58` to an id, validates the locale string with `0x82B28188`, then stores the id at `0x82DBBD50` (`0x825E09A8`) |
| `0x825E09AC` | First instruction after the validation/store; the port forces `0x82DBBD50` here for a selected language |
| `0x825E09C8` | Globaltext pack loader: reads `0x82DBBD50` at `0x825E09F8`/`0x825E0A20`, loads the named resource, stores the resource pointer at `[[0x82D587B4] + 0x98]` at `0x825E0A98` |
| `0x825E0A9C` | First instruction after the pack resource pointer is stored; the port patches loaded entries here for `pt_br` |
| `0x82D587B4` | Global profile/resource manager pointer (`REA` profile globals; same root used by `0x825E3278`) |
| `0x82D587B4 -> +0x98` | Loaded globaltext resource |
| `resource + 0x0C` | Pointer array of entry objects (one per string id) |
| `entry + 0x04` | `char*` to the NUL-terminated single-byte string (Latin-1/Western) |
| `0x825E3278` | String lookup using `resource = [[0x82D587B4]+0x98]`, `array = [resource+0xC]`, `entry = array[id*4]`, `text = [entry+4]` |

The 5050-entry count and Latin-1 encoding match the game's `.LANG` parser in `scripts/pack/lang.py`; all five official packs parse to 5050 non-empty strings.

## Runtime implementation

- `src/hooks/language_hooks.cpp` implements two `REX_MIDASM_AT` hooks:
  - `0x825E09AC` (before): writes the selected pack id (0-4) to `0x82DBBD50` so the game's own loader loads the matching official pack. `auto` leaves the guest logic untouched.
  - `0x825E0A9C` (before): when `pt_br` is active, validates the manager/resource/entry array, allocates one guest block for the embedded table, copies the strings, and replaces each `entry+4` pointer with the string inside that block. The previous block is freed on reload; title shutdown frees the title heap.
- `src/hooks/unresolved.cpp` resets the per-title language state in `hooks::Install` and `hooks::Remove`.
- `src/wos/video_settings.h` registers `wos.language` with `rex::kRequiresRestart`.
- `src/touch/overlay.cpp` draws the language row in `DrawDisplaySection`, sets `restart_needed_`, and saves the config. The About section shows the `v1.1` pre-release label.
- `src/wos/lang_data.h` and `src/wos/lang_ptbr_data.cpp.in` expose the embedded table; `CMakeLists.txt` embeds `src/wos/lang_ptbr.bin` as a byte array the same way as the bundled font.

## Rebuilding the pt-BR table

`tools/build_ptbr_lang.py` parses a carved English `.LANG` blob, masks control tokens (`~button`, `<tags>`, `[tags]`, `%s/%d/%c/%T`, newlines, non-breaking spaces) before translating through the public Chrome-extension Google Translate endpoint, restores and validates every token, and writes the 5050 NUL-terminated single-byte strings to `src/wos/lang_ptbr.bin`.

```bash
python3 tools/build_ptbr_lang.py \
  --english-bin /tmp/lang_ENGLISH.bin \
  --output src/wos/lang_ptbr.bin \
  --cache /tmp/ptbr_cache.json \
  --tsv /tmp/ptbr_review.tsv
```

The embedded table is a machine translation of the official English strings, not an official or fan localization; wording in some strings may be rough. The original game files are never touched.

## Verification status

- Verified in code/host data: official `.LANG` pack parsing and string counts, guest disassembly addresses above, Latin-1 table shape/token preservation, and CMake embedding generation.
- Pending hardware device verification: selecting each language in the native Options UI, relaunch/boot log lines (`wos: language ...`, `wos: pt-BR globaltext override applied ...`), and visual glyph/line-length checks of the PT-BR strings in the guest renderer.
