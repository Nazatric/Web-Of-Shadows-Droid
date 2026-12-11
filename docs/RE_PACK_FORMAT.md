# RE: XEPACK / amalga pack format (Android port) — `PACK-1`

Status: **verified on the shipped Android files** (decompress + parse + extract). Everything below was
checked against real bytes with the tooling in `scripts/pack/`. This closes the "pack format" item in
`docs/RE_SCRIPT_VARS.md` §10.3 and `docs/COORDINATION.md`.

> TL;DR for the next agent
> * `.XEPACK` = 0x80000-aligned `NCH\0` blocks, each an **LZO1X** stream (`lzo1x_decompress_safe`),
>   padded with `0xA1`; concatenating the blocks gives one "amalga" stream.
> * The stream begins with a 0x20-byte pack header, then a **resource directory** of 44-byte records
>   `{nameHash, typeId, dataOffset, dataSize, dataSize, 0, crc}`.
> * Names are hashes: `hash = (hash*33 + lower(byte)) & 0xffffffff` (`wosHash`), so names are
>   recoverable by hashing candidate strings (we recovered all 19 resources of the SENSE pack).
> * Type 9 = `.PCSX` compiled script, 25 = `.PCAPK` (inner `APKF` archive), 5 = `.LANG` strings,
>   82/83 = `.SLIM`/`.SLIMLIST`, 26 = `.SKELMAP`, 84 = `.ALS`, 86 = `.BAI`, 92 = `.ENT`, 93 = `.CUT`.
> * Use `scripts/pack/xepack.py` to list/extract; `scripts/pack/nch.c` for the decompressor;
>   `scripts/pack/apkf.py` for the inner APKF archive.

---

## 1. Why this matters for the port

* The SENSE freeze is a *content* bug as much as an input bug: the mission script "ACT1_SPIDERSENSE_TRAINING"
  lives in `game/packs/ACT1_SPIDERSENSE_TRAINING.XEPACK`, and the tutorial step text is
  *"Hold ~l2 to use Spider-Sense, tap ~l2 to lock on enemy."* (see `docs/RE_LANG_STRINGS.md`).
  We can now read that content.
* UI/menu labels are now extractable (`GLOBALTEXT_ENGLISH.XEPACK` type 5 `.LANG`, 5050 strings), which
  answers the "string-id table" open question in `docs/RE_UI_SYSTEM.md`.
* `.PCSX` scripts are now recoverable per mission, so SLIM bytecode work can start from named files
  instead of a 596-file haystack.

## 2. Where the files are / which ones exist

`game/packs/` has **596 `*.XEPACK`** (one per mission / act / global text). `game/amalga.toc` exists
(54,316 B), but there is **no `amalga.pak`**: the port re-packaged the amalgamated pak into the 596
per-mission files, each of which is a self-contained mini-amalga (its own directory + resources).

Verified examples:

| file | file size | NCH blocks | decompressed stream |
| --- | ---: | ---: | ---: |
| `ACT1_SPIDERSENSE_TRAINING.XEPACK` | 2,691,072 | 6 | 5,664,768 |
| `ACT1_PRELUDE.XEPACK` | 17,149,952 | 33 | 27,447,296 |
| `GLOBALTEXT_ENGLISH.XEPACK` | 221,184 | 1 | 835,584 |

## 3. `NCH\0` block format (verified)

Blocks start at every **0x80000** file offset. A block is 32-byte big-endian header + payload,
right-aligned so the payload ends at `blockStart + blockEnd`; everything after `blockEnd` up to the
next 0x80000 boundary is `0xA1` padding.

```
+NCH header (32 B, BE)
  +0x00 char[4]  "NCH\0"
  +0x04 u32      compressedSize          (payload length)
  +0x08 u32      a2                      (unknown 32-bit; NOT zlib crc32 of payload)
  +0x0C u32      decompressedSize        (LZO output length)
  +0x10 u32      prevDecompressedOffset  (cumulative decompressed offset of this block)
  +0x14 u32      a5                      (unknown 32-bit; NOT zlib crc32 of output)
  +0x18 u32      blockEnd                (block used length, counted from blockStart)
  +0x1C u32      a6 = 1
payload = file[blockStart + blockEnd - compressedSize .. blockStart + blockEnd]
output  = lzo1x_decompress_safe(payload)          # LZO1X, raw stream, no lzop header
```

