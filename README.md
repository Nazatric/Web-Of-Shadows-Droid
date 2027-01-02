# Spider-Man: Web of Shadows for Android

<p align="center">
  <img src="docs/assets/wos-art.jpg" alt="Spider-Man: Web of Shadows app icon" width="164">
  <br><br>
  <img src="docs/assets/wos-logo.png" alt="Spider-Man: Web of Shadows" width="760">
</p>

<p align="center">
  <a href="https://github.com/Nazatric/Web-Of-Shadows-Droid/actions/workflows/build.yml"><img src="https://img.shields.io/github/actions/workflow/status/Nazatric/Web-Of-Shadows-Droid/build.yml?branch=main&style=flat-square&label=CI" alt="CI status"></a>
  <img src="https://img.shields.io/badge/platform-Android%20ARM64-3DDC84?style=flat-square" alt="Platform: Android ARM64">
  <img src="https://img.shields.io/badge/graphics-Vulkan-D92332?style=flat-square" alt="Graphics: Vulkan">
  <img src="https://img.shields.io/badge/status-work%20in%20progress-E5E7EB?style=flat-square" alt="Status: work in progress">
  <img src="https://img.shields.io/badge/version-v1.1%20(pre--release)-D92332?style=flat-square" alt="Version: v1.1 pre-release">
</p>

This is a native ARM64 port of *Spider-Man: Web of Shadows* (Xbox 360, title ID `41560815`) to Android. The game's PowerPC code is recompiled ahead of time with the ReXGlue SDK, so the APK runs the title directly with SDL3 and Vulkan and needs no PC at runtime.

The port is still in development. The native renderer boots on Mali and Adreno, and gameplay, menus, saves and mod loading work. Renderer performance and visual parity still need work.

## Project status

| Area | Current state |
| :--- | :--- |
| Boot and gameplay | The recompiled title boots on Mali and Adreno with the native Plume renderer. Play, save and load, pause and the original menus work. |
| Renderer | Native Plume Vulkan path with BC1-BC5 decode, live resolution and AA settings, and a persistent `VkPipelineCache`. The Xenos compat path stays available as a fallback. |
| Port UI | Native C++/ImGui options at swapchain resolution, injected into the original Main Menu and Pause Menu, with an in-tree `v1.1` pre-release label (not a GitHub release). |
| Language | Game text language selector in Port Options (`ENGLISH`, `PORTUGUÊS (BRASIL)`, `ESPAÑOL`, `FRANÇAIS`, `DEUTSCH`, `ITALIANO`, `AUTO (SYSTEM)`). English is the default; changes apply after relaunch. Official FR/DE/ES/IT packs are the game's own; PT-BR is an embedded machine translation. No `game/` file is modified. |
| Touch and controllers | Context-aware touch controls with a story-choice overlay and multi-button QTE support, plus USB and Bluetooth controllers through SDL3. |
| Mods | Drop-in `.wosmod` archives, TexMod `.tpf` files and extracted texture mod folders in `mods/`. |
| Still open | Frame time at higher internal resolutions, Mali/Adreno visual differences, hardware checks for the newest story-choice, QTE, Black Suit and PowerVR changes, and a device pass over the language selector and PT-BR strings. |

The latest device run on record is `LOGS/Spiderman Web Of Shadows_011.log` on a Mali-G720 MC7 (2400x1080 at 1.5x, 60 FPS cap): no crashes across more than three minutes of menus, swinging, combat and cutscenes. The recent Choose-a-Path, two-button QTE, Black Suit and PowerVR lazy-pipeline changes pass host tests and the CI test jobs. They still need a visual pass on a device.

## Architecture

```mermaid
flowchart LR
  Title["Recompiled PPC Title<br/>default.xex to ARM64 C++"]
  Runtime["ReXGlue Runtime<br/>Kernel / Filesystem / XAM / APU"]
  GPU["Dual GPU Backends<br/>Native Plume Vulkan<br/>Xenos Compat Vulkan"]
  Surface["SDL3 Android Surface<br/>Native Touch Overlay<br/>In-Game Port Options"]

  Title --> Runtime --> GPU --> Surface
```

