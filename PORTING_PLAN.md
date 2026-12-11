# Porting plan

Phased plan derived from PORTING_ANALYSIS.md. Status columns are maintained in
PORT_PROGRESS.md; this file is the plan of record. Task IDs are stable.

## Phase 0 — Analysis (done)

| Task | Output |
|---|---|
| WOS-A-01 | Identify the original platform (Xbox 360 XEX, Title ID 41560815) and the porting method (static recompilation) — PORTING_ANALYSIS.md §1–2 |
| WOS-A-02 | Study the five reference repositories and the upstream port; licenses; what is reusable — `references/REFERENCE_ANALYSIS.md`, `references/REUSABLE_COMPONENTS.md` |
| WOS-A-03 | Toolchain and dependency inventory; NDK/LLVM/SDK versions — `references/TOOLS_AND_DEPENDENCIES.md` |
| WOS-A-04 | SDK API surface for the host: `TitleApp`, module/driver system, HID `IInputDriver`, UI events, overlays, settings layers, hook macros — summarized in ARCHITECTURE.md §3 |

## Phase 1 — SDK enablement for Android (done; every library compiles for arm64 in CI, patch 0007's switch tested on arm64)

| Task | Output |
|---|---|
| WOS-SDK-01 | Vendor the SDK as a submodule pinned to v0.12.0 (`third_party/rexglue-sdk`, `.gitmodules`) |
| WOS-SDK-02 | Patch 0001: base platform shims (`rex/main_android.h`, API level, ashmem constants, backtrace without execinfo, no iconv, `log` instead of `pthread rt dl`) |
| WOS-SDK-03 | Patch 0002: CMake platform `android-arm64`, 16 KiB `max-page-size` + `--build-id`, physical offset default, no X11/Wayland pkg-config on Android |
| WOS-SDK-04 | Patch 0003: `NativeWindow::kAndroid`, `Surface` Android type, `vkCreateAndroidSurfaceKHR` presenter case, SDL3 driver Android window property and finger events → `TouchEvent` |
| WOS-SDK-05 | Patch 0004: `rex::ppc::SetUnresolvedFunctionHandler` (indirect calls into unregistered guest code) |
| WOS-SDK-06 | Patch 0005: module `dlopen` by soname fallback for APK-packaged libraries |
| WOS-SDK-07 | Patch 0006: `REXGLUE_HOST_TOOL` for cross builds (codegen runs on the host) |
| WOS-SDK-08 | `scripts/sdk_patches/edit_sdk.py` (anchor-checked source), `regenerate.sh`, `scripts/apply-sdk-patches.sh` (idempotent) |
| WOS-SDK-09 | The series against the whole SDK for arm64: bionic's missing robust mutexes, `renameat2`, `iconv`, the thread-name path upstream never compiled for Android (CI-verified) |
| WOS-SDK-10 | Patch 0007: `getcontext`/`setcontext`/`makecontext`/`swapcontext` for bionic on the kernel `ucontext_t` (`src/base/fiber_ucontext_aarch64.*`), with `tests/fiber_ucontext_test.cpp` (TEST VERIFIED on an arm64 CI runner) |

## Phase 2 — Host port (done; builds verified in CI without the title)