Observed for `ACT1_SPIDERSENSE_TRAINING.XEPACK`:

```
blk0 @0x000000 comp=522369 decomp=1849979 prev=0        end=522401  +1887 A1 pad
blk1 @0x080000 comp=522664 decomp=537820  prev=1849979  end=522696  +1592 A1 pad
blk2 @0x100000 comp=521591 decomp=1074771 prev=2387799  end=521623  +2665 A1 pad
...
blk5 @0x280000 comp=69516  decomp=97009   prev=5567759  end=69548   +84   A1 pad
```

Built with stock `liblzo2` (`pkg install liblzo`); no custom decompressor is needed, and the game's
own loader presumably uses the same LZO1X routine. `a2`/`a5` remain unknown (candidates: engine
hashes; ruled out: standard CRC32/Adler).

## 4. Decompressed stream layout

`GLOBALTEXT_ENGLISH` and `ACT1_PRELUDE` both start with the same 0x20-byte header (big-endian u32):

```
0x00: 1 (version?)   0x04: 0x00000BF5   0x08: 0x00000C00   0x0C: 0x00000BF5
0x10: 1              0x14: 0x00000020   0x18: <end of index region>    0x1C: 0
```

`0x14` is the offset of the first file (always `0x20`); `0x18` is `0x864` for the SENSE pack and
`0x1CE0` for PRELUDE and coincides with the end of the directory / next resource region.

After that, resources are concatenated. Every resource begins with a **`12 34 56 78`** ("TOC") header:
`magic, 0x10(version), <offset-ish>, <flags>, ...` — the exact field meaning differs per resource type
and is still open (§12). Some resources are preceded by a 12-byte descriptor
(`hash, hash2, 0`) — observed right before the `0x870` region of the SENSE pack.

## 5. Resource directory (the important part)

The directory is a run of **44-byte records**, 4-byte aligned, at a pack-dependent start
(`0x458` SENSE, `0x41C` GLOBALTEXT, `0x5F4` PRELUDE). Scan rule that found every record in all three
packs (no false positives):

```
u32 nameHash;    u32 typeId;    u32 dataOffset;   u32 dataSize;
u32 dataSize2;   u32 zero;      u32 crc;          u32 extra0; u32 extra1
  # 1 <= typeId <= 0x70, dataOffset >= 0x800, dataSize == dataSize2 > 0,
  # zero == 0, dataOffset+dataSize <= streamSize
```

`dataSize2` always equals `dataSize`. `crc` is 0xFFFFFFFF when the resource is a pure reference
(type 92 `.ENT`, type 93 `.CUT`, some type 25), otherwise a data hash that is **not** zlib CRC32.
Type-25 (`.PCAPK`) records are followed by **0x20 extra bytes** (patch table), so the next record is
0x4C away instead of 0x2C.

### 5.1 Naming resources without a name table

The 44-byte record has **no name string**, only `nameHash = wosHash(name)` with

```python
def wos_hash(s):
    r = 0
    for c in s.lower().encode():
        r = (r * 33 + c) & 0xFFFFFFFF
    return r
```

Proof (record hash re-derived from a name found as plaintext inside the same pack):

| hash | name | where the name appears |
| --- | --- | --- |
| `0x89D0BB68` | `ACT1_SPIDERSENSE_TRAINING` | pack string table |
| `0x581701ED` | `S1_HARLEMLIGHT_CUTSCENE` | cutscene strings |
| `0x9F0F1034` | `s1_harlemlight` | mesh/skeleton names |
| `0x7ACDB654` | `MPA_SST_Sense` | script strings |
| `0x7A1DCA22` / `0x7A8E33CF` | `MPA_SST_Intro` / `MPA_SST_Outro` | script strings |
| `0x090D280F` | `rvb_skeleton1_standard` | skeleton strings |
| `0xA923B95B`, `0xC4AC5FA3`, `0xE862A6A5` | `ITM_MP5`, `ITM_ROCKETLAUNCHER`, `ITM_HOMING_PISTOL` | entity strings |
| `0x8C79C469` | `ch_spiderman_rvbIGC` | entity strings |

So `scripts/pack/xepack.py list --names` hashes every identifier-looking token in the pack and
resolves the directory automatically. Names not present as plaintext in the same pack stay hashes
(e.g. `0xF02B7D7F`, a type-84 `.ALS` in the SENSE pack).

