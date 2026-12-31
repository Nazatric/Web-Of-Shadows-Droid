# Spider-Man: Web of Shadows // Android

<p align="center">
  <img src="docs/assets/wos-art.jpg" alt="Spider-Man: Web of Shadows app icon" width="180">
</p>

<p align="center">
  <img src="docs/assets/wos-logo.png" alt="Spider-Man: Web of Shadows" width="880">
</p>

<p align="center">
  <a href="BUILDING.md"><img src="https://img.shields.io/badge/PLATFORM-ANDROID%20ARM64-3DDC84?style=for-the-badge" alt="Platform: Android ARM64"></a>
  <img src="https://img.shields.io/badge/GRAPHICS-VULKAN-D92332?style=for-the-badge" alt="Graphics: Vulkan">
  <a href="https://github.com/Nazatric/Web-Of-Shadows-Droid/actions/workflows/build.yml"><img src="https://img.shields.io/github/actions/workflow/status/Nazatric/Web-Of-Shadows-Droid/build.yml?branch=main&style=for-the-badge&label=CI" alt="CI Status"></a>
  <img src="https://img.shields.io/badge/STATUS-ACTIVE%20WIP-E5E7EB?style=for-the-badge" alt="Status: Active WIP">
</p>

## Overview

A static PowerPC-to-ARM64 recompilation of **Spider-Man: Web of Shadows** (Xbox 360, Title ID `41560815`) for Android, built on the ReXGlue SDK with SDL3 and dual Vulkan backends. The title's guest code is recompiled ahead of time; the APK runs natively on the device with no PC required at runtime. The project is an active work-in-progress focused on native renderer performance, visual parity, and clean mobile controls.

## Architecture

```mermaid
flowchart LR
  Title["Recompiled PPC Title<br/>default.xex to ARM64 C++"]
  Runtime["ReXGlue Runtime<br/>Kernel / Filesystem / XAM / APU"]
  GPU["Dual GPU Backends<br/>Native Plume Vulkan<br/>Xenos Compat Vulkan"]
  Surface["SDL3 Android Surface<br/>Native Touch Overlay<br/>In-Game Port Options"]

  Title --> Runtime --> GPU --> Surface
```

The host shell lives in `src/` and `android/`. The native renderer (`src/gpu/native/renderer/` + `third_party/plume`) translates the title's draws directly to Vulkan; the compatibility path uses the SDK's Xenos emulation layer. Both feed the same SDL3 Android surface, where the swapchain-resolution C++ overlay renders the touch controls and the port Options menu.

## Renderer Comparison

| | Native (Plume Vulkan) | Xenos (Compat) |
| :--- | :--- | :--- |
| Role | Default Android path (`wos.renderer = native_vulkan`) | Restart-scoped fallback (`wos.renderer = xenos_fallback`) |
| Pipeline | Host-native Vulkan path in `src/gpu/native/renderer/` plus Plume | SDK Xenos-to-Vulkan emulation with Xenos tuning flags |
| Visual status | Active development; direct BC1-BC5 decode, zero-copy resolve hand-offs, and per-pass GPU timing | Legacy/fallback path; keeps the classic Xenos pipeline toggles |
| Boot & shader cache | Persistent `VkPipelineCache`; PowerVR Rogue (`vendor 0x1010`) skips boot PSO/shader prewarm and builds pipelines lazily to avoid boot stalls | Xenos async shader compile option |
| Live resolution | Internal resolution presets from `0.5x (360p)` to `2x (1440p)` or `NATIVE (PANEL)`, applied live | `1x / 2x / 3x` presets; changes apply after relaunch and may clamp on non-sparse GPUs |
| Anti-aliasing | MSAA (`OFF / 2X / 4X`), post-process `OFF / FXAA`, anisotropic filtering `AUTO / OFF / 2X..16X`, all live | Native 2x MSAA, post-process `OFF / FXAA / FXAA+`, anisotropic override, 16-bit gamma target |
| Best use case | Normal play and performance testing on Mali/Adreno | Comparing behavior or working around a Native renderer/driver artifact |

Latest device log (`LOGS/Spiderman Web Of Shadows_011.log`, Mali-G720 MC7, 2400x1080 at 1.5x, 60 FPS cap): zero crashes across a 3+ minute session (menus, swinging, combat, cutscenes), steady 3D visuals and inline prompt alignment; performance optimization at 1080p is ongoing. The Choose-a-Path overlay, simultaneous 2-button QTE, Black Suit theme, and PowerVR lazy-pipeline updates below are unit/CI-verified and pending final on-device visual confirmation.

## Setup Guide (BYOG)