The host shell lives in `src/` and `android/`. The native renderer in `src/gpu/native/renderer/` and `third_party/plume` translates the title's draws straight to Vulkan. The Xenos compat path uses the SDK's Xenos emulation layer. Both feed the same SDL3 Android surface, where the swapchain-resolution C++ overlay draws touch controls and the port options menu.

## Setup

No game files are included in this repository. You need your own dump of the Xbox 360 version (title ID `41560815`). When `default.xex` is present, the launcher checks its SHA-256 against the value recorded at build time.

On the device, the app uses `/storage/emulated/0/WOB/`:

```text
/storage/emulated/0/WOB/
  game/          Extracted game files (default.xex at the top level)
  game-partial/  Staging folder while extracting an ISO; renamed to game/ when done
  LOGS/          Game log, launcher.log and logcat.txt
  cache/         Vulkan pipeline, shader and PSO caches
  mods/          Optional .wosmod, .tpf or extracted texture mods
  user/          Guest save data
  Spiderman Web Of Shadows.toml  Saved settings
```

1. Install `Spiderman-Web-Of-Shadows-Android-ARM64.apk`, or build it from source. See [BUILDING.md](BUILDING.md).
2. Open the app and grant All files access for `/storage/emulated/0/WOB/` when asked. Android 8 through 10 ask for storage permission instead.
3. Tap the ISO button, select your own Xbox 360 ISO, and wait for extraction into `game/` to finish. The image is read in place and nothing is uploaded.
4. Tap Play. After the first extraction, later launches can start directly from `game/default.xex`.

## Port features and options

The options hub is native C++/ImGui rendered at swapchain resolution with the bundled Chakra Petch font. Open it from the original Main Menu (`OPTIONS`, `0x82637DC0`) or the in-game Pause Menu (`PORT OPTIONS`, `0x825F9AB8`; the row-9 highlight is fixed at `0x825CB81C`).

| Group | What it covers |
| :--- | :--- |
| Renderer and display | Native Plume or Xenos backend (next launch), performance presets (`FAST (MOBILE)`, `CONSOLE`, `HIGH`), live internal resolution (`360p` through `NATIVE (PANEL)` and `2x (1440P)`), title refresh rate, aspect mode (`ULTRAWIDE HOR+`, `16:9 CLASSIC`, `STRETCH FILL`), expand 16:9 cutscenes, on-screen FPS counter |
| Language and text | Game text language (`ENGLISH`, `PORTUGUÊS (BRASIL)`, `ESPAÑOL`, `FRANÇAIS`, `DEUTSCH`, `ITALIANO`, `AUTO (SYSTEM)`), applied after relaunch. Official FR/DE/ES/IT packs ship with the game; the PT-BR table is machine-translated from the English pack and overridden at runtime without touching `game/` |
| Graphics | Native MSAA `OFF / 2X / 4X`, post-process AA `OFF / FXAA`, anisotropic filtering `AUTO / OFF / 2X..16X`, VSync, mailbox present (Xenos), FPS limit `MAX / 30 / 45 / 60 / 90 / 120`, Xenos async shader compile, occlusion queries, page refresh, swapchain dithering |
| Touch and controller | Context-aware on-screen controls, floating left stick, outer-rim auto-sprint, screen-drag camera, custom WoS-style touch icons, auto-hide in menus and cutscenes, layout editor (move, resize, show/hide, reset), Choose-a-Path Red/Black overlay with selection and confirm buttons, labels on both buttons during two-button QTEs, Black Suit crimson theming with no Classic blue fallback, USB and Bluetooth controllers through SDL3 |
| Audio and game | Mute all audio, mute when unfocused, surround mix, force stereo output (restart), controller vibration, in-game brightness, easy web swinging, auto-sprint on stick rim |
| Saves and mods | Save overview (autosave and slots read from game data), mods folder listing, drop-in `.wosmod` and `.tpf` mods with live toggle scan, settings saved to the WOB config file |
| Tweaks and session | Xenos vblank rate, `DEVELOPER DIAGNOSTICS` toggle (default off; gates guest state and cache paths), restart app, close menu, quit to Android |