| Task | Output |
|---|---|
| WOS-HOST-01 | Project CMake: `rexglue_project(wos)`, `wos_common` OBJECT library (hooks must be objects), host targets `wos` (WIN32 exe) / `main` (Android SHARED), presets, `WOS_BUILD_TITLE` auto-off without codegen output |
| WOS-HOST-02 | `wos_manifest.toml` (entrypoint `game/default.xex`, output `generated/wos`, `hook_sources`) |
| WOS-HOST-03 | `src/main.cpp`: `REX_TITLE_APP_MAIN` + `SDL_main.h` on Android; `src/wos/port.cpp`: settings defaults (`hid.drivers=touch,sdl3`, `hid.shared_pads=true`, `app.root`, `title.game_root`), module registration, overlay + listener registration, runtime hooks |
| WOS-HOST-04 | Host path plumbing: `--wos-host-root` / `--wos-host-game` actions → title-layer settings (under the player's config) |
| WOS-HOOK-01 | Hash table lookup `sub_82A1ACF0` re-implementation (`src/hooks/hash_table.cpp`) |
| WOS-HOOK-02 | Unresolved indirect call handler (`src/hooks/unresolved.cpp`) + manifest workflow for missed functions |
| WOS-SET-01 | Settings: `touch.*` owner; mapping of upstream cvars to SDK settings documented (ARCHITECTURE.md §6) |

## Phase 3 — Touch controls (done; model tested incl. Kenney sprite look-ups, integration and the sprite overlay CI-compiled)

| Task | Output |
|---|---|
| WOS-TOUCH-01 | Layout model with a default Web of Shadows layout, JSON persistence (`src/touch/layout.*`, `json.*`) |
| WOS-TOUCH-02 | Pointer → pad state machine: multi-touch, sticks with deadzone, trigger buttons, thread safety (`src/touch/state.*`) |
| WOS-TOUCH-03 | HID driver `touch` (`IInputDriver`) served by a code module (`IDriverModule`) so it is selected from `hid.drivers` without a plugin (`src/touch/driver.*`, `module.*`) |
| WOS-TOUCH-04 | UI listener for `TouchEvent`/resize/focus (`src/touch/listener.*`) |
| WOS-TOUCH-05 | Overlay: draws controls, layout editor (drag, size, visibility, reset, save), toolbar handle (`src/touch/overlay.*`) |
| WOS-TOUCH-06 | Tests: `tests/touch_test.cpp` (ctest; CI job "Touch model tests") |
| WOS-TOUCH-07 | Gamepad: SDK `rexhid-sdl3` driver alongside (`hid.drivers=touch,sdl3`), `shared_pads` → user 0 |
| WOS-TOUCH-08 | Kenney "Game Input" sprites (CC0): atlas generator `scripts/touch/make_touch_atlas.py` → `src/touch/kenney_atlas.png` (96 sprites) + `kenney_sprites.cpp` (rects), `sprites.{h,cpp}` shape/knob/highlight/glyph tables, `atlas.{h,cpp}` decode + ImGui texture, `layout`/`state` `sprite`/`floating`/`zone` fields; `tests/touch_test.cpp` checks look-ups |

## Phase 4 — Android packaging (done; CI builds the port code and offers the debug APK, the title link needs the game)

| Task | Output |
|---|---|
| WOS-AND-01 | Gradle project (AGP 8.5.2, NDK 30.0.16248370, CMake 3.31.6, arm64-v8a, minSdk 26, `c++_shared`, legacy packaging for path-based module loading) |
| WOS-AND-02 | Manifest (Vulkan 1.1 feature, landscape, `MANAGE_EXTERNAL_STORAGE`, Bluetooth gamepads), resources, launcher icon |
| WOS-AND-03 | `MainActivity extends SDLActivity`: passes internal storage + game folder as arguments, gates `onResume` on the storage permission |
| WOS-AND-04 | Codegen for Android: host `rexglue` built on Linux (clang-20) in CI, `REXGLUE_HOST_TOOL` |
| WOS-AND-05 | The APK the CI can offer without the game: the debug shell build, packaged with a README that says what it holds |
| WOS-AND-06 | `LauncherActivity`: the player's ISO through Android's file picker, extracted into private storage, then Play (`--wos-host-game` is that folder) |
| WOS-AND-07 | `XboxIsoExtractor` (XDVDFS/GDFX) and its host-JVM test, which builds disc images of its own |
| WOS-AND-08 | The research behind the flow: `references/SKATE3_MOBILE_ISO_FLOW.md` |

## Phase 5 — Windows x64 (done; CI builds the tool, runs codegen and links the EXE)

| Task | Output |
|---|---|
| WOS-WIN-01 | `windows-x64` preset (clang, Ninja), `WIN32` executable named after the game, runtime staging by `rexglue_setup_target` |
| WOS-WIN-02 | Packaging: `bin/` folder → `Spiderman-Web-Of-Shadows-Windows-x64.zip` with README and checksums |

## Phase 6 — CI/CD (done; six jobs green, release waits for a `v*` tag)

| Task | Output |
|---|---|
| WOS-CI-01 | `.github/workflows/build.yml`: tests, Android, Windows, checksums, release on `v*`; push/PR/tag/dispatch triggers; build summary |
| WOS-CI-02 | Optional signing from `ANDROID_KEYSTORE_BASE64` + `KEYSTORE_PASSWORD`/`KEY_ALIAS`/`KEY_PASSWORD` or the `ANDROID_`-prefixed names (falls back to the debug key) — see PORT_PROGRESS.md for the exact wiring |
| WOS-CI-03 | Optional title build from the owner's encrypted game archive (`WOS_GAME_RELEASE`, `WOS_GAME_ASSET`, `WOS_GAME_KEY`) via `scripts/fetch-game.sh` |
| WOS-CI-04 | `scripts/ci/annotate.sh`: a failed step's error lines (and its log's tail) as annotations, the only part of a job this sandbox can read |
| WOS-CI-05 | A job that builds and runs the host `rexglue` tool on every push (`scripts/ci/build-host-tool.sh`), so codegen's toolchain is verified before a title build needs it |
| WOS-CI-06 | The scripts a title build depends on, tested without the title: `scripts/ci/test-fetch-game.sh` (the archive decrypt/extract/flatten paths) and `scripts/ci/test-sha256sums.sh` (both checksum listings) |

## Phase 7 — Verification with the title (codegen and the title-linked builds done; runs need a device and a desktop)

| Task | Output |
|---|---|
| WOS-VER-01 | Run codegen on `default.xex`; fix validation errors through the manifest (`[entrypoint.functions]`, `[[invalid_instructions]]`, `setjmp/longjmp` addresses) |
| WOS-VER-02 | Build the Windows EXE and the Android APK with the title linked; fix link/codegen issues |
| WOS-VER-03 | Run on a Windows PC: boot to gameplay; confirm the hash table hook is still required (A/B); check `unresolved` log |
| WOS-VER-04 | Run on an arm64 Android device with Vulkan: boot to gameplay; touch controls drive the game; gamepad; performance; thermal |
| WOS-VER-05 | Tune defaults (resolution scale, texture cache, `gpu_allow_invalid_fetch_constant` equivalents) and record them as title-layer defaults |

## Order of work and gates

Phase 1–6 are independent of the game files and are complete to the extent CI can verify them.
Phase 7 began when the owner put `default.xex` in the repository (`722efe0`): codegen ran and both
title-linked builds are green (run 46663776776); WOS-VER-03/04/05 need a desktop and a device,
which this environment has neither of. Every "verified" claim in PORT_PROGRESS.md names the level: IMPLEMENTED, BUILD VERIFIED
(CI), or TEST VERIFIED (device/run).