**No copyrighted game files are included in this repository.** You must own and dump your own Xbox 360 copy of *Spider-Man: Web of Shadows* (Title ID `41560815`). The launcher verifies the extracted `default.xex` against the SHA-256 recorded by the build when one is present.

On the device, everything lives under `/storage/emulated/0/WOB/`:

```text
/storage/emulated/0/WOB/
  game/          Extracted game files (default.xex at the top level)
  game-partial/  Staging folder during ISO extraction (renamed to game/ when complete)
  LOGS/          Game log, launcher.log, logcat.txt
  cache/         Vulkan pipeline / shader / PSO cache
  mods/          Drop-in TexMod `.tpf` texture mods (optional)
  user/          Guest save data
  Spiderman Web Of Shadows.toml  Saved settings
```

1. Install the `Spiderman-Web-Of-Shadows-Android-ARM64.apk` build (or build it from source; see [BUILDING.md](BUILDING.md)).
2. Open the app and grant **All files access** for `/storage/emulated/0/WOB/` when prompted (Android 8-10 ask for storage permissions instead).
3. Tap the ISO button, pick your legally owned Xbox 360 ISO from Android's file picker, and wait for extraction into `game/` to finish. The image is read in place and nothing is uploaded.
4. Tap **Play**. Later launches can start the game directly once `game/default.xex` is in place.

## Port Features & In-Game Options

The options hub is native C++/ImGui rendered at the swapchain resolution with the bundled Chakra Petch vector font, and is injected into both the original Main Menu (`OPTIONS`, `0x82637DC0`) and the In-Game Pause Menu (`PORT OPTIONS`, `0x825F9AB8`, row-9 highlight fix at `0x825CB81C`).