Touch controls follow the same state machine as the port. Their visuals and hitboxes stay hidden during boot curtains, loading, Bink movies and while Port Options is open. Controller navigation (D-pad, A, B, LB/RB) runs in native C++ without Android view focus traversal.

Language selection is restart-scoped (`wos.language`: `en`, `pt_br`, `es`, `fr`, `de`, `it`, or `auto`) and is stored in the WOB settings file. English is the default. French, German, Spanish and Italian load the game's original `GLOBALTEXT_*` packs by forcing the guest language id at `0x825E09AC`; Brazilian Portuguese loads the English pack and replaces the 5050 loaded string pointers in guest memory at `0x825E0A9C` with the embedded translation table. The Portuguese table is machine-translated, so expect rough phrasing in some mission and tutorial strings; the original game files stay untouched. See [docs/LOCALIZATION.md](docs/LOCALIZATION.md).

## Renderer paths

| | Native (Plume Vulkan) | Xenos (compat) |
| :--- | :--- | :--- |
| Role | Default Android path (`wos.renderer = native_vulkan`) | Restart-scoped fallback (`wos.renderer = xenos_fallback`) |
| Pipeline | Host-native Vulkan path in `src/gpu/native/renderer/` plus Plume | SDK Xenos-to-Vulkan emulation with Xenos tuning flags |
| Visual status | Active development; direct BC1-BC5 decode, zero-copy resolve hand-offs, per-pass GPU timing | Legacy fallback; keeps the classic Xenos pipeline toggles |
| Boot and shader cache | Persistent `VkPipelineCache`; PowerVR Rogue (`vendor 0x1010`) skips boot PSO/shader prewarm and builds pipelines lazily to avoid boot stalls | Xenos async shader compile option |
| Live resolution | `0.5x (360p)` through `2x (1440p)` and `NATIVE (PANEL)`, applied live | `1x / 2x / 3x`, applied after relaunch; may clamp on non-sparse GPUs |
| Anti-aliasing | MSAA (`OFF / 2X / 4X`), post-process `OFF / FXAA`, anisotropic `AUTO / OFF / 2X..16X`, all live | Native 2x MSAA, post-process `OFF / FXAA / FXAA+`, anisotropic override, 16-bit gamma target |
| Best for | Normal play and performance testing on Mali and Adreno | Comparing behavior or working around a native renderer or driver artifact |

## Build and test

Host unit tests do not need game files or the SDK when `REXSDK_DIR` is omitted:

```bash
cmake -S . -B out/tests -G Ninja -DWOS_BUILD_TESTS=ON -DWOS_TOUCH_TESTS_ONLY=ON
cmake --build out/tests
ctest --test-dir out/tests --output-on-failure
```

The suite covers the touch model (`wos_touch_test`, including RVB story choice, multi-button QTE and chord taps, and suit theming), runtime and hook logic (`wos_runtime_test`), bind memo (`wos_bind_memo_test`), swapchain rotation (`wos_swapchain_rotation_test`), TexMod and TPF loading (`wos_tex_mods_test`, `wos_tpf_loader_test`) and direct BC1-BC5 plus packed mip-tail decode (`wos_texture_bc_test`).

The CI workflow in `.github/workflows/build.yml` builds all of those targets, runs the arm64 fiber switch test, validates every bundled SPIR-V shader module, builds the host codegen tool and packages the Android APK. Toolchain requirements are in [BUILDING.md](BUILDING.md).

### Log analyzer

`tools/analyze_wos_log.py` uses only the Python 3 standard library and summarizes the newest log in `LOGS/`, or a log path you pass:

- `python3 tools/analyze_wos_log.py [log]` prints the renderer session header, a 600-frame `[perf]` table and the worst 10 `[hitch-gpu]` spikes.
- `python3 tools/analyze_wos_log.py --compare old.log new.log` compares steady-state gameplay averages side by side (draws/frame >= 100; override with `--min-draws`).
- `python3 tools/analyze_wos_log.py --self-test` runs parser checks on synthetic input without log files.

### Shader cache inspector

`tools/inspect_shader.py` uses only the Python 3 standard library to inspect `assets/shaders/wos_shader_cache.cpp.gz` (ZSTD blob plus SMOL-V modules):

