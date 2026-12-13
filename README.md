# Spider-Man: Web of Shadows — Android Port (`Web-Of-Shadows-Droid`)

[![Phase](https://img.shields.io/badge/Phase-1%20(Native%20UI%20%26%20Boot)-blue.svg)](#roadmap)
[![Target](https://img.shields.io/badge/Target-Android%20ARM64%20%2F%20Vulkan-3DDC84.svg)](#building--testing)
[![Build Status](https://github.com/Nazatric/Web-Of-Shadows-Droid/actions/workflows/build.yml/badge.svg)](https://github.com/Nazatric/Web-Of-Shadows-Droid/actions/workflows/build.yml)
[![License](https://img.shields.io/badge/License-GPL--3.0-lightgrey.svg)](LICENSE)

Native **Android ARM64** static recompilation port of **Spider-Man: Web of Shadows** (`Title ID: 41560815`, Xbox 360 PowerPC) powered by **ReXGlue** (`Vulkan` / `Xenos` GPU, `SDL3`, and native `XAM` runtime).

> [!NOTE]
> **Transparent Work-in-Progress:** This port boots to 3D gameplay on physical Android ARM64 hardware (`Mali-G720 MC7`, Poco X7 Pro), but it is an active engineering WIP. Percentages below reflect verified device and CI status—never inflated estimates.

---

## Subsystem Progress

| Subsystem | Progress | Status & Real Notes |
| :--- | :--- | :--- |
| **Core Runtime & Boot** | `████████░░` **80%** | Static PowerPC → ARM64 codegen (`14.5 MB` `default.xex`), scalar fallback interpreter, bionic `ucontext` fibers (`0007`), and deferred stored-pipeline preload (`0019`) to remove the 50–62s cold/warm startup stall. |
| **Graphics & Vulkan** | `██████░░░░` **60%** | Boots Bink FMVs, front-end menus, and 3D gameplay on Mali/Adreno (`0009`, `0014`, `0016`, `0018`). Internal res scaling (`0.5x–2.0x`), MSAA/FXAA/Aniso, and FPS limiter wired; mobile GPU/CPU frame pacing still in progress (Phase 2). |
| **Native UI Integration** | `███████░░░` **75%** | Native swapchain-res C++/ImGui Options Hub (`Chakra Petch` vector TTF, `GAME.XEPACK` art, crimson rules), native `UIMainMenu` `OPTIONS` injection (`0x82637DC0`), and native `IGO3DScrapbook_Options` Pause Menu `PORT OPTIONS` injection (`0x825F9AB8`). |
| **Controls & Touch** | `███████░░░` **70%** | Context-aware touch layout (`src/touch/state.cpp`): floating left stick + outer-rim auto-sprint, direct screen-drag camera look (no right stick), visible menu-nav pills when no gamepad is connected, strict Visual == Hitbox invariant, and SDL3 physical controller support. |
| **Saves & Storage** | `███████░░░` **75%** | `LauncherActivity` ISO extractor (`XDVDFS`), SHA-256 verification, and persistent guest saves under `/storage/emulated/0/WOB/user/`. |
| **Audio** | `███████░░░` **70%** | `apu` gain, mute, surround mix, and stereo-force controls wired; Bink & in-game audio active on device. |
| **Performance & Lifting** | `██░░░░░░░░` **20%** | JQ worker idle yield (`0x82962F78`/`0x82962FCC`), 60 Hz VBlank pacing (`0017`), and pipeline cache persistence (`0018`). Full Simpleperf/Ghidra hotspot profiling & C++ lifting scheduled for Phase 2. |

---

## Verified Working, In Progress & Known Issues

### Verified Working
- **Android ARM64 Build & Codegen Pipeline:** CI builds `libmain.so` (title-linked APK), host `rexglue` codegen tool, and unit tests (`wos_touch_test`, `wos_runtime_test`, `wos_fiber_ucontext_test`).
- **Device Bring-Up (Poco X7 Pro / Mali-G720 MC7):** Launcher ISO extraction into `/storage/emulated/0/WOB/game/`, Bink cutscenes, Title Screen, Main Menu (`NEW GAME`, `LOAD GAME`, `OPTIONS`), Pause Menu, and Prelude 3D gameplay.
- **Native Main Menu Integration:** `OPTIONS` row natively injected below `CREDITS` (`src/hooks/menu_options_hooks.cpp`), navigable via D-Pad, left stick, physical controller, and direct touch.

### Implemented in Code (Pending Hardware Device Verification)
- **Fast Boot (`patches/rexglue-sdk/0019-vulkan-defer-stored-pipeline-preload.patch`):** Defers synchronous compilation of the 299 stored Vulkan graphics pipelines at startup when `async_shader_compilation` is enabled (addressing the 50.5s–62.5s black boot stall observed in `LOGS/Spiderman Web Of Shadows_010.log` & `_011.log`).
- **Native Swapchain Vector Typography & Theme (`src/wos/menu_font.cpp`, `src/touch/overlay.cpp`):** Embedded `ChakraPetch-Regular.ttf` rasterized at physical panel density (`io.DisplayFramebufferScale`), dark crimson row highlight + red left accent bar, and strict `Visual == Hitbox` touch gating (`SetUiPillsVisible`).
- **Native In-Game Pause `PORT OPTIONS` Row (`0x8263A988`, `0x825F9AB8`, `0x825F9D60`):** Appends `PORT OPTIONS` directly inside the Pause Menu's `OPTIONS` list (`IGO3DScrapbook_Options`), opening port Options without leaving the Pause Menu.

### Known Issues
- **3D Frame Rate (Phase 2 Target):** Gameplay currently runs below target mobile frame rates (`~10–30 FPS` depending on scene/preset); Mali EDRAM/readback elimination and hot-loop C++ lifting are next.
- **CI Signing Key:** CI currently signs APKs with a debug keystore unless `ANDROID_KEYSTORE_*` secrets are configured.

---

## Roadmap

- **Phase 1 — Native UI & Seamless Boot (Current):**
  - [x] Native `UIMainMenu` `OPTIONS` injection & full-screen C++/Vulkan Options Hub
  - [x] Dedicated touch layout (left floating stick + direct screen-drag camera)
  - [ ] Device-verify `0019` deferred pipeline preload (eliminate 50s+ black boot)
  - [ ] Device-verify `Chakra Petch` swapchain-res UI, `Visual == Hitbox` menu pills, and native Pause `PORT OPTIONS` row
- **Phase 2 — 60–120 FPS Performance:**
  - [ ] Simpleperf + monotonic frame-time breakdown (CPU guest vs. Vulkan queue)
  - [ ] Eliminate per-frame mobile tile readbacks / redundant resolves on Mali & Adreno
  - [ ] Progressive native C++ lifting of top guest hotspots (`r/decomps` hybrid pattern)
- **Phase 3 — Polish & Packaging:**
  - [ ] Release packaging, updated storage migration (only when explicitly enabled)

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

See [BUILDING.md](file:///storage/emulated/0/WOB/BUILDING.md) and [PORT_PROGRESS.md](file:///storage/emulated/0/WOB/PORT_PROGRESS.md) for cross-compile, SDK patch, and Android APK instructions.
