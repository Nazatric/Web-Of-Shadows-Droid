# AI handoff — Spider-Man: Web of Shadows, Android arm64 port

> **Live coordination notice (2026-12-08 12:0x, agent-A):** agent-B is away (~7 days), so agent-A
> owns every unit; see the "solo mode" note at the top of `docs/COORDINATION.md`.
> Read `docs/COORDINATION.md` before you start a unit — it carries the claims table and the answers
> queue. Status: `UI-1` **done** (`docs/RE_UI_SYSTEM.md` + `docs/re_vtables_ui.txt`),
> `INP-0` done (`docs/RE_INPUT_AND_MENUS.md`), `SCRIPT-1` **done** (`docs/RE_SCRIPT_VARS.md`).
> Two corrections landed with `SCRIPT-1`, please read them before touching the SENSE work:
> 1. `0x82DBBD56` is **not** a loading flag. Its only setter is `Curtain_Show 0x82606BE8`, whose only
>    caller is `BeginSense 0x82739B88` — it is the **Spider-Sense curtain**. Loading uses flag A
>    `0x82DBBD55` plus the load mask. `src/hooks/game_state_model.cpp:54` mapping flag B to
>    `kLoading` is therefore what discards the touch input the sense tutorial may be waiting for.
> 2. The confirm gate in `RE_UI_SYSTEM.md` §7.3 had the globals address as `0x82D687D4`; that was a
>    typo for **`0x82D587B4`** (the port's `kProfileGlobalsAddr`, now fixed in that doc too). The
>    chain is `*(0x82D587B4)` → `+0x1B8` (`OptionWrapper*`) → `0x826C5390` → `*(wrapper+4)+0xD6`.
>    The movie/cutscene early-out just before it reads a *different* global, `0x82DBE214`.
>    Also verified: `0x82D587B4` is the **app/game singleton** (ctor `0x828B2188`, stored `0x822EDD14`,
>    cleared `0x822ED66C`), and the pad poll `0x8290B728` returns early while it is 0 — so log it
>    alongside `input_mgr+0x7FE`. The wrapper (`+0x1B8`) is null-checked; only a non-null wrapper
>    with a 0 byte at `*(wrapper+4)+0xD6` blocks confirms.
> `RE_SCRIPT_VARS.md` has the five independent curtain-hide paths, the sense controller state
> machine (player `+0x3FC`), and a read-only instrumentation plan (§9) that settles the remaining
> ambiguity in one build. Highest-value open unit: the `NCH\0` mission-pack format, which is the
> only way to see the script that is supposed to stop the sense.

## Gemini 4 Hydrogen — 2026-12-06 Session Handoff (READ THIS FIRST!)

Hi — I am **Gemini 4 Hydrogen**, and here is what I investigated, verified, and changed right after reading `LOGS/Spiderman Web Of Shadows_001.log` (recorded on build `ab88e35` at `2026-12-06 12:31–12:39`):

### What I found in `001.log` + Ghidra 12.2 ARM64 + `llvm-objdump`

1. **The `job=0x0090F810` (`step=0x826786B8`, `vt=0x8204DD98`) load job runs 104 ordered sub-tasks:**
   - `0x82676a78` (constructor of `vt=0x8204DD98`, called from `0x8269f7c8`) allocates 104 20-byte sub-task items at `job+0x4C .. job+0x1E8` (`item[i]` vtables `0x8204D3E8` .. `0x8204D928`).
   - `0x826786B8` loops `i = 0..103` calling `0x826768d0(item[i], 0, owner)`, stopping on the first `item[i]` whose step returns non-zero (`!= 0`), and checking an elapsed-time limit `0x8290ae50(owner) < *(float*)(owner + 8)` (`mftb` at 50 MHz).
   - Inside `0x826768d0`, it iterates `cursor = item+0x10` across `table = *(job+0x2C)` (`0xFAFF6030`), calling `item->vt[2](item, 0, arg, owner)`.
   - Scanning all 104 `vt[2]` methods (and verifying key ones with Ghidra 12.2 ARM64 `analyzeHeadless` + `linux_arm_64/decompile` inside `proot-distro`):
     - Almost all of the 104 slots are synchronous and return `0`.
     - Only **slots `25` (`0x826ab1e0`), `26/27` (`0x826a8360` -> `0x82920d48`), `102` (`0x826b89d0`), and `103` (`0x826b8a28`)** can return `1` ("not ready yet"), plus **`89` (`0x826b9580`)** / **`90` (`0x826b3e00`)** which lock graphics/resource mutexes.
     - Critically, **`0x82920d48` (slots 26/27)** checks **`*(0x82F6CAB4)`** (a global GPU/frame retirement counter incremented by `0x82939378` (`D3DDevice::Present`) and `0x82925480`/`0x829254c8` (`D3DDevice::BlockUntilIdle`)).

2. **Two `Vulkan Pipeline` threads froze `GPU Commands` for the entire 445-second `001.log` run!**
   - In `001.log`:
     - `12:31:52` (`t=1s` after `NEW GAME`): `23306:GPU Commands` ran (`91` ticks), and `mali-compiler` started (`28` ticks).
     - `12:31:53` (`t=2s`) onward: **`23306:GPU Commands` vanished completely (0 CPU ticks for the remaining 443 seconds)**!
     - `12:32:04..12:39:17`: the other 4 `Vulkan Pipelines` threads (`23321, 23322, 23323, 23326`) went idle, while **exactly two threads (`23324:Vulkan Pipeline` at ~98% CPU and `23325:Vulkan Pipeline` at ~97% CPU)** stayed pegged for **430+ seconds straight**!
   - Why this deadlocks GPU + potentially blocks guest loading:
     - `VulkanPipelineCache::EndSubmission()` (`refs/rexglue-sdk/src/gpu/xenos/vulkan/pipeline_cache.cpp:547`) waits unconditionally on `creation_completion_event_` until `creation_threads_busy_ == 0`.
     - There is no loop in `CreationThread` that could consume CPU without popping from `creation_queue_`, and `GPU Commands` is the only producer. Therefore **`23324` and `23325` appear trapped inside `CreatePipeline` -> `vkCreateGraphicsPipelines(...)` on Arm Mali-G720**, deadlocking `GPU Commands` in `EndSubmission()`.

3. **Bugs I fixed + diagnostics I added in this commit:**
   - **`src/hooks/game_state.cpp`**:
     - Fixed `DescribeJobList` buffer truncation (`char hex[16]` was truncating `" [job=%08X st=%u vt=%08X step="` at 15 chars, producing `[job=0090F810 826786B8]`; widened to `char hex[64]`).
     - Replaced `char io_text[64]` with `std::string io_text` so `REXLOG_INFO` stops printing trailing uninitialized stack bytes (`io_read=n/a...ys@zs...`) into the log.
     - Extended `DescribeLoadSlots` when `step == 0x826786B8` to dump `sub=DONE/104 i=FIRST_PENDING(st=.. vt=.. vt2=.. cur=C/END gpu=0x82F6CAB4)`.
   - **`patches/rexglue-sdk/0013-vulkan-pipeline-hang-diag.patch`**:
     - Tracks each `CreationThread`'s in-flight pipeline (`vs_hash`, `ps_hash`, `topo`, `geom`, `tess_mode`, `render_pass_key`), logs any pipeline compile `>= 500 ms`, and turns the silent infinite `Wait` in `VulkanPipelineCache::EndSubmission()` into a 2-second loop that logs `VulkanPipelineCache::EndSubmission stalled Ns waiting on K pipeline thread(s): [tN: vs=... ps=... topo=... geom=... tess=... rp=...]`!

4. **Confirmed on live device (`a365d8b`, CI run `47653409643`) & root-caused + fixed locally on Mali-G720:**
   - **Live diagnostic confirmation:** Immediately on `NEW GAME`, `EndSubmission()` stalled indefinitely (`80s+`) waiting on two pipeline threads both compiling `vs=7C5DD212BCC6B783 ps=6DDFACCD70F860DC (topo=4 geom=0 tess=0 rp=0x0000038E)` with `mali-compiler` pegged at 100% CPU, while guest load job `0x0090F810` sat at `sub=25/104 i=25 (cur=7/8)`.
   - **Root cause found with local Mali-G720 `vkCreateGraphicsPipelines` repro + shader dump:**
     - `shader_6DDFACCD70F860DC` (`214 KB` SPIR-V) has `34` labels, `0` backward jumps, and `0` loops, yet `SPIRVShaderTranslator` wrapped every shader with `label_addresses_ != empty` in a monolithic `while (true) { switch (pc) { ... } }` (`OpLoopMerge` + `35`-case `OpSwitch` dispatch loop).
     - `mali-compiler` exhibits exponential blowup on that `OpLoopMerge + OpSwitch(pc)` dispatcher pattern: `shader_BDB9B793` (`5` labels) took `644.9 ms`, `shader_8CC8ED77` (`10` labels) took `4293.1 ms`, and `shader_6DDFACCD` (`34` labels) hung `>80s`.
   - **Root-cause fix (`patches/rexglue-sdk/0014-spirv-acyclic-forward-cf.patch`):**
     - `Shader::AnalyzeUcode` now records `has_loop_or_backward_cf_` (true for `kLoopStart`/`kLoopEnd`/`kCondCall`/`kReturn` or any `kCondJmp` with `target <= cf_index`).
     - When a shader has labels and `!HasLoopOrBackwardControlFlow()`, `SPIRVShaderTranslator` lowers it as an acyclic structured forward-PC chain (`xe_var_forward_pc <= region_pc`, nested `OpSelectionMerge` post-jump tail guards, zero `OpLoopMerge`/`OpSwitch` dispatch loop).
     - Verified locally against `Mali-G720 MC7` via `$TMPDIR/vk_repro`: `8CC8ED77` dropped from **`4293.1 ms` -> `423.9 ms`** (`10x` faster) and `6DDFACCD` dropped from **`>80,000 ms` hang -> `756.7 ms`**.

5. **Environment notes (`rea`, Ghidra ARM64, `craft-anything`):**
   - **Ghidra 12.2 ARM64** native `analyzeHeadless` (`os/linux_arm_64/decompile`, OpenJDK `25.0.5.1`) works cleanly inside `proot-distro login ubuntu --shared-tmp`.
   - **REA (`rea` MCP)** is live via `rea-mcp` (Ubuntu proot) with Ghidra 12.2 & JADX healthy, **but** `open_binary` rejects WOB's `wos_pe.exe` (`COFF machine 0x01f2`, Xbox 360 PPC BE). Use `analyzeHeadless` `-processor PowerPC:BE:32:default` + `llvm-objdump` for WOB guest code.
   - `storytold/craft-anything` is not installed/configured in `mcp_config.json` (`rust-anything` is in `settings.json`).

6. **What to do next:**
   - Install & test the APK built from the commit containing `0014-spirv-acyclic-forward-cf.patch` on the phone through `NEW GAME` -> `LOADING...` -> gameplay, checking `LOGS/Spiderman Web Of Shadows_001.log` to verify loading finishes cleanly and reaches gameplay.

---

Written at the end of a session on 2026-12-05, updated 2026-12-06. Read this first, then
`docs/RE_CONTROLS.md`.
If you are another AI: yes, a previous AI worked here; this file and the zip next to it are the
record of what it found and changed. Do not redo the reverse engineering from scratch.

---

## 1. TL;DR

- Repo: `Nazatric/Web-of-shadows-android`, branch **`android-port`**, HEAD **`9397d78`** (first
  session: `433bd47` touch, `581b1bb` docs, `8d3c9af` CPU diagnostic; second session: `c03e350`
  menu steps + thread/slot diagnostics, `8a00561` prompt legend (reverted later), `9397d78` measured
  menu grid).
- The port runs: launcher, ISO extraction, Bink intro, menus, in-engine cutscene, and it renders.
  The Mali black-screen bug is fixed (`aec32e8`).
- The one big blocker: **`NEW GAME` → `LOADING…` does not reach gameplay.** The title sits at
  `load state=4 sub=0 mask=0x8`, burns 4-6 host cores and reads ~3 KB/s. The build at `9397d78`
  logs, once a second, the busiest host threads by CPU and every load slot's job state
  (`jobs=9:…`). **That log is the next thing to read**; §6b explains what each value means.
- Touch: the menu row geometry was measured from a recording and fixed at `9397d78` (a tap on NEW
  GAME used to land on LOAD GAME) and menu steps can no longer be dropped. Still needs a device
  confirmation. The temporary touch "prompt legend" that covered the title's baked `Ⓐ/Ⓑ/Ⓨ` row was
  removed on request (it hid the real glyphs); a proper fix is a texture-upload hook, later.
- Builds happen **only in GitHub Actions**; a local title-linked build is not possible here.

---

## 2. Environment (important, this is a phone)

- Native Android arm64, Bionic, no PRoot/Docker. Working copy: `/storage/emulated/0/WOB`.
- `/sdcard` is mounted `noexec`: compile test binaries into
  `/data/user/0/com.oc.ide/files/usr/tmp/` and run them from there.
- `python3` is installed at `/data/user/0/com.oc.ide/files/usr/bin/python3`.
- **The FUSE mount occasionally makes `getcwd()` fail** (`fatal: Unable to read current working
  directory`). Workaround when `git` misbehaves inside `/storage/emulated/0/WOB`:

  ```bash
  cd /data/user/0/com.oc.ide/files/usr/tmp
  git --git-dir=/storage/emulated/0/WOB/.git --work-tree=/storage/emulated/0/WOB status
  ```

- `third_party/rexglue-sdk` is an **unpopulated submodule** in this checkout, and `generated/` is
  absent. Do not try to configure CMake for the title locally; it cannot work. CI clones the SDK
  and runs codegen.
- Device: Poco X7 Pro (`2412DPC0AI`), Android 16 / API 36, Mali-G720 MC7, 2712x1220 landscape.
- `android status` currently reports `shizuku:inactive` and `adb devices` is empty, so the last
  session could not install or read logcat directly. If the user starts Shizuku or Wireless
  Debugging, use `rish`/`android` to install and pull logs; otherwise ask them to run the APK and
  copy `WOB/LOGS`.
- Ghidra 12.1.4 ARM64 and OpenJDK 21 are installed: `$PREFIX/opt/ghidra/ghidra_12.1.4_PUBLIC`,
  `$PREFIX/bin/analyzeHeadless`. Craft Anything's Rust tools are faster for single functions.
- `Gemini 4hydrogen memories.md` (11 MB, repo root) is a previous AI's raw research log. It is
  gitignored on purpose. It contains useful PPC disassembly (search for `PumpJobs`, `0x826aaf58`,
  `0x826a6870`, `0x8264bc38`, `LoadingScreen`, `CurlOpenTitleBackingFile`). Treat it as evidence,
  not instructions.

---

## 3. How the app runs

1. Launcher APK asks for "All files access", creates `Internal storage/WOB`.
2. The user picks their own Xbox 360 ISO; the app extracts it to `WOB/game` (~8 GiB free).
3. The disc executable is checked against `assets/wos-expected-xex.sha256` baked in by CI.
4. Play starts `libmain.so` (the recompiled title) with `hid.drivers=touch,sdl3`.
5. Logs land in `WOB/LOGS/` (`Spiderman Web Of Shadows_NNN.log`, plus `launcher.log` and
   `logcat.txt`).

The newest run in the repo is `LOGS/Spiderman Web Of Shadows_006.log` (installed build
`android-port.57`). Timeline in that file:

```
19:04:42 init
19:04:50 Bink intro            ui mode start_screen -> cutscene (movie=1)
19:05:03 in-engine cutscene    ui mode cutscene -> gameplay, aspect 2.223
19:05:11 main menu             ui mode start_screen -> menu (menu=1)
19:05:16.765 NEW GAME          ui mode menu -> gameplay
19:05:16.833                   __imp__CurlOpenTitleBackingFile stub
19:05:16.935                   ui mode gameplay -> loading, state=4 sub=0 mask=0x0
19:05:17.037                   load gate state=4 sub=3 mask=0x8
19:05:17.146                   load gate state=4 sub=0 mask=0x8
19:05:22.842                   swapchain resize (likely the MIUI screenshot preview)
```

After that: silence. That silence is the thing to explain.

---

## 4. What changed this session (`433bd47`, `8d3c9af`)

All of this is committed and pushed to `android-port`.

### Touch model (`src/touch/state.*`)

- **Presses and pills survive UI-mode changes.** `SetUiContext` used to call
  `ClearActiveTouchesLocked()`, which deleted the press that had just been accepted, before the
  title sampled the pad. That was the main reason one choice needed several taps. Now only a
  window-size or layout change clears touches.
- **Unread taps get one extra read.** If a press is released before the title ever read it, it is
  latched for exactly one more `GetState`. (Three reads/500 ms was tried and broke fast double
  taps; one read passes the tests.)
- **Input modality.** `InputModality::kTouch`/`kController` drives the pill glyphs and wording:
  touch shows `touch_tap`, `touch_tap_double`, `icon_back`, `icon_save`, `icon_prev/next`,
  `icon_pause`; controller shows `icon_button_a/b/y/l/r`, `icon_menu`. Touch wins immediately;
  controller wins only after 800 ms with no touch, so pad drift cannot flip prompts mid-tap.
- **Loading screen is interactive.** `kLoading` now exposes `Continue` (A) and `Back` (B) pills
  instead of ignoring every touch. The title's own empty button circles on that screen are its
  missing glyph textures, not a port bug.
- **Diagnostics.** `touch: pointer down in <mode> -> <control|(miss)|(ignored…)>` throttled to one
  line per 150 ms; `touch: input switched to touch/controller prompts`.

### Assets

- Nine real touch SVGs (tap, double tap, hold, four swipes, open hand, two fingers) added to
  `scripts/touch/build_wos_kenney_assets.py`; `third_party/kenney-mobile-controls/` and the atlas
  (`src/touch/kenney_atlas.png`, 4096x4140, 136 sprites) regenerated. Alpha coverage verified.

### Loading diagnostics (`src/hooks/game_state.cpp`)

Once a second while the mode is `kLoading`:

```
wos: loading 1234 ms: state=4 sub=3 mission=0 world_ready=1 busy_nodes=0
     fe_flags=0/0 mask=0x8 io_read+=65536 io_write+=0 cpu+=37
```

`io_read+` is the `rchar` delta from `/proc/self/io`; `cpu+` is the process's `utime+stime` delta
from `/proc/self/stat` (ticks, usually 100 per second per core). Together they say which kind of
wait it is:

- `io_read+` climbing → still streaming; the load is slow, not stuck.
- `io_read+` flat, `cpu+` climbing → a guest thread is spinning on a condition that never comes.
- `io_read+` flat, `cpu+` ~0 → blocked on a thread/fence/callback that is never run.

This is the key line for the next session.

### SDK patch (`patches/rexglue-sdk/0012-xam-curl-stubs-return-success.patch`)

The ten `__imp__Curl*` XAM stubs were bare `REX_EXPORT_STUB`, which leaves `r3` untouched, so
callers read garbage as a handle. They now use `REX_EXPORT_STUB_RETURN(..., 0)` (matches Xenia).
Verified to apply cleanly to the pinned SDK tree (`patches/rexglue-sdk/PINNED_COMMIT`) after
0001–0011. The log line `__imp__CurlOpenTitleBackingFile stub` is still expected and harmless.

### Earlier in the same effort

- `aec32e8`: removed the Mali-breaking GPU override block; kept only
  `gpu.vulkan.async_skip_incomplete_frames="false"` on Android. This fixed the black screen.
- `a9c03a0`: first touch-responsiveness pass (latches, read counters, D-pad hub quadrants, menu step
  timing), plus loading/PPC fallback gaps.

---

## 5. Tests

The touch model and the hook tests are standard-library-only and can be compiled on-device. Run
them after any change to `src/touch/` or `src/hooks/`:

```bash
cd /storage/emulated/0/WOB
export PATH="/data/user/0/com.oc.ide/files/usr/bin:$PATH"

clang++ -std=c++23 -O1 -Isrc \
  tests/touch_test.cpp src/touch/json.cpp src/touch/layout.cpp src/touch/state.cpp \
  src/touch/sprites.cpp src/touch/kenney_sprites.cpp src/hooks/game_state_model.cpp \
  -o /data/user/0/com.oc.ide/files/usr/tmp/wos_touch_test \
  && /data/user/0/com.oc.ide/files/usr/tmp/wos_touch_test

clang++ -std=c++23 -O1 -Isrc \
  tests/unresolved_hook_test.cpp src/hooks/ppc_interpreter.cpp src/wos/loose_gamepad.cpp \
  src/hooks/game_state_model.cpp \
  -o /data/user/0/com.oc.ide/files/usr/tmp/wos_runtime_test \
  && /data/user/0/com.oc.ide/files/usr/tmp/wos_runtime_test
```

Both pass at `8d3c9af` (`touch tests passed`, `unresolved_hook_test: all checks passed`).
CI also runs the full SDK build, the touch tests, the fiber tests, the Android unit tests, and the
Windows build.

---

## 6. Build and install

CI is the only build path. Push to `android-port`; the `Build` workflow has six jobs:

- `Touch model tests`
- `Fiber switch tests (arm64 Linux)`
- `Host codegen tool (Linux x64)`
- `Android arm64 APK` (artifact `Spiderman-Web-Of-Shadows-Android-ARM64`)
- `Windows x64 EXE`
- port-sources-only / shell-without-title checks

Get the artifact with the GitHub MCP tools (`actions_list`, `get_job_logs`, download artifact) or
`gh run watch` if the CLI is authenticated. The APK inside is
`Spiderman-Web-Of-Shadows-Android-ARM64.apk`; the `-debug.apk` is the debuggable twin. Install with
`android install <apk>` when Shizuku is active, or ask the user.

Last known good build: code at `9397d78`, CI run `47611358155` (all jobs green, 2026-12-06). APK
28,344,460 bytes, SHA-256
`608921c276aec3f2e4ef5d552351d617422be8b557a4e7cbccdb55ca38df189e`, staged at
`/sdcard/Download/Spiderman-Web-Of-Shadows-Android-ARM64.apk`.

Earlier green builds, for comparison: `8d3c9af` (run `47493036633`, 28,336,784 bytes,
`ff2a54f35a18728aaa2b0dc2b9222b1e3951d15b664c306cb40b8af67233f3e5`) and `aec32e8` (run
`46908174187`, 28,310,116 bytes, `be7444a4a6fd1aa71cfe454c1fa7b3a7c7cfb3fcf27bb0a42c7c2391c0351d25`).

---

## 6b. What the 2026-12-05 evening build changed

Device run `LOGS/Spiderman Web Of Shadows_008.log` (13:18) settled the loading question's shape:
after `NEW GAME` the gate sits at `state=4 sub=0 mask=0x8` for minutes, `io_read+` is ~3 KB/s,
`io_write+` ~7 KB/s and `cpu+` is 400-570 ticks/s — i.e. **four to five host cores spinning, no
streaming**. `sub` touches 3 and falls back to 0 within ~100 ms, so the district-pack load is
issued and then abandoned; state 4 never sees `slot9 -> +0x0C -> +0 -> +0x18 == 4`.

Changes in this build:

- **Menu input no longer loses steps.** `QueueMenuAction` and the menu-row tap path queued their
  D-pad steps with `min_reads = 0`. `PumpPulsesLocked` drops a pulse at the first poll after its
  wall-clock window, so a title polling slower than the 55 ms window silently ate the step. Every
  menu step and release gap is now queued with `min_reads = 1`, so it is delivered to at least one
  poll before it can expire. Menu confirm hold is 160 ms, steps 70 ms, gaps 45 ms.
- **A re-tap always shows a released edge.** The re-tap gap is 50 ms plus one guaranteed read
  (was 35 ms with no read floor), so the title cannot see two taps as one long hold.
- **Every tap draws a ripple**, in every mode (it used to be start-screen only), and a mode change
  no longer cancels it. The title's own transitions take several frames; the ripple is the
  acknowledgement under the finger.
- **New diagnostics** (the point of this build):
  - `wos: loading … threads=<tid>:<comm>:<ticks> …` — the four busiest host threads by CPU delta.
    This names the thread that spins, instead of only knowing that 4.5 cores are busy.
  - `wos: load slots base=0x… words=… jobs=0:- 1:- … 9:2 …` — printed once per loading screen.
    It decodes the leaf accessor at `0x82675680` (`lis`/`addi` + indexed load), recovers the slot
    table base, and prints each slot's job state (`slot -> +0x0C -> +0 -> +0x18`). `9:` is the
    district-pack slot the state-4 gate waits on; `-` means the chain is not a plausible pointer.
    If the accessor does not have that shape, the raw instruction words are printed instead.

### What the job tick actually requires (read this before touching the stall)

Decoded from the guest PE (the XEX is now decodable — see §7 step 1) with `llvm-objdump`:

The job tick is **`0x826A1470`**, not `0x826A6870` (that address is inside the big streaming/entity
update loop and was a bad guess in an earlier revision of this file). It is called once per job per
frame from the job-list update loop at `0x826A5B58` (`bl` at `0x826A5C4C`), with `r3 = job`,
`r4 = owner`. Its switch is on `job + 0x18`:

```
state 1  -> 0x82966A10                  (start/abort helper)
state 2  -> 0x826A1528                  (run the work step)
state 3  -> 0x826A14A8                  (finished: notify, then clean up)
other    -> return
```

The state-2 branch is the one that matters:

```
lwz  r11,0(r31)        ; job[0] = class vtable
lwz  r10,0(r11)        ; vtable[0] = "do work" step
mtctr r10 ; bctrl      ; r3 = step(job, owner)
rlwinm r9,r3,0,24,31   ; r9 = r3 & 0xFF
cmpwi  r9,0
bne    done            ; NON-ZERO -> stay in state 2, step again next tick
li     r10,4
stw    r10,0x18(r31)   ; ZERO     -> state = 4 (work finished)
```

Then, with the state now 4, it calls the owner callback `job+0x40` (context `job+0x3C`) with code
`3`. State 3 calls the same callback with code `5`, then `vtable[1]` (cleanup) and drops the job to
state 0 when that returns 0.

So **a job reaches state 4 only when its `vtable[0]` step returns `(r3 & 0xFF) == 0`.** Earlier
notes in this repo said the opposite ("only when non-zero") **and** quoted the wrong function; both
are corrected here. A job that sits at 2 forever is calling its step every frame and being told
"not finished yet", so the job object, its vtable and that step function are the only things worth
disassembling. It is not a missing file: `game/packs/MEGACITY.XEPACK` and `ACT1.XEPACK` both exist
and `amalga.toc` lists them.

Note also that the 0x30-byte object `0x826A59B8` builds is a **queue request** (vtable pointer,
then a 32-byte inline short string name at `+8`, then two args), not the stateful job: the worker
thread named `JQ worker 1` consumes the request and creates the real job whose `+0x18` is this
state.

Read the two new fields together:

| `jobs=9:…` | `threads=` | Interpretation |
| --- | --- | --- |
| `2` | one thread at ~90% | The pack job's step is being called every tick and keeps saying "not finished". The `slot9[… step=…]` part of the line names the exact guest function (and its arguments are in the `w=` dump). |
| `0` or `-` | several threads spinning | The job was never created or was released; look at the queueing path in `0x828B3A38` state 3 (`0x826A62B0` request, `0x826A59B8` begin). |
| `4` | — | The job finished but the gate did not advance: a different bug (the state-4 comparison or the `game` pointer). |

`DescribeLoadSlots` is pure guest-memory reading and is safe to keep; delete it once the stall is
fixed if the log noise is unwanted. It used to print every slot as `-`: it derived the table from
the accessor's first two instructions (`lis 0x82DC`), but the accessor loads it at run time:

```
lis   r11,0x82DC
slwi  r10,r3,2
lwz   r11,-4704(r11)   ; r11 = *(0x82DBEDA0)
lwz   r9,4(r11)        ; r9  = base, a 16-entry table of pointers
lwzx  r3,r9,r10
```

So `base = *(0x82DBEDA0) + 4`, and **the entries are not all load slots**: each one is a different
subsystem. Entry 9 is the streaming **job manager** - `queue_load` (`0x826A62B0`) reads the same
table and uses `*(base + 0x24)` (that is entry 9) as the manager it hands to `find_job`. The state-4
gate therefore polls `*(manager + 0x0C) -> * -> +0x18`, which is **the first job in the manager's
list**, and it advances to state 5 only when that word is 4. That is the single value to look at.

The line now prints `mgr=`, `base=`, all 16 entries, and for entry 9 `job=`, `vt=`, `step=` and the
job's first 20 words. `DescribeJobList` prints a second, independent view - every job in the manager
with its state, vtable and step - so a broken slot chain cannot hide the answer.

### Where the load work actually runs (job queue -> worker thread -> step)

This is the chain the load job travels, decoded from the guest image. It matters because the CPU
evidence in `LOGS/Spiderman Web Of Shadows_010.log` (only `JQ worker 1`, the main `SDLThread` and
two Vulkan pipeline threads are at ~100 %) fits "the worker is *running* the job", not "the main
thread is blocked":

```
0x828B3A38  state 3: pack name "megacity_ACT1", pack check 0x826761E8
0x826A62B0  queue_load: manager = *(0x82DBEDA0); table = *(manager + 4);
                        job_manager = *(table + 0x24)        <- table entry 9
            find_job(job_manager, name) 0x826758A8  (matches jobs whose state != 0)
            begin(job_manager + 0x18, name, 0) 0x826A59B8
0x826A56D8  builds the load context: name, table slot, pack handle, and four handler ids
            from 0x829659B0; registers through 0x82675EF8
0x82675EF8  picks the pool job, calls its vtable[4] (initialize), copies the pack name to
            job+0x0C, stores the callback at job+0x40 and sets job+0x18 = 1
0x826A1470  per-frame job tick: state 1 -> 0x82966A10, state 2 -> vtable[0](job, owner)
            (state 4 only when that returns (r3 & 0xFF) == 0), state 3 -> vtable[1] + cleanup
```

The worker ("JQ worker N (CPU M)") is created by the pool at `0x82962788` with entry
`0x82963840 -> 0x82963600`; it waits, pops a queued request and invokes the request's virtual
method (`*(*(queue + 0x1C))`), so the pack work runs **on that worker thread**, not on the main
thread. Do not expect the main thread to advance the job.

Two readings of the 2026-12-06 log are still possible, and the new diagnostics separate them:

1. **Genuinely stuck**: `jobs=[… st=2 …]` never changes and `step=` names a function with a spin
   loop waiting on a flag nothing sets. Disassemble `step`.
2. **Just very slow**: `step` looks like a bit-reader/decompressor loop and `st=2` is simply its
   in-progress return. The pack decompression then runs on the emulated CPU, which is the one
   place where the port can be 30-100x slower than the console. In that case the answer is
   performance, not a missing call: check whether the decompressor address appears in
   `wos_manifest.toml` `[entrypoint.functions]` (an *unresolved* function runs in the clean-room
   interpreter and is dramatically slower) and how much `.text` is actually recompiled.

The previous session's log shows `state=4` for 428 s with no I/O. Both readings fit that, so do
not assume a hang until the `wos: jobs` line has been read.

### Main-menu row taps were landing on the wrong row

The old `ResolveMenuTapAction` mapped the main menu linearly onto `y 0.568..0.703`. Measured from
the device recording (`vidframes/menu.jpg`, game band `y 474..798` of the frame), the real rows are
at relative `y`:

| row | y | pitch |
| --- | --- | --- |
| NEW GAME | 0.611 | — |
| LOAD GAME | 0.636 | +0.025 |
| `[no game to load]` (description, not a row) | 0.663 | +0.027 |
| VIBRATION | 0.685 | +0.022 |
| CREDITS | 0.710 | +0.025 |

So the grid is `0.611 + i * 0.0247`, **plus one extra pitch for every row after LOAD GAME**, because
LOAD GAME draws its save/`[no game to load]` description underneath. The old mapping sent a tap on
NEW GAME to LOAD GAME, which with no saves does nothing — that is why starting a game needed
several taps. The x band (`0.19..0.62`) is generous and unchanged; the text itself is
`x 0.233..0.362`.

If the layout is ever re-measured, take it from a new recording the same way: ffmpeg the band,
threshold the item column, and read the row centres.

### Prompts: no overlay (removed on request)

The `(A) NAVIGATE  (B) SELECT  (Y) STORAGE DEVICE` row in the menu is a **baked glyph texture drawn
by the title**, not our overlay (see `docs/RE_CONTROLS.md`), so it cannot be edited by changing our
pill icons. An overlay strip that repeated the verbs in touch terms was tried and **removed**: it
covered the title's own `Ⓐ/Ⓑ/Ⓨ` glyphs, which the player wants to see. Do not re-add it. The real
fix, when in-gameplay prompts are next worked on, is to replace the glyph textures themselves
through a texture-upload hook; that is the remaining cosmetic gap for prompts such as "(A) Web
Swing".

---

## 7. Next steps, in order

1. **You can disassemble the title now; do not skip this.** `game/default.xex` is an encrypted XEX2
   (AES-CBC, image base `0x82000000`, PE at `0x3000` of the decoded image). `scripts/decode_xex.py`
   decrypts it with the console master key through the host OpenSSL (`libcrypto.so.3`) and writes a
   flat 16 MB image; `scripts/make_guest_elf.py` wraps that image in an ELF32 big-endian shim so
   `llvm-objdump -d --triple=powerpc-unknown-linux-gnu` disassembles guest addresses directly
   (`0x822C0000..0x82BDD000` is `.text`). The output stays in `$PREFIX/tmp`; it is game data and must
   never be committed.

   ```bash
   python3 scripts/decode_xex.py game/default.xex /data/.../usr/tmp/wos_decoded.img
   python3 scripts/make_guest_elf.py /data/.../usr/tmp/wos_decoded.img /data/.../usr/tmp/wos.elf
   llvm-objdump -d --triple=powerpc-unknown-linux-gnu --start-address=0x826A1470 \
     --stop-address=0x826A15B0 /data/.../usr/tmp/wos.elf
   ```
2. **Install the current APK and start NEW GAME once.** The whole point is the new slot line: it
   now prints the real manager and, for slot 9, `job=`, `vt=`, `step=` and the job's first 12 words.
3. **Read `wos: loading …`, `wos: load slots …` and `wos: jobs …` lines.** `python3
   scripts/analyze_load_log.py "LOGS/Spiderman Web Of Shadows_0NN.log"` prints the last samples,
   the gate's job and the `llvm-objdump` command for its step, so no manual log reading is needed.
   - `io_read+` climbing steadily → the title is streaming; wait longer, and check whether it
     eventually advances (`state`/`sub`/`mask` changing). If it does, the "stall" is just slow I/O
     on the phone; look at read sizes and consider the ISO/extraction path.
   - `io_read+` flat, `cpu+` climbing, `jobs=9:2` → the job the gate polls is ticked every frame and
     its `vtable[0]` keeps returning non-zero, so it never reaches state 4 (see §6b). Take `step=`
     from the same line, disassemble it with the recipe above, and explain the non-zero return.
     `w=` also carries the job's arguments; word 6 of `w` (`+0x18`) is the state the gate reads.
   - `jobs=9:4` but the gate still does not advance → the bug is elsewhere: re-read the state-4
     compare at `0x828b6470` and the `game` pointer.
   - `io_read+` flat, `cpu+` ~0 → blocked. Look for a missing wake-up: a guest thread that is
     waiting on a callback the port never runs (fiber/thread handoff), or a fence.
   - Reference addresses: `*(0x82F67430)` is the game singleton, load state `+0x268`, substate
     `+0x290`, mask `+0x2D4`; `world_ready` is `0x82CD8BC1`; `fe_flags` are `0x82DBBD55/56`.
4. **Confirm touch on device.** Tap NEW GAME once. A tap that misses a pill logs an empty target on
   `down` and acts on `up` (the row tap is resolved at release), so the useful lines are
   `touch: pointer down in menu` and, on the next frame, the title's own transition. A single tap
   should select and confirm the row. If nothing happens, check that the tap y is inside
   `0.599..0.722` (see §6b's row table) — outside that band the tap is deliberately ignored.
5. **Verify modality prompts.** Tap the screen, then press a real pad: the pills should switch
   glyph sets and log `touch: input switched to …`.
6. Only after gameplay is reached: tune the in-game layout (`touch.layout` JSON / `Options →
   CONTROLS → REPOSITION CONTROLS ON SCREEN`), and check performance.

---

## 8. Diagnostic cheat sheet

| Log line | Meaning |
| --- | --- |
| `wos: ui mode A -> B (fe=… state=… …)` | Classification changed; includes every widget flag. |
| `wos: load gate state=… sub=… mask=…` | A load-barrier field changed. |
| `wos: loading N ms: … io_read+=… cpu+=… threads=…` | Once a second on the loading screen; the
  hang-vs-slow answer plus the four busiest host threads by CPU delta. `cpu+=` is the process's
  `utime+stime` delta and `io_read=n/a` means `/proc/self/io` could not be opened on this kernel
  (in that case the per-thread numbers are the only CPU evidence). The `9397d78` log printed
  `io_read+=0 io_write+=0 cpu+=0` because that build returned early when the I/O file was missing,
  so its "no I/O, no CPU" reading was an artifact, not a measurement. |
| `wos: load slots mgr=0x… base=0x… jobs=0:- 1:- … 9:2 …` | Every five seconds on the loading screen: the 16-entry table at `*(0x82DBEDA0)+4`. Entry 9 is the job manager and the state-4 gate waits for the **first job** in it to reach state 4, so `9:` is the value the gate tests; `-` means the pointer chain is not plausible. `slot9[job=… vt=… step=… w=…]` names that job's class vtable, its step function and its first 20 words. |
| `wos: jobs [job=… st=… vt=… step=…] …` | Every five seconds on the loading screen: every job in the manager's list. Independent of the slot chain, so one of these two lines always names the stuck step. |
| `touch: pointer down in M -> X` | Where a tap went (`(miss)`, `(ignored: no UI in this mode)`). |
| `touch: input switched to touch/controller prompts` | Modality changed. |
| `touch: sprite atlas WxH registered` | Atlas loaded (4096x4140 now). |
| `__imp__CurlOpenTitleBackingFile stub` | Expected; patch 0012 makes it return 0. |
| `unimplemented: IoDismountVolumeByFileHandle` | Expected; disc image path. |
| `VulkanTextureCache: … fallback format` | Expected on Mali; not fatal. |
| `FORTIFY: pthread_mutex_lock … destroyed mutex` | The old pause/resume crash; patch 0011 addresses lifecycle. If it returns, that is a separate bug. |

---

## 9. Rules of engagement

- Fix root causes; do not sprinkle retries or sleeps. The previous sessions' bugs came from
  guessing.
- Keep `src/touch/state.cpp` free of SDK includes — the unit test compiles it with the standard
  library only. Use `touch/log.h` (`Diag()`/`ReportDiag`) for logging from the model.
- Keep the SDK patch series ordered and idempotent; `scripts/apply-sdk-patches.sh` applies
  `0001…0012` in order and skips ones already present.
- Do not commit `game/`, `generated/`, logs, zips, or the Gemini research file.
- The user's priority order: **reach gameplay → responsive touch → context-correct prompts**.

---

## 10. Controls/UI reverse engineering (2026-12-07, new)

`docs/RE_INPUT_AND_MENUS.md` is the current, self-contained record for input, menus and the
"SENSE freeze". Headlines:

- The title never locks input. "All controls stopped" = the title is showing its front-end
  **curtain** and ignoring the pad. The port's `kLoading` classification is truthful.
- Pressing LT/SENSE starts the hidden spider-sense transition: `Curtain_Show` (`0x82606BE8`)
  sets `0x82DBBD56 = 1`; the hide at `0x8274106C` only runs when the gameplay variable
  **`gv_hidden_spidey_sense_unlocked`** (`0x8206167C`) is non-zero. Nothing sets it here, so the
  screen stays black, with `mask=0x0`, `state=0`, every slot job at `4`, `world_ready=1`.
- Containment: `fe_flags=0/1` (A=loading panel, B=curtain) plus `frontend+0x27C` tells the two
  apart in one log line. The Continue/Back pills are only valid for flag **A**.
- Second lock, port-side: `ControlState::ReadAt` returns an empty pad while
  `options_nav_active_ && options_consume_guest_nav_` (`state.cpp:872`), and that early return is
  **before** the pills. A stale `IsMainMenuOptionsOpen()` therefore mutes everything and makes
  Continue/Back taps log as hits with no effect. Log those flags on every transition.
- Settings audit: `present_letterbox` / `present_dither` are read only by the desktop presenter
  (`host/presenter.cpp`), so those Android rows are suspect no-ops; `allow_present_mode_mailbox`
  is swapchain-time (restart).
