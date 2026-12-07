# Tools and dependencies

Versions are what the CI pins (`.github/workflows/build.yml`) and what the local build expects.
"Verified" marks a fact read from the project's own files or release metadata at analysis time
(2026-12-01); everything else is the documented requirement of the component.

## The executable and the toolchain

| Item | Value | Source |
|---|---|---|
| Target title | Spider-Man: Web of Shadows, Xbox 360, Title ID 41560815, `default.xex` (PowerPC Xenon, XEX format) | Upstream project README; the executable itself is **not** available here |
| Recompilation toolchain | ReXGlue SDK **v0.12.0** (`80d48f47`), `rexglue codegen` → C++23, compiled by Clang | `third_party/rexglue-sdk` |
| Compiler requirement | Clang ≥ 20 on Linux/Windows (enforced by the SDK's CMake), AppleClang ≥ 17 on macOS; GCC is rejected | `third_party/rexglue-sdk/CMakeLists.txt` |
| Windows | LLVM installer 22.1.8 (clang, MSVC ABI), Ninja, VS 2022 headers from the runner image | SDK's own CI (`_build-platform.yaml`, `setup-toolchain`) |
| Linux x64 host | clang-20, lld-20 (large code model needs `ld.lld`), g++-13 + libstdc++-13-dev (`REXGLUE_GCC_INSTALL_DIR`), gtk3, x11, xss, wayland, xkbcommon, libdecor, asound/pulse/pipewire dev packages | SDK CI + `BUILDING.md` of the SDK |
| Android | NDK **r30 = 30.0.16248370** (Clang 21.0.0, `clang-r574158c`), CMake 3.31.6 (sdkmanager), `arm64-v8a`, `ANDROID_PLATFORM=android-26`, `ANDROID_STL=c++_shared` | NDK release notes (r30 → clang-r574158c, Clang 21); Gradle `ndkVersion` |
| Android SDK | build-tools 34.0.0, platforms;android-34, compileSdk 34, AGP 8.5.2, Gradle 8.14.3, Java 17 | `android/app/build.gradle`, workflow |

## SDK third-party submodules (fetched with `--recursive`)

SDL3 (release-3.4.x), Dear ImGui, glslang, FFmpeg (`xenia-ffmpeg-canary-full`, only libavutil/libavcodec
for WMA Pro), libmspack, tomlplusplus, simde, xxHash, tlsf, catch2 (tests only), CLI11, inja,
Tracy (disabled here), excrypt, spdlog, VulkanMemoryAllocator, Vulkan-Headers. The SDK's CMake
builds each of them in-tree; none is vendored into this repository separately.

## Local development (what this sandbox has and lacks)

Available: git 2.39, gh 2.23 (API), gcc 12.2, python3 3.11, cmake 4.5 + ninja, make, binutils.
Missing (cannot be installed here: downloads from `dl.google.com` and `objects.githubusercontent.com`
are blocked): Clang, JDK, Android SDK/NDK, Gradle, adb. Consequence: the Android and Windows
builds are verified in GitHub Actions only; locally only the standard-C++ touch model compiles
and runs (`cmake -DWOS_TOUCH_TESTS_ONLY=ON`, see `tests/`).

For a local build machine:

- Windows 11 + VS 2022 Build Tools (Desktop C++), LLVM 22 (`winget install LLVM.LLVM`), Ninja, the
  SDK submodules; `cmake --preset windows-x64`.
- Linux: `sudo ./llvm.sh 20 && sudo apt install clang-20 lld-20 g++-13 libstdc++-13-dev ninja-build
  libgtk-3-dev libx11-dev libxcb1-dev libx11-xcb-dev libxss-dev libwayland-dev libxkbcommon-dev
  libdecor-0-dev libasound2-dev libpulse-dev libpipewire-0.3-dev`; `cmake --preset linux-x64`.
- Android: Android Studio (SDK Manager: NDK 30.0.16248370, CMake 3.31.6, platform 34), JDK 17,
  Gradle 8.14; then `gradle :app:assembleRelease` in `android/` with `WOS_HOST_TOOL` set
  (BUILDING.md).

## Runtime requirements (what the produced apps need)

| Target | Requirement |
|---|---|
| Android APK | arm64-v8a device, Android 8.0 (API 26) or newer, Vulkan 1.1 (`VK_KHR_android_surface`, 16 KiB page-size aligned ELF), a touchscreen; Bluetooth/USB gamepad optional; the game files in `/storage/emulated/0/WoS` with the "All files access" permission. |
| Windows EXE | Windows 10/11 x64 with a DirectX 12 driver supporting rasterizer-ordered views (the upstream's ROV path) or the Vulkan path (`gpu.driver=vulkan`); the game files in `game/` next to the EXE. |

## External services

GitHub Actions (the only place the full builds run), GitHub Releases (optionally hosting the
player's encrypted game archive as a release asset; never the generated code or the game files).