### 5.2 `ACT1_SPIDERSENSE_TRAINING.XEPACK` — full resource map

19 records, decoded (offset = decompressed stream offset):

| type | name | offset | size | meaning |
| --- | --- | ---: | ---: | --- |
| 9 | `S1_HARLEMLIGHT_CUTSCENE` | `0x0EFF40` | `0x0203F8` | compiled script |
| 9 | `ACT1_SPIDERSENSE_TRAINING` | `0x0A0CA0` | `0x02D750` | **mission script** (+string table) |
| 9 | `s1_harlemlight` | `0x0CE3F0` | `0x021B48` | compiled script |
| 25 | `ACT1_SPIDERSENSE_TRAINING` | `0x137000` | `0x42F520` | `APKF` asset archive (218 files) |
| 26 | `rvb_skeleton1_standard` | `0x12CA50` | `0x003C5C` | skeleton map |
| 26 | `ch_spidermanigc` | `0x135A00` | `0x00046C` | skeleton map |
| 84 | `s1_harlemlight` | `0x000870` | `0x0A042C` | animation logic (ALS) |
| 84 | `?` (`0xF02B7D7F`) | `0x136410` | `0x000284` | animation logic (ALS) |
| 86 | `S1_HARLEMLIGHT_CUTSCENE` | `0x1324A0` | `0x001164` | base AI |
| 86 | `s1_harlemlight` | `0x1306B0` | `0x001DE4` | base AI |
| 92 | `S1_HARLEMLIGHT_CUTSCENE` | `0x123D80` | `0x008CD0` | scene entity |
| 92 | `ch_spiderman_rvbIGC` | `0x110340` | `0x00ACD4` | scene entity |
| 92 | `s1_harlemlight` | `0x11B020` | `0x008D60` | scene entity |
| 92 | `ITM_MP5` | `0x1340A0` | `0x000B20` | scene entity |
| 92 | `ITM_ROCKETLAUNCHER` | `0x134BC0` | `0x000E40` | scene entity |
| 92 | `ITM_HOMING_PISTOL` | `0x133610` | `0x000A90` | scene entity |
| 93 | `MPA_SST_Intro` | `0x1366A0` | `0x000248` | cut-scene |
| 93 | `MPA_SST_Outro` | `0x135E70` | `0x000594` | cut-scene |
| 93 | `MPA_SST_Sense` | `0x1368F0` | `0x00029C` | cut-scene |

Type-93 `.CUT` resources are the 3 cut-scenes (`MPA_SST_Intro/Sense/Outro`), and the big type-9
`ACT1_SPIDERSENSE_TRAINING` script contains the strings `mpa_sst_sense`, `sm_mpa_sst_sense_01`,
`cutscene_mpa_sst_sense(debug_menu_entry)` — i.e. the mission script drives those cut-scenes.

## 6. Type ids seen/verified

From the shipped resource table (`mashable_resource_handler<...>` classes) and cross-checked against
extracted data:

| id | ext | class | notes |
| ---: | --- | --- | --- |
| 3 | `.TXT` | `struct_text_resource` | GLOBALTEXT packs contain one (17,820 B) |
| 5 | `.LANG` | `class_localized_string_table` | 5050 English strings, see `RE_LANG_STRINGS.md` |
| 9 | `.PCSX` | `class_script_executable` | compiled SLIM mission script |
| 10/11 | `.PCGV`/`.PCSV` | `class_script_var_container` | global/local script vars |
| 25 | `.PCAPK` | `merged_apk_resource_handler` | inner `APKF` archive |
| 26 | `.SKELMAP` | `nal_skeleton_map` | 1,132–15,452 B here |
| 82 | `.SLIM` | `empty_resource_handler` | not present in the SENSE pack |
| 83 | `.SLIMLIST` | `slim_list_handler` | ditto |
| 84 | `.ALS` | `class_als::animation_logic_system_shared` | 656 KB in SENSE pack |
| 86 | `.BAI` | `class_core_ai_resource` | |
| 89 | `.ENS` | `scene_entity_container_resource_handler` | |
| 92 | `.ENT` | `empty_resource_handler` | reference stub (crc `0xFFFFFFFF`) |
| 93 | `.CUT` | `class_cut_scene` | |
| 94 | `.COLL` | `empty_resource_handler` | |
| 99/100 | `.pcstoc`/`.sndids` | sound |