- `python3 tools/inspect_shader.py --list` summarizes VS/PS entries, per-variant module counts and sizes, and FP16 relaxed-precision modules.
- `python3 tools/inspect_shader.py --hash <hex_hash>` prints per-variant metadata (stage, inputs/outputs, bindings, push and spec constants, `RelaxedPrecision`) and disassembly. Add `--variant full|pos|vel|all` to pick variants; the default is `trimmed`.
- `python3 tools/inspect_shader.py --search-op cube` searches shaders by opcode, decoration or alias such as `ImageSampleExplicitLod`, `RelaxedPrecision` and `ImageSample*`. It falls back to a built-in scanner when `spirv-dis` is missing.
- `python3 tools/inspect_shader.py --self-test` runs decoder, metadata and search checks on synthetic input without the cache.

## Roadmap

1. Reduce frame time at 720p and above, and close the remaining renderer visual gaps on Mali and Adreno.
2. Finish the adaptive touch work: upgrade-aware control morphs, dual-suit atlas polish, and hardware checks for the story-choice and QTE overlays.
3. Lift the hottest guest loops and spin waits into native C++ where profiling shows a measurable gain.
4. Tighten packaging and documentation for a clean WIP release.

## Troubleshooting

- Logs: `/storage/emulated/0/WOB/LOGS/` holds the game log (`Spiderman Web Of Shadows_*.log`), `launcher.log` and `logcat.txt`. After exit, the launcher copies the device log there, including crash backtraces.
- Black frames or artifacts on one backend: switch `RENDERER` under Graphics between `NATIVE VULKAN (FAST)` and `XENOS (COMPAT)`, then relaunch. The row is marked `*` because the change takes effect on the next launch.
- PowerVR devices: PowerVR Rogue GPUs (`vendor 0x1010`) skip boot PSO and shader prewarm and compile pipelines lazily. Mali and Adreno keep the normal warm-cache path.
- Low FPS or heat: lower `INTERNAL RESOLUTION`, try the `FAST (MOBILE)` preset, or adjust `FPS LIMIT` under Graphics.
- Settings: stored in `/storage/emulated/0/WOB/Spiderman Web Of Shadows.toml`. Restore touch controls with `RESET DEFAULT TOUCH LAYOUT` under CONTROLS.
- Bugs and device reports: open a [bug report](https://github.com/Nazatric/Web-Of-Shadows-Droid/issues/new?template=bug_report.yml) or [device report](https://github.com/Nazatric/Web-Of-Shadows-Droid/issues/new?template=device_report.yml) and attach the relevant `LOGS/` files. Device reports should include SoC/GPU, renderer, resolution and measured FPS.

## Credits

Built on open-source work in `third_party/` and related dependencies:

- ReXGlue SDK (`third_party/rexglue-sdk`, v0.12.0) and patches in `patches/rexglue-sdk/` for Xbox 360 static recompilation
- Native Vulkan Renderer Base (`src/gpu/native/renderer/`, BSD 3-Clause, `LICENSE.upstream`), adapted from open-source Xbox 360-to-Vulkan native rendering work (goliath-tilers / Rien Gupta) and PS5 Web of Shadows native renderer hook architecture
- Plume (`third_party/plume`, MIT, renderbag and contributors) for Vulkan abstractions
- SMOL-V (`third_party/smolv`, public domain, Aras Pranckevicius) for SPIR-V compression
- Zstandard (`third_party/zstd`, BSD/GPLv2, Meta Platforms) for module compression
- RenderDoc API header (`third_party/renderdoc`, MIT, Baldur Karlsson)
- @seez for creating the touch control icons
- Chakra Petch (`assets/fonts/ChakraPetch-Regular.ttf`, SIL Open Font License 1.1, Cadson Demak) for the bundled UI font
- SDL3 for windowing, input and Android surface integration through the ReXGlue SDK

*Spider-Man: Web of Shadows* and all related characters, artwork and game assets belong to their respective rights holders. This is an unofficial, non-commercial community port and is not affiliated with or endorsed by Marvel, Activision or any console manufacturer.
