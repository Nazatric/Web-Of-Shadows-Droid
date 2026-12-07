# Reference repositories: what was analyzed and what carried over

Six repositories were studied before choosing the porting method and the host design (the sixth,
Skate3-Mobile, when the ISO flow was added). Each was
cloned read-only; none of their code is copied into this repository unless the license allows it
and the file says so. Licenses were read from each repository's own `LICENSE` file at analysis
time (2026-12-01).

| Repository | License | Role in this port |
|---|---|---|
| [lukerb52/WebOfShadowsRecomp](https://github.com/lukerb52/WebOfShadowsRecomp) | **none** | The Windows x64 recompilation this port targets. Source of requirements (hooks, settings, input layout), not of code. |
| [rexglue/rexglue-sdk](https://github.com/rexglue/rexglue-sdk) | BSD-3-Clause | The recompilation toolchain and runtime. Vendored as a submodule at v0.12.0 with a patch series. |
| Black-Android (reference 1) | MIT | Template for the Android Gradle project, NDK/CMake choices, CI and artifact naming. |
| Psi Touch (reference 2) | none | Design reference for touch control layouts and gamepad mapping. Not copied. |
| AndroidCore_OpenTouch (reference 3) | none | Design reference for the SDLActivity host, scoped storage paths and permissions. Not copied. |
| Yodecomp (reference 4) | CC0 1.0 | SDL3 portable host pattern; confirms SDL_main/Android entry conventions. |
| XboxXBERecomp (reference 5) | MIT | Not applicable: static recompilation for **original Xbox XBE** images, not Xbox 360 XEX. |
| [Buku313/Skate3-Mobile](https://github.com/Buku313/Skate3-Mobile) (reference 6) | **none** | The closest model: an Xbox 360 game as native ARM64 through static recompilation on this same SDK, shipped as one APK that asks the player for their own ISO. Design reference for the launcher, the disc image reading and the executable check. Not copied; see `SKATE3_MOBILE_ISO_FLOW.md`. |

## WebOfShadowsRecomp (the target)

- Unofficial Windows x64 port of the **Xbox 360** build of Spider-Man: Web of Shadows (2008,
  Title ID 41560815), by static recompilation with an older ReXGlue API (`REX_DEFINE_APP`,
  `ReXApp`, `OnPreSetup`, `rex::cvar::*`, a manually loaded `rexgpu-xenos.dll`). The generated C++
  is not in the repository; the player runs the generator on their own `default.xex`.
- Rendering: D3D12 with rasterizer-ordered views (`render_target_path_d3d12=rov`) through
  `rexgpu-xenos.dll`; `rexruntime.dll` provides kernel, audio and input.
- Hooks that matter for a port (all in `src/hooks/` and `src/stubs/` of the upstream):
  1. `hash_table_hooks.h`: replaces `sub_82A1ACF0`, a chained hash table lookup (521 buckets,
     the table header doubling as a `RTL_CRITICAL_SECTION`, nodes with next/refcount/key at
     +8/+4/+12) with a guarded version because the original crashed on dangling nodes. **Ported**
     by re-implementation (`src/hooks/hash_table.cpp`).
  2. `indirect_call_hooks.h`: Win32 IAT patching of the old runtime's `ResolveIndirectFunction`
     and `VdSwap`, to catch null/invalid indirect call targets and count frames. Obsolete with the
     current SDK: codegen resolves indirect calls through its own function table. The invalid
     target diagnostic is **ported** in a different form through SDK patch 0004
     (`src/hooks/unresolved.cpp`); the frame counter is not needed (the SDK has perf counters).
  3. `unregistered_func_handler.h`: a small PowerPC interpreter for guest addresses that the old
     generator did not register as functions. **Not ported**: the current generator discovers
     functions from `.pdata` and lets the manifest declare any it misses
     (`[entrypoint.functions]`). Whether the title still has such addresses is unknown until
     codegen runs (PORT_PROGRESS.md, WOS-HOOK-02).
  4. `frame_generation.h`, `perf_monitor.h`, `diagnostic_sentinel.h`: FSR/frame generation
     configuration for the D3D12 path and Windows-only diagnostics. **Not ported** (D3D12
     features; the Android path is Vulkan).
- Input: keyboard/mouse, XInput and SDL drivers, all mapped to user 0 ("SharedAssignment"), which
  this port reproduces with `hid.shared_pads=true`.
- Cvars to carry over as settings: `gpu_allow_invalid_fetch_constants`, `occlusion_query_enable`,
  texture cache limits, `async_shader_compilation`. They belong to the old runtime; the current
  SDK's settings (`gpu.*`, `gpu.xenos.*`) cover the same needs and the config file maps them
  (PORT_PROGRESS.md, WOS-SET-01).

## ReXGlue SDK v0.12.0 (the toolchain)

- Recompiles PowerPC to C++ ahead of time (derived from Xenia and XenonRecomp), with a kernel
  (xboxkrnl/xam/xbdm), Xenos GPU emulation (D3D12 with ROV, or Vulkan), SDL3 UI, HID and audio
  drivers, ImGui overlays, a settings registry with layered configuration, and a `rexglue` CLI
  (`init`, `codegen`, `vfs`, `achievements`).
- Builds on Windows (clang, MSVC ABI), Linux x64/arm64 (clang 20, GCC 13 libstdc++) and macOS.
  Its runtime has Android branches (`REX_PLATFORM_ANDROID`, ashmem, API-level checks, Vulkan
  `VK_KHR_android_surface` loader entries), but its CMake rejects Android, its presenter has no
  Android surface type and its SDL3 driver has no touch translation: `patches/rexglue-sdk/`.
- Project layout: `<name>_manifest.toml`, `generated/<name>/` from `rexglue codegen`, a
  `TitleApp("name", kPPCImageConfig)` with `REX_TITLE_APP`, hook sources in an OBJECT library.

## Black-Android (reference 1, MIT)

The closest precedent: an Xbox 360 title recompiled with ReXGlue and shipped as an Android APK.
Adopted facts: AGP 8.5.2, Gradle 8.7+, Java 17, `arm64-v8a` only, `compileSdk 34`,
`-DANDROID_STL=c++_shared`, `-Wl,-z,max-page-size=16384`, SDL's Java classes taken from an SDL
checkout into `sourceSets.main.java.srcDirs`, a `sensorLandscape` activity, `MANAGE_EXTERNAL_STORAGE`
with the game under shared storage, Vulkan 1.1 as a required feature, and a CI that builds on
`v*` tags with checksums and `softprops/action-gh-release`. Differences in this port: NDK r30
(Clang 21, which the SDK requires), `extractNativeLibs=true` because the SDK's module loader
opens `librex*.so` by path, and no encrypted-XBE download because the title's executable is
supplied as a user-provided archive (BUILDING.md).

## Psi Touch and AndroidCore_OpenTouch (references 2 and 3, no license)

Read for design only. Taken from them as *requirements*, not code: multi-touch virtual controls
with analog sticks driven by pointer deltas from the touch-down point, customizable positions
and sizes persisted per game, visible feedback for pressed controls, gamepad support alongside
touch, scoped storage for game data, `SDLActivity` as the Java host, minSdk 21. This port keeps
minSdk 26 because the SDK's ashmem path needs API 26 for its `AndroidInitialize` fast path.

## Yodecomp (reference 4, CC0)

Another SDL3-based recompilation host. Confirmed the SDL3 entry conventions used in
`src/main.cpp`: include `SDL3/SDL_main.h` on Android so the application's `main` is renamed to
`SDL_main` and exported for `SDLActivity.nativeRunMain`.

## Skate3-Mobile (reference 6, no license)

The one port of the same kind as this one that already ships: Skate 3 (Xbox 360) as native ARM64
code through `rexglue codegen`, on the ReXGlue SDK, with the upstream project's native Vulkan
renderer and SDL3 on Android. Its launcher is the flow this port now follows - the system file
picker, the disc image read in place and extracted into app storage, the executables checked by
SHA-256, then Play. The whole analysis, with the disc format's layout, is in
`SKATE3_MOBILE_ISO_FLOW.md`.

## XboxXBERecomp (reference 5, MIT)

Not applicable. It recompiles original-Xbox **XBE** executables; Web of Shadows is an Xbox 360
**XEX** title with a different executable format, kernel API and GPU. It was reviewed to rule it
out and to compare its CI/package layout (which matches the artifact naming used here).