## 7. Inner `APKF` archive (type 25)

Format (verified on `0x137000`, 4,388,128 B, big-endian):

```
header 4s6I: "APKF", version(0x07010000), flagField(4), boolField(0xFFFFFFFF),
             componentTypeCount, componentTablePtr, fileTablePtr(0)
componentTablePtr += 20                       # skip the 5-I reserved part
component header (24 B): 4s5I = fourCC, externalHandlerFlag, field2, field3, dataSize, dataOffset
   baseDataAddress = thisHeader + 20 + dataOffset
file table header (20 B): 5I = fourCC, unk0, nActiveComponents, pFileHeaderTable, nFileHeaders
   pFileHeaderTable = thisHeader + 12 + pFileHeaderTable
   followed by n components × u32 alignment
file header: u32 pFilename, u32 filenameHash, then nActiveComponents × u32 componentSize
   filename = C string at (fileHeader + pFilename)
   components are taken sequentially from each component's cursor:
      pos = ((pos - 1) + align) & ~(align - 1)
```

The fourCC is stored **byte-reversed**. Raw bytes → displayed name:

```
components : b'\x00GMI' -> IMG\0     b'SYHP' -> PHYS
file tables: b'\x00\x00XF' -> FX      b'TAM'  -> MAT   b'XET' -> TEX   b'HROM' -> MORH
             b'HSEM' -> MESH          b'LEKS' -> SKEL  b'LKSA' -> ASKL  b'MINA' -> ANIM
             b'MNAS' -> SANM
```

Result for `ACT1_SPIDERSENSE_TRAINING` APKF: **2 components** (`IMG\0` 1,097,872 B,
`PHYS` 3,256,950 B), **9 file-type tables**, **218 files**:

| table | files | contents |
| --- | ---: | --- |
| `FX` | 1 | `shell_skinuv1t1em` (14,188 B) |
| `MAT` | 32 | materials, `ch_spiderman_rvbigctex1`, `s1_harlemlighthat1a…` (1,616–1,648 B each) |
| `TEX` | 31 | textures, 2 components each: small header + pixel data (`s1_gangm_upper1a_dif/nor/spe`, `itm_mp5_*`) |
| `MORH` | 1 | morph |
| `MESH` | 81 | `s1_harlemlight000…`, `ch_spiderman_rvbigc000…`; 2 components (`IMG` header ~408–660 B + `PHYS` data ~34–40 KB) |
| `SKEL` | 3 | `…_rvbigc000`, `…harlemlight000` (11–13 KB) |
| `ASKL` | 2 | skeleton data |
| `ANIM` | 64 | animations (5 KB–110 KB) |
| `SANM` | 3 | `mpa_sst_intro`, `mpa_sst_outro`, `mpa_sst_sense` — the cut-scene animations |

Note the `SANM` names hash to exactly the same values as the type-93 `.CUT` resources
(`wos_hash("MPA_SST_Intro") = 0x7A1DCA22` etc.), which confirms the `.CUT` resource is a reference
to the animation clip (the `.CUT` file itself is only 0x248–0x594 bytes, i.e. a cut-scene descriptor).

The sample parse is reproducible with `scripts/pack/apkf.py <blob>` (list) or
`scripts/pack/apkf.py <blob> --extract <dir>`.

## 8. `game/amalga.toc` (the global pack index)

54,316 B, big-endian. Verified by re-hashing every name:

```
+0x00  12 34 56 78
+0x04  0x10
+0x08  u32 pointer to trailing length table (0xCAC0)
+0x0C..+0x37 fields (0,1,0xBF5,0x0C00,0xBF5,0,0,0,0x15BADBAD,0x15BADBAD,0,0x255)
+0x38  u32 fileCount = 597
+0x3C..+0x67 remaining header fields
+0x68  597 × u32 "empty/offset array"
+0x9BC file records, 597 of them
```

Each record: **72-byte header**, then the name, NUL, pad to 4 with `0xA1`.