| Group | Implemented in this repository |
| :--- | :--- |
| Renderer & Display | Native Plume / Xenos renderer switch (relaunch), performance presets (`FAST (MOBILE)`, `CONSOLE`, `HIGH`), live internal resolution (`360p` through `NATIVE (PANEL)` and `2x (1440P)`), title refresh rate, aspect mode (`ULTRAWIDE HOR+`, `16:9 CLASSIC`, `STRETCH FILL`), expand 16:9 cutscenes, on-screen FPS counter |
| Graphics | Native MSAA `OFF/2X/4X`, post-process AA `OFF/FXAA`, anisotropic filtering `AUTO/OFF/2X..16X`, VSync, mailbox present (Xenos), FPS limit `MAX/30/45/60/90/120`, Xenos async shader compile, occlusion queries, page refresh, and swapchain dithering |
| Touch & Controller | Context-aware on-screen controls with floating left stick, outer-rim auto-sprint, screen-drag camera, Kenney sprite icons, auto-hide in menus/cutscenes, visible layout editor (move, resize, show/hide, reset), Choose-a-Path Red/Black story overlay with selection + confirm controls, labeled simultaneous 2-button QTEs, Black Suit crimson icon/hint theming (never Classic blue fallback), and physical controller support through SDL3 over USB or Bluetooth |
| Audio & Game | Mute all audio, mute when unfocused, surround mix, force stereo output (restart), controller vibration, in-game brightness, easy web swinging, auto-sprint on stick rim |
| Saves & Mods | Save overview (autosave and save slots read from the game's data), mods folder listing, drop-in TexMod `.tpf` texture mod support (DDS/PNG/TGA/BMP decode, live toggle scan), settings saved to the WOB config file |
| Tweaks & Session | Xenos vblank rate, `DEVELOPER DIAGNOSTICS` toggle (default `OFF`; gates guest state and cache paths), restart application, close menu, quit to Android |

Touch controls follow the same state machine as the port: hidden (visuals and hitboxes) during boot curtains, loading, Bink movies, and while the Port Options menu is open. Controller navigation (`D-Pad`, `A`, `B`, `LB/RB`) works natively without Android view focus traversal.

## Troubleshooting & Reporting Bugs

- **Logs:** `/storage/emulated/0/WOB/LOGS/` contains the game log (`Spiderman Web Of Shadows_*.log`), `launcher.log`, and `logcat.txt`. The launcher copies the device log after the game exits, including crash backtraces.
- **Artifacts or black frames on one backend:** switch `RENDERER` in `Graphics` between `NATIVE VULKAN (FAST)` and `XENOS (COMPAT)` and relaunch (the row is marked `*` because the change applies on next launch). PowerVR Rogue devices (`vendor 0x1010`) use lazy pipeline/shader compilation by design; Mali/Adreno keep the normal warm-cache path.
- **Frame rate or thermals:** lower `INTERNAL RESOLUTION`, start from the `FAST (MOBILE)` preset, or adjust `FPS LIMIT` in `Graphics`.
- **Settings:** saved to `/storage/emulated/0/WOB/Spiderman Web Of Shadows.toml`; the touch layout can be restored with `RESET DEFAULT TOUCH LAYOUT` under `CONTROLS`.
- **Reporting:** open a [bug report](https://github.com/Nazatric/Web-Of-Shadows-Droid/issues/new?template=bug_report.yml) or [device report](https://github.com/Nazatric/Web-Of-Shadows-Droid/issues/new?template=device_report.yml) and attach the relevant `LOGS/` files. Device-specific reports should include SoC/GPU, renderer, resolution, and measured FPS.

## Building & Testing

Host unit tests (no game files or SDK needed when `REXSDK_DIR` is omitted):

```bash
cmake -S . -B out/tests -G Ninja -DWOS_BUILD_TESTS=ON -DWOS_TOUCH_TESTS_ONLY=ON
cmake --build out/tests
ctest --test-dir out/tests --output-on-failure
```

The suite covers the touch model (`wos_touch_test` — including RVB story choice, multi-button QTE/chord taps, and suit theming), runtime/hook logic (`wos_runtime_test`), bind memo (`wos_bind_memo_test`), swapchain rotation (`wos_swapchain_rotation_test`), TexMod/TPF loading (`wos_tex_mods_test`, `wos_tpf_loader_test`), and direct BC1-BC5 + packed mip-tail decode (`wos_texture_bc_test`). The CI workflow (`.github/workflows/build.yml`) builds all of these targets, runs the arm64 fiber switch test, validates all bundled SPIR-V shader modules, builds the host codegen tool, and packages the Android APK. See [BUILDING.md](BUILDING.md) for full toolchain requirements.

### Log Analyzer

`tools/analyze_wos_log.py` uses Python 3 stdlib only to summarize the newest `LOGS/` file or a given log:
- `python3 tools/analyze_wos_log.py [log]` prints the renderer session header, 600-frame `[perf]` table, and worst 10 `[hitch-gpu]` spikes.
- `python3 tools/analyze_wos_log.py --compare old.log new.log` prints side-by-side steady-state gameplay averages (draws/frame >= 100; override with `--min-draws`).
- `python3 tools/analyze_wos_log.py --self-test` runs synthetic parser checks without any log files.

### Shader Cache Inspector

`tools/inspect_shader.py` uses Python 3 stdlib only to inspect `assets/shaders/wos_shader_cache.cpp.gz` (ZSTD blob + SMOL-V modules):
- `python3 tools/inspect_shader.py --list` summarizes VS/PS entries, per-variant module counts/sizes, and FP16 relaxed-precision modules.
- `python3 tools/inspect_shader.py --hash <hex_hash>` prints exact per-variant metadata (stage, inputs/outputs, bindings, push/spec constants, `RelaxedPrecision`) and disassembly; add `--variant full|pos|vel|all` to choose variants (default `trimmed`).
- `python3 tools/inspect_shader.py --search-op cube` finds shaders by opcode, decoration, or alias (e.g. `ImageSampleExplicitLod`, `RelaxedPrecision`, `ImageSample*`); falls back to a built-in scanner if `spirv-dis` is unavailable.
- `python3 tools/inspect_shader.py --self-test` runs synthetic decoder/metadata/search checks without the cache.

## Credits & Disclaimer

Built on open-source work in `third_party/` and related dependencies:

- **ReXGlue SDK** (`third_party/rexglue-sdk`, v0.12.0) and patches in `patches/rexglue-sdk/` - Xbox 360 static recompilation runtime.
- **Native Vulkan Renderer Base** (`src/gpu/native/renderer/`, BSD 3-Clause, `LICENSE.upstream`) - adapted from open-source Xbox 360-to-Vulkan native rendering work (goliath-tilers / Rien Gupta) and PS5 Web of Shadows native renderer hook architecture.
- **Plume** (`third_party/plume`, MIT, renderbag and contributors) - Vulkan abstractions.
- **SMOL-V** (`third_party/smolv`, public domain, Aras Pranckevicius) - SPIR-V compression codec.
- **Zstandard** (`third_party/zstd`, BSD/GPLv2, Meta Platforms) - module compression.
- **RenderDoc API header** (`third_party/renderdoc`, MIT, Baldur Karlsson).
- **Kenney Mobile Controls** (`third_party/kenney-mobile-controls`, CC0, Kenney) - touch sprite artwork.
- **Chakra Petch** (`assets/fonts/ChakraPetch-Regular.ttf`, SIL Open Font License 1.1, Cadson Demak) - bundled UI font.
- **SDL3** - windowing, input, and Android surface integration through the ReXGlue SDK.

*Spider-Man: Web of Shadows* and all related characters, artwork, and game assets are the property of their respective rights holders. This is an unofficial, non-commercial community porting project, not affiliated with or endorsed by Marvel, Activision, or any console manufacturer.
