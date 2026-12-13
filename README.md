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
| **Graphics & Vulkan** | `███████░░░` **70%** | Boots FMVs, menus, and Prelude NYC on Mali/Adreno (`0009`, `0014`, `0018`, `0020`). Phase 2 adds `-O3`/ThinLTO, dynamic constant UBOs, Mali 16px tight `renderArea`, sampler caching, and Native-Res OOM clamp (`0021`/`0022`). |
| **Native UI Integration** | `█████████░` **90%** | Native swapchain-res C++/ImGui Options Hub (`Chakra Petch` vector TTF, 2x supersampled `GAME.XEPACK` art, finger swipe scroll, live apply + auto-save), `UIMainMenu` `OPTIONS` injection (`0x82637DC0`), and Pause Menu `PORT OPTIONS` (`0x825F9AB8` + `0x825CB81C` row-9 highlight fix). |
| **Controls & Touch** | `████████░░` **85%** | Context-aware touch layout (`src/touch/state.cpp`): floating left stick + outer-rim auto-sprint, direct screen-drag camera look, visible `PRESS START` / menu-nav / cutscene-skip controls, strict `Visual == Hitbox` invariant, and SDL3 physical controller auto-hide. |
| **Saves & Storage** | `████████░░` **80%** | `LauncherActivity` ISO extractor (`XDVDFS`), SHA-256 verification, and persistent guest saves under `/storage/emulated/0/WOB/user/`. |
| **Audio** | `███████░░░` **70%** | `apu` gain, mute, surround mix, and stereo-force controls wired; Bink & in-game audio active on device. |
| **Performance & Lifting** | `█████░░░░░` **45%** | Hardware telemetry (`_015.log`), 60/120 Hz presentation unlock (`0x82AC4A10`), ARMv8.2-A + `-O3` + ThinLTO, lock-free `RequestRanges`, `Main XThread` `Delay(0)` yield, dynamic UBOs, and [Native Vulkan Renderer Blueprint](file:///storage/emulated/0/WOB/docs/NATIVE_RENDERER_BLUEPRINT.md). |

---

## Verified Working, In Progress & Known Issues

### Verified Working on Device & CI
- **Android ARM64 Build & Tests:** CI builds `libmain.so` (title-linked APK), host `rexglue` codegen tool, and unit tests (`wos_touch_test`, `wos_runtime_test`, `wos_fiber_ucontext_test`).
- **Fast Boot (4.27 s on Device):** `LOGS/Spiderman Web Of Shadows_015.log` confirmed `21.8 MB` driver pipeline cache restore + `591` deferred stored graphics pipelines reaching front-end in **4,266 ms** (down from ~50–62s stall).
- **Menus, Touch Navigation & Native Options:** `PRESS START` tap pulse, `Visual == Hitbox` contextual menu controls, crisp `Chakra Petch` swapchain typography, and native Main Menu `OPTIONS` + In-Game Pause `PORT OPTIONS` confirmed working on device.

### Implemented in Code (Pending Hardware Device Verification)
- **Phase 2 CPU/Vulkan Pipeline Surge (`0021`, `0022`, `wos_manifest.toml`, `0x82AC4A10`):**
  - `-O3` (including `RelWithDebInfo` APK builds), `-march=armv8.2-a`, `-flto=thin`, `-Wl,-Bsymbolic-functions`.
  - Codegen register localization (`skip_lr`, `cr/ctr/xer/reserved/non_argument/non_volatile_as_local = true`) + 164 verified pointer-to-member thunks (`0x82431E80..0x824328B0`).
  - `WoSUnlockPresentationInterval` (`0x82AC4A10`) overriding hardcoded `PresentationInterval = 2` (30 FPS cap) to 60/120 Hz or immediate present.
  - Lock-free `SharedMemory::RequestRanges` & `TextureCache::FindOrCreateTexture`, `VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC` constant binding, texture descriptor cache, sampler hash cache, `PosixEvent::Pulse` / `KernelThread::Delay(0)` yield fixes, and Mali 16 px tight `renderArea` passes.
- **Options UI Polish & Square App Icon:** Fixed row-9 `PORT OPTIONS` highlight (`0x825CB81C`), 2x supersampled banner art, natural finger-drag scrolling + 14 dp touch slop, live setting application + auto-save, and square adaptive launcher icon.

### Known Issues
- **Xenos Emulation Ceiling in Dense City Views:** Before Phase 2 CPU/GPU patches (`_015.log`), Prelude city views rendered `6,400–7,647` draws across `406–445` render passes at `5–7.6 FPS` (`131–204 ms` on the single Command Processor thread). Phase 2 patches reduce per-draw overhead and tile bandwidth; reaching locked `60 FPS` across dense Manhattan requires completing the Plume/XenosRecomp **Native Vulkan Renderer** (`docs/NATIVE_RENDERER_BLUEPRINT.md`).
- **CI Signing Key:** CI currently signs release APKs with a debug keystore unless `ANDROID_KEYSTORE_*` secrets are configured.

---

## Roadmap

- **Phase 1 — Native UI & Seamless Boot (Completed / Device-Verified Core):**
  - [x] 4.27s boot via deferred pipeline preload (`0019`) & `21.8 MB` Vulkan cache persistence (`0018`)
  - [x] Native `UIMainMenu` (`OPTIONS`) & Pause (`PORT OPTIONS` + row-9 highlight) integration
  - [x] High-DPI swapchain-res Options Hub, swipe scrolling, live apply, square icon
- **Phase 2 — 60–120 FPS Performance (In Progress):**
  - [x] Per-frame `wos: perf` hardware telemetry (`_015.log`)
  - [x] Native-Res OOM guard, 60/120 Hz presentation unlock, `-O3` + ThinLTO + register-local codegen
  - [x] Lock-free `RequestRanges`, dynamic UBOs, sampler/descriptor caches, Mali tight `renderArea`
  - [ ] Port Plume + `XenosRecomp` Native WoS Vulkan Renderer + city strip-merge hook (`0x8291F948`)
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

See [BUILDING.md](file:///storage/emulated/0/WOB/BUILDING.md), [PORT_PROGRESS.md](file:///storage/emulated/0/WOB/PORT_PROGRESS.md), and [NATIVE_RENDERER_BLUEPRINT.md](file:///storage/emulated/0/WOB/docs/NATIVE_RENDERER_BLUEPRINT.md) for cross-compile, SDK patch, Android APK, and Native Vulkan renderer architecture details.