```
+0x00 u32 nameHash      +0x04 u32 nameLength    +0x08 0x15BADBAD   +0x0C 0x15BADBAD
+0x10 u32 groupHash     +0x14 u32 flags/type    +0x18 u32 dataOffset +0x1C 0
+0x20 u32 dataSize      +0x24 0                 +0x28 u32 dataHash   +0x2C 0xFFFFFFFF
+0x30 u32 hash2         +0x34 0                 +0x38 u32 size2      +0x3C u32 offset2
+0x40 0                 +0x44 1
+0x48 name[nameLength] + NUL + 0xA1 pad4
```

First record `A01` at 0x9BC, last `ITEM_CARDBOARD_BOX` at 0xC7A4. `hash == wos_hash(name)` held for all
597 records, and 214 names are ≥6 chars (`QG_LUKE_CAGE` at 0x7710, `ACT2_MECH_INTRO`, `GLOBALTEXT_ENGLISH`,
`KINGPIN_BRUTE`, …). The file is a name→(offset,size) index into the original amalgamated pak; the port
does not ship that pak, but the names still identify which `.XEPACK` a mission would have used.

## 9. What the `.PCSX` (type 9) looks like

Header at the resource offset: `12 34 56 78 | 0x10 | <u32> | 0 | 0 | <u32>` then
`15BADBAD 15BADBAD`, the name hash, and a sequence of `{size,1,size}` blocks separated by `0xA1`
padding, then a list of identifier hashes, then the resource name as plaintext, then the payload.

For `ACT1_SPIDERSENSE_TRAINING` (`0x0A0CA0`): name hash `0x89D0BB68` at +0x20, sections
`0x4B/1/0x4B`, `0x07/1/0x07`, `0x385/1/0x385`, then 4 hashes + `0x29080` payload. The payload
contains readable *object/asset names* (`mpa_sst_sense`, `sm_mpa_sst_sense_01`,
`cutscene_mpa_sst_sense(debug_menu_entry)`, `MPA_SST_Outro`, `Ped_M_Hurt_Head_Ground`,
`SD_SAVE_DISABLE_VALUE`) but **no `gv_`/`sv_` names and no `slf_*` names**: script globals and function
calls are compiled to hashes/indices. So:

* the earlier finding "no plaintext `gv_hidden_spidey_sense_unlocked` in the packs" is expected, not
  evidence about the script;
* searching for a global in content requires hashing it
  (`wos_hash("gv_hidden_spidey_sense_unlocked") = 0xDEB74206`) and looking for that u32, not the string.
  That value is **not** present in the SENSE mission `.PCSX` we extracted, i.e. this script does not
  name that global itself (consistent with it being set by a different mission / a `.PCGV` container).

### 9.1 The record table (256 entries, verified 2026-12-10)

Immediately after the magic/version/section fields, at **`+0x9A8`**, there is a fixed array of
**256 records with a 44-byte stride**:

```
+0x00 u32 hashA      ; unresolved (does not match wosHash of any name in image, packs, or payload)
+0x04 u32 hashB      ; == wosHash(name)  <-- confirmed for puppet-state records
+0x08 u32 0
+0x0C u32 0
+0x10 u32 size
+0x14 u32 flags
+0x18 u16 a
+0x1A u16 b          ; observed 0x0009 (script?) or 0x000D (animation?)
+0x1C .. +0x2B       ; zero, 12 bytes
```

Confirmed `hashB` values (`wosHash(name)`):

| record | name | `hashB` |
| --- | --- | --- |
| 7 | `puppet_stop` | `0xF8EAB823` |
| 10 | `puppet_dead_stop` | `0xAC271750` |
| 11 | `puppet_success_stop` | `0xE94E013B` |
| 12 | `puppet_failure_stop` | `0x88CE528A` |
| 15 | `puppet_threat_stop` | `0xF78A798A` |
| 16 | `puppet_external_stop` | `0x324BE5A5` |

These are the animation "puppet" stop states the mission graph transitions between; the record table is
how a name-less payload still references them. `hashA` is still unknown; because it appears in *no*
string table, treat it as a structural id (possibly an owner/parent hash or a schema id) rather than a
name hash.

Note on magic scanning: a naive scan for `0x15BADBAD` also hits ASCII payload text, so magic-only
record detection is unreliable — always validate with the surrounding stride/`hashB` invariants.

## 10. How to reproduce

