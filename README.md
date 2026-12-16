# Spider-Man: Web of Shadows — Android Port (`Web-Of-Shadows-Droid`)

[![Phase](https://img.shields.io/badge/Phase-2%20(Performance%20%26%20Native%20Lifting)-orange.svg)](#roadmap)
[![Target](https://img.shields.io/badge/Target-Android%20ARM64%20%2F%20Vulkan-3DDC84.svg)](#building--testing)
[![Build Status](https://github.com/Nazatric/Web-Of-Shadows-Droid/actions/workflows/build.yml/badge.svg)](https://github.com/Nazatric/Web-Of-Shadows-Droid/actions/workflows/build.yml)
[![License](https://img.shields.io/badge/License-GPL--3.0-lightgrey.svg)](LICENSE)

Native **Android ARM64** static recompilation port of **Spider-Man: Web of Shadows** (`Title ID: 41560815`, Xbox 360 PowerPC) powered by **ReXGlue** (`Vulkan` / `Xenos` GPU, `SDL3`, and native `XAM` runtime).

> [!NOTE]
> **Transparent Work-in-Progress:** Booting to gameplay and Pause/Main menus is verified on hardware (`Poco X7 Pro / Mali-G720 MC7`). Phase 1 UI/controls are complete and Phase 2 mobile CPU/GPU performance optimization is actively underway—percentages below reflect verified code/device state without inflation.

---

## Subsystem Progress

| Subsystem | Progress | Status & Real Notes |
| :--- | :--- | :--- |
| **Core Runtime & Boot** | `█████████░` **90%** | Static PowerPC → ARM64 codegen (`14.5 MB` `default.xex`), local-register & 164-thunk manifest optimizations, bionic `ucontext` fibers (`0007`), and deferred pipeline preload (`0019`) yielding **4.27s verified boot** (`LOGS/Spiderman Web Of Shadows_015.log`). |
| **Graphics & Vulkan** | `████████░░` **80%** | **Native Plume Vulkan Renderer** (`eot::gpu` + `plume` + CPU BC1–BC5 decode + `XENOS FALLBACK` toggle) is the active device path (CI-green, measured on Mali-G720 in `LOGS/Spiderman Web Of Shadows_010.log`). Xenos fallback boots FMVs, menus, and Prelude NYC (`0009`–`0022`). |
| **Native UI Integration** | `█████████░` **90%** | Native swapchain-res C++/ImGui Options Hub (`Chakra Petch` vector TTF, 2x supersampled `GAME.XEPACK` art, finger swipe scroll, live apply + auto-save), `UIMainMenu` `OPTIONS` injection (`0x82637DC0`), and Pause Menu `PORT OPTIONS` (`0x825F9AB8` + `0x825CB81C` row-9 highlight fix). |
| **Controls & Touch** | `████████░░` **85%** | Context-aware touch layout (`src/touch/state.cpp`): floating left stick + outer-rim auto-sprint, direct screen-drag camera look, visible `PRESS START` / menu-nav / cutscene-skip controls, strict `Visual == Hitbox` invariant, and SDL3 physical controller auto-hide. |
| **Saves & Storage** | `████████░░` **80%** | `LauncherActivity` ISO extractor (`XDVDFS`), SHA-256 verification, and persistent guest saves under `/storage/emulated/0/WOB/user/`. |
| **Audio** | `███████░░░` **70%** | `apu` gain, mute, surround mix, and stereo-force controls wired; Bink & in-game audio active on device. |
| **Performance & Lifting** | `███████░░░` **65%** | Measured `36.6 ms/frame` on Poco X7 Pro / Mali-G720 (`_011.log`): scene `full 16f+z@1x 21.5 ms` (`1,450` draws), `resolve 6.1 ms`, `full 8@1x 2.1 ms`, `small 16f 2.0 ms`, `resolve-depth 1.8 ms`, `present 1.5 ms`. Shader cache repacked (`−25.1%` blob, 3,202/3,202 `spirv-val`) and now carries a fragment-only `RelaxedPrecision` pass; resolve copies are batched into one barrier; CPU draw already `8.5 ms`. 60 FPS work continues in [docs/MALI_VISUAL_AND_PERF_AUDIT.md](docs/MALI_VISUAL_AND_PERF_AUDIT.md). |

---

## Verified Working, In Progress & Known Issues

### Verified Working on Device & CI
- **Android ARM64 Build & Tests:** CI builds `libmain.so` (title-linked APK), host `rexglue` codegen tool, and unit tests (`wos_touch_test`, `wos_runtime_test`, `wos_fiber_ucontext_test`).
- **Fast Boot (4.27 s on Device):** `LOGS/Spiderman Web Of Shadows_015.log` confirmed `21.8 MB` driver pipeline cache restore + `591` deferred stored graphics pipelines reaching front-end in **4,266 ms** (down from ~50–62s stall). In `_010.log` the front end reaches its first frame at `1038 ms` (`wos: boot 1038 ms  guest front end first frame`); gameplay then streams/loads into the first frame.
- **Menus, Touch Navigation & Native Options:** `PRESS START` tap pulse, `Visual == Hitbox` contextual menu controls, crisp `Chakra Petch` swapchain typography, and native Main Menu `OPTIONS` + In-Game Pause `PORT OPTIONS` confirmed working on device.
- **Shader Cache Validation Gate (CI):** all 3,202 bundled SMOL-V modules are decoded with the runtime's own `third_party/smolv` codec and pass `spirv-val` on every push (`Shader cache (SPIR-V validation)` job). The cache was rebuilt offline with 191 orphaned modules dropped and `spirv-opt -O` on 2,864 modules (blob `67.6 → 50.7 MB`, ZSTD `11.7 → 8.4 MB`); the fragment-only `RelaxedPrecision` pass below adds its decorations back (1,431 modules, 312,583 ids → blob `54.7 MB`, ZSTD `11.0 MB`, still `−19.1%` / `−6.4%` against the original).

### Implemented in Code (Pending Hardware Device Verification)
- **Shader Cache Repack (`scripts/shaders/optimize_shader_cache.py`, `tools/smolv_codec.cpp`):** blob `−25.1%` (`−24.6` points orphan removal, `−0.57` points `spirv-opt -O`) before the relaxed-precision pass; 100% `spirv-val` before and after.
- **Fragment-only `RelaxedPrecision` (`--relax-fragment`, `fix119`):** the optimiser now marks the fragment colour chain `RelaxedPrecision` so Mali can keep that ALU in 16-bit registers. Only `OpEntryPoint Fragment` is touched, only values on the path to an `Output` store are candidates, locals are resolved with a may-def analysis over the block graph, and a taint closure excludes anything feeding a sample coordinate, derivative, `InterpolateAt*`, F→I conversion, index or atomic. Every reassembled module passes `spirv-val`; a module that fails the round-trip keeps its original bytes. Vertex shaders are never modified. `B10G11R11` HDR stays **not** enabled (no shader alpha evidence yet, see audit doc §4.5).
- **Mali command-pool lifetime (`fix112`), committed vertex spans (`fix113`), slot-3 cube fallback (`fix114`), batched resolves (`fix115`):** pool/buffer recreation every 64 resets with `RESET_RELEASE_RESOURCES_BIT` on `vendorID 0x13B5`; a vertex span that is past `D3DVertexBuffer.Size` but inside mapped guest RAM is uploaded instead of dropping the draw; character/prop shaders that bound the broken `Cube slot 3` fall back to the frame's sky cube with a one-time `[cube]` descriptor dump; resolve copies are queued and flushed as **one** `vkCmdPipelineBarrier` + N `vkCmdCopyImage`, with one-time `[resdump]`/`[small16f]` dumps at frame 1500.
- **Resolve Hand-off Allocation (`textures.cpp` `fix102` + `resolve.cpp`):** colour resolve mirrors now use the same allocation shape as surface images (`committed`, no transient pool), removing two permanent hand-off gate mismatches for non-frame-sized targets; every raw copy now logs its blocker reason in the `[perf]` line (`[copies: depth/partial/mirror/meta/regret/other]`).
- **Phase 2 CPU/Vulkan Pipeline Surge (`0021`, `0022`, `wos_manifest.toml`, `0x82AC4A10`):**
  - `-O3` (including `RelWithDebInfo` APK builds), `-march=armv8.2-a`, `-flto=thin`, `-Wl,-Bsymbolic-functions`.
  - Codegen register localization (`skip_lr`, `cr/ctr/xer/reserved/non_argument/non_volatile_as_local = true`) + 164 verified pointer-to-member thunks (`0x82431E80..0x824328B0`).
  - `WoSUnlockPresentationInterval` (`0x82AC4A10`) overriding hardcoded `PresentationInterval = 2` (30 FPS cap) to 60/120 Hz or immediate present.
  - Lock-free `SharedMemory::RequestRanges` & `TextureCache::FindOrCreateTexture`, `VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC` constant binding, texture descriptor cache, sampler hash cache, `PosixEvent::Pulse` / `KernelThread::Delay(0)` yield fixes, and Mali 16 px tight `renderArea` passes.
- **Options UI Polish & Square App Icon:** Fixed row-9 `PORT OPTIONS` highlight (`0x825CB81C`), 2x supersampled banner art, natural finger-drag scrolling + 14 dp touch slop, live setting application + auto-save, and square adaptive launcher icon.

### Known Issues
- **Frame Time vs. 60 FPS on Mali-G720:** `LOGS/Spiderman Web Of Shadows_011.log` measures `36.6 ms/frame` in gameplay: `full 16f+z@1x` `21.52 ms` (`1,450` draws), `resolve` `6.12 ms`, `full 8@1x` `2.07 ms` (`1` draw), `small 16f` `1.98 ms` (`36` draws), `resolve-depth` `1.78 ms`, `present` `1.48 ms`. CPU draw is `8.5 ms` (GPU-bound). The 36 `partial` resolves and 36 `small 16f` draws are identical at `360p` and in the Pause Menu, so they are resolution-independent; the `[resdump]`/`[small16f]` frame-1500 dumps in `fix115` identify them on the next device run.
- **HDR Format & Precision:** 16f and `2_10_10_10_FLOAT` targets still render as `RGBA16F`; switching to `B10G11R11` is parked until shader evidence proves the sampled targets are alpha-free.
- **Xenos Fallback vs. Native Renderer:** The native renderer is the measured path; the legacy Xenos emulation path remains available as a toggle.
- **CI Signing Key:** CI currently signs release APKs with a debug keystore unless `ANDROID_KEYSTORE_*` secrets are configured.

---

## Roadmap

- **Phase 1 — Native UI & Seamless Boot (Completed / Device-Verified Core):**
  - [x] 4.27s boot via deferred pipeline preload (`0019`) & `21.8 MB` Vulkan cache persistence (`0018`)
  - [x] Native `UIMainMenu` (`OPTIONS`) & Pause (`PORT OPTIONS` + row-9 highlight) integration
  - [x] High-DPI swapchain-res Options Hub, swipe scrolling, live apply, square icon
- **Phase 2 — 60–120 FPS Performance (In Progress):**
  - [x] Per-frame `wos: perf` hardware telemetry (`_010.log`/`_015.log`)
  - [x] Native-Res OOM guard, 60/120 Hz presentation unlock, `-O3` + ThinLTO + register-local codegen
  - [x] Lock-free `RequestRanges`, dynamic UBOs, sampler/descriptor caches, Mali tight `renderArea`
  - [x] Native Plume/`eot::gpu` Vulkan renderer on device; scaled zero-copy resolve hand-offs; FXAA LUT early-out
  - [x] Offline shader cache repack (`−25.1%` blob) + 3,202/3,202 `spirv-val` CI gate
  - [x] Colour resolve mirrors aligned with surface allocation + copy-blocker telemetry
  - [x] Batched resolve copies (one barrier + N copies), uncapped barrier batching, Mali pool recreation, kept committed vertex spans
  - [x] Fragment-only `RelaxedPrecision` shader pass (may-def checked, `spirv-val` on every module)
  - [ ] Device run to read `[copies: …]` breakdown and convert remaining copies to hand-offs / eliminate dead resolves
  - [ ] Cut `full 16f+z@1x` `1,683`-draw scene pass (guest pass/draw dedup RE) toward `≤15 ms`
  - [ ] Evaluate `B10G11R11` HDR / selective FP16 with device A/B once shader alpha/precision evidence exists
- **Phase 3 — Polish & Packaging:**
  - [ ] Final release packaging & optional storage migration (only when explicitly instructed)

---

## Android Folder Layout & Setup

This repository does **not** ship copyrighted game files. On Android, the app uses **`/storage/emulated/0/WOB/`**:

- `/storage/emulated/0/WOB/game/` — Extracted Xbox 360 game files (`default.xex` + `game/packs/GAME.XEPACK`, etc.)
- `/storage/emulated/0/WOB/user/` — Save data and configuration files
- `/storage/emulated/0/WOB/cache/` — Persistent Vulkan pipeline & UI asset caches
- `/storage/emulated/0/WOB/LOGS/` — Runtime logs (`Spiderman Web Of Shadows_*.log`, `launcher.log`, `logcat.txt`)

You can import an Xbox 360 ISO directly from the in-app launcher or place extracted files in `/storage/emulated/0/WOB/game/`.

---

## Building & Testing

Run the standalone host unit tests (`wos_touch_test` and `wos_runtime_test`):

```bash
cmake -S . -B out/tests -G Ninja -DWOS_BUILD_TESTS=ON -DWOS_TOUCH_TESTS_ONLY=ON
cmake --build out/tests
ctest --test-dir out/tests --output-on-failure
```

To rebuild the touch sprite atlas after changing icons in `third_party/kenney-mobile-controls/`:

```bash
python3 scripts/touch/make_touch_atlas.py
```

Shader cache verification (CI gate) and offline rebuild:

```bash
# build the SMOL-V codec used by the runtime's smolv.cpp
c++ -std=c++17 -O2 -I third_party/smolv tools/smolv_codec.cpp third_party/smolv/smolv.cpp -o out/smolv_codec
# verify every bundled module decodes and passes spirv-val (needs spirv-tools + zstd)
python3 scripts/shaders/optimize_shader_cache.py --verify --codec out/smolv_codec
# rebuild with spirv-opt -O, orphan drop and repack (writes assets/shaders/wos_shader_cache.cpp.gz)
python3 scripts/shaders/optimize_shader_cache.py --codec out/smolv_codec --write
# same, plus the fragment-only RelaxedPrecision pass (the cache in the repository uses this)
python3 scripts/shaders/optimize_shader_cache.py --codec out/smolv_codec --relax-fragment --write
# independent taint audit of the relaxed modules (fails if a sample coordinate could be relaxed)
python3 scripts/shaders/relax_audit.py assets/shaders/wos_shader_cache.cpp.gz
```

See [BUILDING.md](BUILDING.md), [PORT_PROGRESS.md](PORT_PROGRESS.md), and [MALI_VISUAL_AND_PERF_AUDIT.md](docs/MALI_VISUAL_AND_PERF_AUDIT.md) for cross-compile, SDK patch, Android APK, and current Mali-G720 GPU audit details.
