# Reusable components

What exists already, where, and under which license, mapped to the needs of this port. "Used"
means it is part of the build; "Design" means it shaped a requirement without code moving;
"Rejected" means it was considered and ruled out, with the reason.

## Used in the build

| Component | Source | License | Where | Notes |
|---|---|---|---|---|
| ReXGlue SDK v0.12.0 (codegen tool, runtime, kernel, XAM, XBD, Xenos GPU, UI, HID, APU, filesystem, settings, overlays) | rexglue/rexglue-sdk @ 80d48f47 | BSD-3-Clause | `third_party/rexglue-sdk` (submodule) + `patches/rexglue-sdk/` | Six local patches (ARCHITECTURE.md). The SDK's own `thirdparty/` submodules (SDL3, imgui, glslang, FFmpeg, libmspack, tomlplusplus, simde, xxHash, tlsf, VMA, Vulkan-Headers, excrypt, spdlog, inja, cli11) come with `git submodule update --init --recursive`. |
| SDL3 (host window, input, touch, gamepads, Android activity) | SDL via the SDK's `thirdparty/sdl3` submodule (release-3.4.x) | Zlib | Built by the SDK's `rexui-sdl3`/`rexhid-sdl3`/`rexapu-sdl3` drivers; Java classes reused by the Android project | Patch 0003 adds the touch translation the SDK's driver lacked. |
| Dear ImGui (overlays, layout editor) | via the SDK (`rexbase` embeds it) | MIT | `src/touch/overlay.cpp` includes `<imgui.h>` | The SDK's UI module owns the context; overlays draw into it. |
| Android Gradle plugin / Gradle / NDK | Google | Apache-2.0 / Apache-2.0 / Apache-2.0 + LLVM | `android/` | Versions pinned: AGP 8.5.2, Gradle 8.14.3 in CI, NDK 30.0.16248370 (r30, Clang 21). |
| OpenSSL (archive decryption in CI) | Runner-provided | Apache-2.0 | `scripts/fetch-game.sh` | Only for the player's own encrypted upload. |

## Written for this port (this repository, no upstream code)

| Component | Path | Purpose |
|---|---|---|
| Touch layout model + JSON | `src/touch/layout.*`, `src/touch/json.*` | Normalized coordinates, default Web of Shadows layout, persistence through a small standard-C++ JSON reader/writer. |
| Touch state machine | `src/touch/state.*` | Pointer events (multi-touch) to Xbox 360 pad state; sticks with deadzone; thread-safe between the UI and title threads. |
| HID driver + code module | `src/touch/driver.*`, `src/touch/module.*` | `rex::hid::IInputDriver` named `touch`, served by an `IDriverModule` code module so no plugin library is needed. |
| UI listener | `src/touch/listener.*` | `rex::ui::IUIEventListener` consuming the SDK's `TouchEvent`s and resize/focus events. |
| Overlay + layout editor | `src/touch/overlay.*` | Always-on `DialogBase` drawing the controls with ImGui; drag-to-move, per-control size/visibility, reset, save. |
| Settings | `src/touch/settings.*` | `touch.*` setting owner (enabled, opacity, scale, labels, layout JSON, edit mode). |
| Hash table hook | `src/hooks/hash_table.cpp` | Behavior re-implementation of the upstream's guarded `sub_82A1ACF0` (upstream has no license; nothing copied). |
| Unresolved-call handler | `src/hooks/unresolved.cpp` | Registers the handler of SDK patch 0004; logs the guest address for the manifest. |
| Host glue | `src/wos/port.*`, `src/wos/paths.*`, `src/main.cpp` | Settings defaults, module registration, overlay registration, lifecycle. |
| Android project | `android/` | Gradle files, manifest, `MainActivity` (SDLActivity subclass), resources. |
| CI | `.github/workflows/build.yml`, `scripts/fetch-game.sh` | Tests, Android APK, Windows EXE, checksums, release. |
| SDK patch tooling | `scripts/sdk_patches/edit_sdk.py`, `regenerate.sh`, `scripts/apply-sdk-patches.sh` | Anchor-checked source of the patch series, regeneration, idempotent application. |

## Design references (no code taken; no license to take it under)

| Component | Source | What was taken as a requirement |
|---|---|---|
| Virtual controller with XML/JSON layouts per game, analog sticks, multi-touch, visible press feedback | Psi Touch, AndroidCore_OpenTouch | The layout model (normalized coordinates, per-control size), sticks driven by pointer deltas, persistence, gamepad alongside touch. |
| Android packaging of a recompiled Xbox 360 title (AGP/NDK choices, SDL Java reuse, `sensorLandscape`, shared storage + `MANAGE_EXTERNAL_STORAGE`, Vulkan feature, 16 KiB page alignment, CI on tags with checksums) | Black-Android (MIT) | Adopted as facts (REFERENCE_ANALYSIS.md); the Gradle files here are written for this project's layout and differ in NDK version, `extractNativeLibs`, and the game source. |
| SDL3 entry conventions | Yodecomp (CC0), SDL3's own `SDL_main.h`/`SDLActivity.java` | `SDL_main.h` on Android renames `main` to `SDL_main`; `SDLActivity.getArguments()` passes the Android folders; `onResume` gating for the storage permission. |

## Rejected

| Component | Reason |
|---|---|
| Xenia (emulator) as the runtime | The target is a recompilation, not emulation; the SDK already derives from Xenia. |
| XenonRecomp / UnleashedRecomp project templates | Superseded by the SDK's own `rexglue init` template and current API (`TitleApp`, `REX_TITLE_APP`). |
| XboxXBERecomp | Original-Xbox XBE only. Not applicable to an Xbox 360 XEX title. |
| Upstream's `unregistered_func_handler.h` (mini PPC interpreter) | Unlicensed; also unnecessary with the current generator's `.pdata` discovery and `[entrypoint.functions]`. Re-evaluate after codegen (WOS-HOOK-02). |
| Upstream's `frame_generation.h` / `perf_monitor.h` / `diagnostic_sentinel.h` | D3D12/FSR-specific or Windows-only diagnostics; unlicensed. The SDK's perf counters cover telemetry. |
| Upstream's `indirect_call_hooks.h` (Win32 IAT patching) | Patches the old runtime's import table; the current SDK exposes a hook point instead (patch 0004). |
| Psi Touch / OpenTouch touch libraries | No license. Re-implemented from the requirements. |
| A static "monolithic" build (all SDK modules linked into `libmain.so`) | Not supported by the SDK's CMake (modules are SHARED targets loaded through `dlopen`); patch 0005 makes the module model work from an APK instead. |
| Gradle wrapper in the repository | The wrapper jar is a binary; CI uses `gradle/actions/setup-gradle` with a pinned version. |