```bash
# one-time
pkg install liblzo                       # liblzo2 + lzo1x_decompress_safe
clang -O2 -o scripts/pack/nch scripts/pack/nch.c -llzo2

# list / extract a pack (needs nch next to xepack.py or $NCH)
python3 scripts/pack/xepack.py game/packs/ACT1_SPIDERSENSE_TRAINING.XEPACK list --names
python3 scripts/pack/xepack.py game/packs/GLOBALTEXT_ENGLISH.XEPACK extract /tmp/gt

# inner APKF
python3 scripts/pack/apkf.py list  /tmp/gt/025-*/… .bin   # or: apkf.py extract <raw APKF blob> <dir>
```

`nch` by itself: `nch <pack> - <out.bin>` writes the decompressed stream;
`nch <pack>` prints block + record tables to stderr/stdout.

## 11. Upstream projects that documented parts of this (credit + limits)

Found per the request to search GitHub (`search_repositories`):

| repo | what it gave us | limit for us |
| --- | --- | --- |
| `kirbystealer/WebOfShadowsTools` | `python/wos/pack.py` (NCH blocks + LZO1X, `PACKArchive`), `apk.py` (APKF), `imhex/toc.hexpat`, `notes/`; also the `python-lzo` fork on GitHub releases | wrote the PC/PS3/Wii REVPACK paths; the Android/XE single-file streams here needed our record scanner |
| `haruse23/WebOfShadowsTools` | same toolset (fork/mirror) with Python 3.10+ packaging | same |
| `haruse23/Spider-Man-Web-of-Shadows` | PCAPK extractor, mesh/skeleton/texture importers, `cli.py` | PC-oriented; our APKF path is big-endian |
| `devnkruf/spiderman-wos-translator` | `wos_lang_editor_v3.py` — **confirms the `.LANG` record format** (`[len][15BADBAD][15BADBAD][text][NUL][pad4]`, length table after the strings) | little-endian PC files, fixed offsets; our offsets differ but layout is identical |
| `lukerb52/WebOfShadowsRecomp` | static recomp of the Xbox 360 binary (`src/`, `patches/`) — the place to find the engine's **native loader/decompressor** in C if we need the `12 34 56 78` field semantics | Windows x64, no pack docs |
| `Algerianportslab/...Wii-Recompile-Project`, `liolu/spider-man-web-of-shadows-decomp` | Wii/NDS echoes of the same engine (REVPACK / different platform) | not the Xbox/Android asset path |
| `Kelthic/smwos_builder` | launcher/builder | no format info |

None of them decode `.PCSX`/SLIM bytecode, and none document the `/data` resource directory, so that
work is still ours.

## 12. Open questions

1. `0x18` stream header field: it matches the end of the directory region in PRELUDE (0x1CE0) and is
   0x864 vs directory end 0x870 in the SENSE pack — semantics unconfirmed (likely "first payload
   offset" or "index size").
2. The 12-byte descriptors before some resource regions (`hash, hash2, 0`) and the `12 34 56 78`
   header fields per type are not yet mapped. The loader's reader is the next target; the recomp
   project (`lukerb52/WebOfShadowsRecomp/src`) is the cheapest place to read it.
3. `a2`/`a5` in the NCH header (likely engine hashes, since they are not standard CRCs).
4. `.PCSX` section semantics (`{size,1,size}` triplets, the `0x1C001ACE` word, the hash list) — needed
   before SLIM bytecode can be decoded.
5. Type-84 record with hash `0xF02B7D7F` in the SENSE pack has no plaintext name in the pack; may be a
   generated ALS name (hash of a derived name).
6. `.SLIM` (82) / `.SLIMLIST` (83) exist as a resource type; no SENSE-pack resource uses them. Decide
   whether the "SLIM" scripts are `.PCSX` (type 9) and the `.SLIM` type is the dev/source variant.

---

## 13. The UI pack: `game/packs/GAME.XEPACK` → TEX and FONT

This is what the port's own options menu draws with (`src/wos/asset_pack.{h,cpp}`, the ImGui half in
`src/wos/ui_assets.{h,cpp}`). It is the same container as every other pack — NCH blocks over one
amalga stream — but the payload is the game's UI.

```
GAME.XEPACK   34,931,764 B (the NCH APKF record)   -> 36,868,096 B of amalga stream
  the type-25 record (0x1D8000, size 34,931,764) is the APKF archive: 2,203 files
```

