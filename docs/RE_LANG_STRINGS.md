# RE: localized string table (`.LANG`, type 5) — `LANG-1`

Status: **extracted and verified** from `game/packs/GLOBALTEXT_ENGLISH.XEPACK`.
Full dump committed as `docs/re_lang_english.tsv` (5050 rows: `index`, `lang-file offset`, `length`, `text`).
Companion doc: `docs/RE_PACK_FORMAT.md`.

> This answers the `RE_UI_SYSTEM.md` §10 "string-id table" question at the data level: the shipped
> `.LANG` resource is an **ordered array of 5050 strings**; the string index is stable and the table
> of "ids" that the engine fills at load time is shipped **zeroed**. UI code that looks up a label by
> id is therefore looking up `index → string` after a load-time build step.

---

## 1. Container

`GLOBALTEXT_ENGLISH.XEPACK` (221,184 B) → 1 `NCH\0` block → 835,584 B stream, directory at `0x41C`:

| type | name | offset | size |
| --- | --- | ---: | ---: |
| 3 | `.TXT` | `0x0C6700` | `0x00459C` (17,820) |
| 5 | `.LANG` | `0x074590` | `0x052170` (336,240) |
| 25 | `.PCAPK` | `0x0CB000` | `0x000028` (40, a stub) |

The `.LANG` blob's own header is the standard resource header:
`12 34 56 78 | 0x10 | 0x04D280 | 0 | 0 | 0 | 0x13BA(5050) | 1 | 0x13C0 | A1 A1 A1 | 0x13BA | 0x5FA(1530) | …`
(the `0x13BA = 5050` word is the string count; `0x5FA` first appeared to be a count but the actual
verification comes from the trailing table, §3).

## 2. String record format (big-endian in this port)

Records start at `+0x4F18` and run to `+0x4D280`:

```
u32 length
u32 0x15BADBAD
u32 0x15BADBAD
byte text[length]
byte 0x00                       # NUL
byte 0xA1 × pad                 # pad the whole record to 4 bytes
```

Verified: 5050 records, contiguous, every record's `length` matches its text; the last record ends
exactly at `0x4D280`, where the length table starts.

Example (first records):

```
+0x4F18  len=22   "GT ERROR TEXT ENG XBOX"
+0x4F3C  len=12   "ACHIEVEMENTS"
+0x4F58  len=10   "APOCALYPSE"
+0x4F70  len=9    "BEST TIME"
+0x4F8C  len=10   "HIGH SCORE"
```

This matches the community `.LANG` editor `devnkruf/spiderman-wos-translator` (its
`wos_lang_editor_v3.py` documents `[len][15BADBAD][15BADBAD][text][NUL][pad4]` and a length table
after the string section); only the offsets and byte order differ for the PC version.

## 3. Index table

```
+0x4D280  u32 count = 5050
+0x4D284  5050 × u32 length[i]        # parallel to the records
```

So the file is self-validating: `records[i].length == length[i]`. The region `+0x30 … +0x4F17`
is **exactly 5050 × 4 = 20,200 bytes and entirely zero in the shipped file** — that is the runtime
lookup table the engine fills after load (the count field `5050` sits immediately before it at
`+0x2C`; verified by `lang.py`, which fails if any of the three tables disagree).

**Practical consequence:** string *order* is the only stable identifier in the asset. Anything that
needs to name a UI label should use the index (or a re-hash) and read `docs/re_lang_english.tsv`.

## 4. Control-glyph tokens (`~token`) — the logical action names

Strings embed `~xxx` placeholders that the UI replaces with the player's bound button glyph. Every
token that appears in the English table, with occurrence count:

```
~square 173   ~circle 86   ~triangle 79   ~light_attack 56   ~l2 51
~r1 41        ~jump 38     ~heavy_attack 36   ~l1 34   ~web 32
~cross 25     ~swing 24    ~l3 20         ~attack 19   ~r3 9
~modifier 8   ~r2 6        ~l3d 6         ~start 5    ~down 4
~sprint 3     ~updown 3    ~select 2      ~r3d 2      ~forward 2
~confirm 1    ~back 1      ~d_pad 1       ~D_padl 1   ~D_padr 1
~up 1         ~yoyo 1      ~counter 1     ~number 1
```

This is a **direct list of the logical actions the game's text layer knows**: face buttons
(`cross/circle/square/triangle`), triggers/bumpers (`l1/l2/r1/r2`), sticks/clicks
(`l3/r3`, `l3d/r3d` = stick directions), d-pad (`d_pad`, `D_padl`, `D_padr`), menu verbs
(`confirm`, `back`, `start`, `select`) and gameplay verbs (`jump`, `web`, `swing`, `sprint`,
`light_attack`, `heavy_attack`, `attack`, `counter`, `yoyo`, `modifier`). The UI/glyph renderer maps
these tokens to the player's current control layout (Options → Controller), which is why the tutorial
text reads "Hold ~l2 …" and the port can render "Hold L2 …" only if the layout lookup succeeds.

## 5. Evidence directly relevant to the SENSE freeze

The Spider-Sense Training mission block (indices 1665–1689) is intact in the English table:

```
1665  "Spider-Sense Training"
1666  "<sm_ds_sst_start_02>Hey Luke, what did you mean when you said I had unique skills?"
1667  "<lc_ds_sst_start_03>…you need to use all your senses."
1668  "<sm_ds_sst_start_04>Hey, I've got more sense than you."
…
1679  "<sm_ds_sst_start_15>Maybe I should try something else."
1680  "<lc_qs_sst_sensethugs_01>Good job, Spidey…"
1681  "<sm_qs_sst_sensethugs_02>Hey, it's what heroes do, am I right?"
1682  "<lc_qs_sst_sensethugs_03>…use that Spider-Sense to find more of these gangsters…"
1683  "<sm_qs_sst_sensethugs_04>Sure thing."
1684  "Learn how to use your Spider-Sense"
1685  "Spider-Sense 10 Thugs"
1686  "Hold ~l2 to use Spider-Sense, tap ~l2 to lock on enemy."
1687  "<lc_qs_sst_sensethugs_end_01>Way to expand your mind, Spidey…"
1688  "<sm_qs_sst_sensethugs_end_02>It has saved me countless times in the past."
1689  "Thugs Sensed"
```

**Observations (facts):**

* The mission's active objective while the tutorial is running is *"Learn how to use your Spider-Sense"*
  (1684) with progress counter *"Spider-Sense 10 Thugs"* (1685) / *"Thugs Sensed"* (1689).
* The instruction the UI shows is *"Hold ~l2 to use Spider-Sense, tap ~l2 to lock on enemy."* (1686).
  The step therefore requires a **continuous hold of logical action `~l2`**, plus *sensing* enemies for
  the counter to advance to 10.
* The mission asset is `ACT1_SPIDERSENSE_TRAINING.XEPACK`; its mission script (type 9, hash
  `0x89D0BB68`) contains the cut-scene strings `MPA_SST_Sense`, `MPA_SST_Intro`, `MPA_SST_Outro`
  (type 93 `.CUT` resources) and the NPC/actor names used by this block.

**Inference (not proven without a live run, but now much sharper than "a tutorial step"):**
the 17:31 freeze (`fe_flags=0/1`, curtain up, flat input) happens on this step. Two mechanisms fit the
logs and the asset data:

1. **Port gate** — flag B (`0x82DBBD56`) is mapped to the port's `kLoading` state, which drops all
   touch except Continue/Back (`src/touch/state.cpp`). While the curtain is up, the player can neither
   *finish the L2 hold* nor press anything else, and the tutorial counter never advances. `Curtain_Hide`
   is only called from sense teardown, and sense state 1 has no hide path; the 60 s `EndSense`
   fallback had not elapsed when the log ended (25 s).
2. **Content/input mismatch** — `~l2` is a *hold*; if the port's touch mapping produces a discrete
   press (or the "sense" action is not mapped to a holdable control), the `Thugs Sensed` counter cannot
   reach 10, so the mission never issues the next objective, and the sense controller keeps the
   curtain up.

Either way the fix is on the *port* side (deliver a real, releasable L2/sense hold and do not map the
sense curtain to `kLoading`), not a shipped-code flag poke. A live test that distinguishes them:
start the mission, hold the on-screen sense control for ~5 s and watch whether `fe_flags`
(`0x82DBBD56`) clears and the objective counter increments (see `docs/RE_INPUT_AND_MENUS.md` §8).

## 6. Regeneration

```bash
python3 scripts/pack/xepack.py game/packs/GLOBALTEXT_ENGLISH.XEPACK extract /tmp/gt --names
python3 scripts/pack/lang.py /tmp/gt/005-*.bin docs/re_lang_english.tsv
```

`scripts/pack/lang.py` writes `index<TAB>offset<TAB>length<TAB>text`, escapes tabs/newlines, and
validates both the record stream and the trailing length table (`length_table=OK` on stderr). The
committed TSV has the header line `# index  lang_offset  length  text`; `lang_offset` is relative to
the start of the `.LANG` resource (add the resource's stream offset, `0x74590` for this pack, to get
an absolute offset into the pack stream).

## 7. Other language packs

`GLOBALTEXT_FRENCH/GERMAN/ITALIAN/SPANISH.XEPACK` have the same layout (same string count and offsets;
text differs). The non-English tables are useful as a cross-check for the *semantic* id of a label
(e.g. a UI row that is a placeholder in English can be identified from a language with different
wording), but all indices match English.

## 8. Open questions

1. Which string ids the menu code actually requests: `RE_UI_SYSTEM.md` §7.2 has the loader
   (`0x825E4C40`, `*(*(0x82DBE214))+152`) but the runtime `id → index` build is not mapped yet. Logging
   the id passed there in one menu open would settle it.
2. Are there multiple `.LANG` sections (the first string is a section title `GT ERROR TEXT ENG XBOX`)?
   The 5050-record array is flat and the trailing length table is flat; sections are likely logical,
   not structural.
3. `~yoyo`, `~modifier`, `~number`, `~counter` are rare tokens — find the glyph/widget that consumes
   them (they are probably the "advanced combat" tutorial entries, not shipped UI labels).