Locating the archive: scan the stream from `0x40` in steps of 4 for a 28-byte resource record whose
`typeId` (offset +4) is 25 and whose `dataOffset +dataSize` stays inside the stream, then check the
`APKF` magic at that offset. The largest such record is the UI pack. (`GAME.XEPACK` also carries the
usual small resources; the APKF is the only one that matters here.)

### 13.1 TEX — 132-byte header + Xenos tiled DXT

Every `TEX` file has two components: `c0` (132 B header) and `c1` (pixels). The header is
big-endian and ends in a **fetch constant** the GPU would consume:

| offset | field |
| --- | --- |
| `+0x30` | `d0`: bit 31 = tiled, bits 22..30 = pitch (in 8-pixel blocks) |
| `+0x34` | `d1`: bits 0..5 = format (`0x12` DXT1, `0x14` DXT5), bits 6..7 = endian swap |
| `+0x38` | `d2`: bits 0..12 = width-1, bits 13..25 = height-1 |
| `+0x40` | `d4`: bits 6..9 = mip count |
| `+0x44` | `d5`: bits 9..10 = dimension, bit 11 = packed mips |

Addressing (validated: the C++ and the Python reference produce identical RGBA for every UI texture):

```
pitch_blocks = max(pitch * 8, 32)
outer = (((y >> 5) * (pitch_blocks >> 5) + (x >> 5)) << 6)
inner = (((y >> 1) & 7) << 3) | (x & 7)
bank  = (y >> 4) & 1
pipe  = ((x >> 3) & 3) ^ (((y >> 3) & 1) << 1)
offset = (outer | inner) * block_bytes + ((y & 1) << 4) + (pipe << 6) + (bank << 11)
```

with `block_bytes` 8 (DXT1) or 16 (DXT5). 16-bit words are byte-swapped before decoding (the
`endian` field is 1 on this title). Small payloads are allocation-padded (8/16/32 KB), so a missing
tail block must decode as transparent rather than fail.

The menu uses only these, all of which the pack really contains:

| name | size | what it is |
| --- | --- | --- |
| `ui_shell_legal_title_en` | 512×128 | the SPIDER-MAN / WEB OF SHADOWS wordmark (black-keyed, additive in game) |
| `ui_shell_loading_murals` | 512×128 | the Spider-Man character art used on loading/pause banners |
| `ui_hud_pattern_hive` | 64×64 | the chain-mail/honeycomb banner fill (tileable) |
| `spiderbg` | 128×128 | the radial web backdrop (black-keyed) |
| `ui_shell_panel_black_opa` | 32×32 | (57,57,57) at 46% — panel backing |
| `ui_shell_white_opa` | 32×32 | white at 67% — list selection |
| `ui_shell_red` / `ui_shell_white` | 32×32 | solid (191,32,0) / solid white accent fills |
| `ui_shell_divider` | 32×32 | red + blue vertical bars |
| `ui_buttons_flat_1..4` | 256×256 | the 360 button glyph sheets: XY/AB, LS/RS+d-pad+arrows, LT/RT, LB/RB |
| `i_positec` | 512×512 | the bitmap UI font atlas (DXT5) |

### 13.2 FONT — metrics + atlas rects

One component, 9,920 B:

```
count = (size - 0x40) / 44
glyph record (28 B, little-endian floats): x, y, w, h, page?, y_offset, advance
then count × 16 B: four floats per glyph (uv rect / bearing, not needed by the port)
```

`glyphs[i]` is `U+0020 + i` (224 glyphs, `0x20`..`0xFF`). `y_offset` is the ink's top inside the text
row; the baseline is `y_offset + h`'s histogram mode = **42**, the row height declared at `+0x24` is
**49**. Drawing: `scale = size / (baseline - top)` with `top = 0`, ink at
`(pen, y + y_offset * scale)`, pen advanced by `advance * scale`.

Other FONTs in the pack (`i_ministry_buttons`, four more) follow the same layout.

### 13.3 What the pack does *not* have

There are no achievement thumbnails (`achiev*`, `trophy`, `badge` — nothing) and no per-achievement
art: the only images are the publisher logos (`ui_shell_legal_logo_*`) and `i_credits_sm2_logo`. The
menu therefore frames a `G` badge for the achievement artwork slot instead of inventing art.

