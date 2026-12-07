# Architecture

```
┌──────────────────────────── Android APK (arm64-v8a) ───────────────────────────┐
│ LauncherActivity  ── the app's entry: storage access once, your ISO once, Play │
│   • All files access → Internal storage/WOB/{game,game-partial,LOGS}           │
│   • Android's file picker → the disc read in place → extracted into WOB/game   │
│   • the executable checked against the one this build recompiled (SHA-256)     │
│   • writes WOB/LOGS/launcher.log; saves logcat.txt when the game exits         │
│ MainActivity (SDLActivity, process ":game")  ── SDL thread ──▶ libmain.so      │
│   • started by the launcher; passes the WOB folders as arguments               │
│   • loads SDL by its real name (libSDL3rd.so: the SDK's build-type postfix)    │
│   • SDL Java classes from the SDK's SDL3 submodule                             │
└──────────────────────────────────────┬─────────────────────────────────────────┘
                                       │ same code as desktop, different entry macro
┌──────────────────────────── Windows x64 EXE ───────────────────────────────────┐
│ Spiderman-Web-Of-Shadows.exe (wWinMain)   librexbase/ppc/kernel/xam/xbdm.dll…  │
└──────────────────────────────────────┬─────────────────────────────────────────┘
                                       ▼
          src/main.cpp  ──  WoSApp : rex::app::TitleApp(name, kPPCImageConfig)
                 │                 generated/wos  (rexglue codegen, 18k+ functions)
                 ▼
          src/wos/port.cpp  ── settings defaults, module registration, overlays, hooks
                 │
   ┌───────────┴────────────┬──────────────────────┬──────────────────────┐
   ▼                        ▼                      ▼                      ▼
src/hooks             src/touch (code module)   RexApp lifecycle        SDK runtime
 hash_table.cpp        driver  ── "touch"        Init → LaunchTitle     rex::Init loads
 unresolved.cpp        module  ── IDriverModule  → Run → Shutdown       librex*.so modules
                       listener ── TouchEvents                           (filesystem, hid,
                       overlay  ── ImGui draw                                 apu, ui, gpu, xam,
                       state    ── pad state                                   xbdm, kernel) + the
                       layout/json                                           driver plugins
```

## 1. Layers

| Layer | What | Where |
|---|---|---|
| Title | The recompiled Xbox 360 code: `default.xex` → C++ by `rexglue codegen`, compiled into the host. Kernel exports resolve to the SDK's `__imp__*` wrappers. | `generated/wos/` (not in git), `wos_manifest.toml` |
| Runtime | The SDK: guest memory and threads, xboxkrnl/xam/xbdm, Xenos GPU emulation (D3D12 ROV or Vulkan), audio (XMA via FFmpeg), filesystem, settings registry, ImGui overlays. Shared modules loaded with `dlopen` next to the host. | `third_party/rexglue-sdk` + `patches/rexglue-sdk/` |
| Host port | The app (`TitleApp` subclass), settings defaults, the touch pad as a code module, the overlay, guest hooks. | `src/`, this repository |
| Platform host | Windows: `wWinMain`, D3D12, XInput/SDL pads, MNK. Android: SDL3 activity, `ANativeWindow` → `VK_KHR_android_surface`, touch → virtual pad, SDL pads over Bluetooth/USB. | `src/main.cpp`, `android/` |

## 2. Why these shapes

- **`TitleApp` with `REX_TITLE_APP_MAIN`**: the SDK's documented app type for a recompiled title.
  `REX_TITLE_APP` defines `main`/`wWinMain` itself; the `_MAIN` variant lets the program call the
  steps, which is what lets the same source serve Android, where `SDL3/SDL_main.h` renames `main`
  to `SDL_main` for `SDLActivity.nativeRunMain`.
- **`wos_common` is an OBJECT library**: the SDK's hook mechanism is a strong symbol replacing the
  weak one codegen emits; an archive member is only pulled in for an undefined symbol, and the
  weak symbol already satisfies the linker, so a hook in a static library would never take effect.
- **The touch pad is a code module, not a plugin**: `IDriverModule::GetDrivers()` serves a
  `DriverRegistration` for `hid.drivers` name `touch`. The input system asks connected code modules
  first and skips the plugin lookup for a name one of them registers. Nothing to `dlopen`, no
  ABI-matched `.so` to ship for it.
- **Touch state is separate from the overlay**: the SDK's UI driver (after patch 0003) emits
  `TouchEvent`s to every `IUIEventListener`. `TouchListener` turns them into pad state in
  `ControlState`; the `touch` driver reads that state from the title's thread under a mutex. The
  overlay only draws and edits. Hiding the overlay therefore does not disable the controls, and
  `WantsExclusiveInput()=false` keeps the title's pad flowing while the overlay is visible.
- **Settings defaults at the title layer**: `OnConfigure` and the `--wos-host-*` actions write
  `app.root`, `title.game_root`, `hid.drivers`, `hid.shared_pads` at `kTitle`, below the config
  file, the environment and the command line, so a player's `wos.toml` always wins.
- **Module loading from an APK**: the SDK opens `librex*.so` by path (`/proc/self/exe`'s folder).
  The APK is built with `extractNativeLibs=true` so that folder exists on disk, and patch 0005 adds
  a bare-soname `dlopen` fallback for the compressed case.
- **Cross builds**: `rexglue codegen` is a host tool; the NDK cannot run the one it builds. Patch
  0006 takes `REXGLUE_HOST_TOOL` and keeps the target-built tool out of a cross build's default
  target; the Android CI builds the Linux tool with clang-20 first.
- **Fibers on Android**: the SDK runs guest Xbox 360 fibers (`XCreateFiber`/`SwitchToFiber`
  shims) on host fibers, which on Linux are `ucontext_t` switches. bionic has no
  `getcontext`/`setcontext`/`makecontext`/`swapcontext`, so patch 0007 adds them for arm64 on the
  same kernel `ucontext_t` (`src/base/fiber_ucontext_aarch64.*`): the switch in assembly saves and
  resumes the callee-saved state in `uc_mcontext` (a `struct sigcontext`), with the FP/SIMD state
  as the `fpsimd_context` record a signal frame carries. As in glibc's `getcontext`/`swapcontext`,
  the saved `x0` is written as 0 — the value a resumed context returns — and `x0..x7` of the
  context entered are restored, which is how a made context receives its arguments (the arm64 CI
  run caught exactly that: ten arguments, eight of them lost). `MakeContext` follows glibc's (x19 =
  `uc_link`, x20 = the function, eight arguments in x0..x7, the rest on a 16 byte aligned stack,
  the entry stub continuing in `uc_link` or exiting). `fiber_posix.cpp` maps the POSIX names onto
  them for Android only, so the Linux build is untouched. `tests/fiber_ucontext_test.cpp` runs the
  same switch on a Linux arm64 CI runner. Not covered: Guarded Control Stack — if a future
  targetSdk turns GCS on for the app, the switch must also save and restore `GCSPR` (as glibc's
  recent `makecontext` does), which no Android release enables for third-party apps at present.

### First run: the player's ISO

The game's code is compiled into the APK at build time (`rexglue codegen` on the host), so the disc
a player owns supplies its **data**. Everything the app makes lives in one folder of shared
storage the player can open with a file manager, `Internal storage/WOB/` (`game/`, `game-partial/`,
`LOGS/`, `wos.toml`), because on Android 11+ an app's private folder is unreachable without a PC
and the player has to be able to send the logs. `LauncherActivity` is what the app opens on:

1. **Storage access.** Android 11+ need "All files access" for an app to use paths in shared
   storage; the first screen explains that and opens the settings page for it (Android 8-10 ask for
   the storage permissions instead). Once granted, `WOB/` and `WOB/LOGS/` are created and
   `launcher.log` starts.
2. **Choose the ISO** opens Android's file picker (`ACTION_OPEN_DOCUMENT`, any type, readable). The
   disc is read where it lies - Downloads, an SD card, a USB drive - through a `FileChannel` on the
   picker's file descriptor: nothing is copied first, modified, or uploaded.
3. `XboxIsoExtractor` reads the image (XDVDFS/GDFX: 2048 byte sectors, the volume descriptor 32
   sectors into the game partition behind the video partition, directory entries with left and right
   siblings in units of 4 bytes). The partition is found at the offsets the known layouts use, or by
   scanning for the descriptor; a file with no descriptor, an image with no `default.xex`, and names
   or paths that could climb out of the game folder are refused.
4. The files are extracted into `WOB/game-partial`, with the free space checked against the image's
   total first, then the folder is renamed to `WOB/game`: an interrupted extraction never looks like
   an installed game. The player can delete the ISO afterwards.
5. The CI writes the SHA-256 of the `default.xex` it recompiled into an APK asset
   (`wos-expected-xex.sha256`, git-ignored) whenever it builds with the game; the launcher compares
   the extracted executable with it and refuses another version of the game rather than running it
   against code compiled from a different one. A build made without the game has no such asset and
   no `libmain.so`: its launcher says both, extraction still works, and Play stays disabled.
6. **Play** starts `MainActivity` in its own process (`android:process=":game"`), which passes the
   WOB folders to the native side; every later launch goes straight there. The game keeps its log in
   `WOB/LOGS/` (`app.log_root`). When the game exits - closes, crashes, is killed - the launcher,
   still alive behind it, copies the device's log for the app into `WOB/LOGS/logcat.txt`, which
   holds a native crash's signal and backtrace, and says so.

The SDK's build names every library with its build type's postfix (`libSDL3rd.so`,
`librexgpu-xenos-vulkanrd.so`: `rd` for RelWithDebInfo), and its module loader composes the same
names (`ModuleFileName`). SDL's Java side, however, loads `libSDL3.so` by name; `MainActivity`
overrides `getLibraries()` with the name Android extracted SDL as, read from `nativeLibraryDir`.
The design of the ISO flow follows the one port of this kind that already ships
(`references/SKATE3_MOBILE_ISO_FLOW.md`); the shared-storage folder and its logs differ from it,
which keeps the game in app-private storage.

## 3. SDK API the host depends on (v0.12.0)

| Need | API |
|---|---|
| App lifecycle | `rex::app::TitleApp`, `Init/Run/Shutdown`, `LaunchTitle`, `OnConfigure(SettingsRegistry&)`, `GetActions/OnAction`, `OnRegisterModules(std::vector<IModule*>&)`, `OnInit`, `OnTitleLaunch(TitleRuntime&)`, `OnShutdown`, `FindUI()` |
| Settings | `SettingOwner("scope")`, `REX_SETTING(type, name, default, help[, Range][, kNoSave/kInitOnly/…])`, `SettingsRegistry::Register/SetText(layer, name, text)/Save(file)`, `REX_SETTINGS()`, `REX_PATHS()` |
| Code module | `IModule` (`GetName/Connect/Disconnect/Init/Shutdown/QueryInterface`), `IDriverModule::GetDrivers()`, `DriverRegistration{type, name, family, create}`, `FindModuleInterface<T>` |
| Input driver | `hid::IInputDriver` (`GetDeviceRevision/EnumerateDevices/GetDeviceState/GetDeviceCapabilities/SetDeviceVibration`), `hid::PadState/PadDevice/PadCapabilities`, `PadButton` bits |
| UI | `IUISystem::AddOverlays(span<OverlayConfig>)`, `ShowOverlay`, `AddEventListener`, `GetVideoMode`; `OverlayConfig{name, default_key, create(IUISystem&)}`; `DialogBase` (`Draw(ImGuiIO&)`, `WantsExclusiveInput`); `TouchEvent::kDown/kUp/kCancel/kMove`, `GetPointerID/GetX/GetY`; `InputEvent::kResize` with `window_width/height` in physical pixels |
| Hooks | weak `sub_XXXXXXXX` replacement; `__imp__<Export>` call-through; `rex::ppc::SetUnresolvedFunctionHandler` (patch 0004); `ThreadState::Get()->GetAddressSpace()` + `MemoryView::TryLoad/TryStore` |
| Kernel exports used by the hook | `__imp__RtlEnterCriticalSection`, `__imp__RtlLeaveCriticalSection` |

## 4. Touch control pipeline

```
SDL_EVENT_FINGER_*  ──(patch 0003)──▶  rex::ui::TouchEvent(pointer id, action, px, py)
        │                                        │ UI thread
        │                                        ▼
        │                      TouchListener::OnUIEvent ──▶ ControlState::PointerDown/Move/Up
        │                      InputEvent::kResize ─────────▶ ControlState::SetWindowSize
        │                                                                 │ mutex
        │   title thread                                                  ▼
        └──────────────────────────▶ hid::InputSystem ──▶ TouchInputDriver::GetDeviceState ──▶ PadState
                                                                 (XamInputGetState → the game)
overlay (UI thread): ControlState::Snapshot() ──▶ Atlas::Ensure() (stb_image decodes the embedded Kenney atlas PNG → ImTextureData → ImGui::RegisterUserTexture) ──▶ ImDrawList::AddImage(sprite, uv from kenney_sprites.cpp) with the pressed control's `_highlight` twin and the label's glyph on top; plain circles only when the atlas fails to decode (logged once); editor writes MoveControl/ScaleControl
layout persistence: touch.layout (JSON string setting) ◀── LayoutToJson / LayoutFromJson ──▶ ControlState::SetLayout
```

Coordinates: touch events arrive in physical pixels (window size × pixel density, as patch 0003
computes them), hit testing happens in pixels, and the overlay scales the snapshot to ImGui's
logical `DisplaySize`. The window size itself comes from `IUISystem::GetWindowSize()` (patch 0010),
which the overlay reads on every frame and pushes into the control state: the SDK's resize
`InputEvent` goes to the input system alone and never reaches a UI listener, and a resize
`UIEvent` carries no size, so a listener cannot learn it (the fifth device run drew nothing and
dropped every touch for exactly that reason).

## 5. SDK patch series (`patches/rexglue-sdk/`, applied by `scripts/apply-sdk-patches.sh`)

| # | Patch | Purpose |
|---|---|---|
| 0001 | base Android shims | `include/rex/main_android.h` (`rex::GetAndroidAPILevel`), definition through `android_get_device_api_level`, inline ashmem constants (no `<linux/ashmem.h>` dependency), `_Unwind_Backtrace` backtrace (no `execinfo.h` before API 33), iconv-less UTF-8 conversion path, `rexbase` links `log` and skips Iconv |
| 0002 | CMake Android platform | `REX_PLATFORM=android-arm64` for aarch64 (else fatal), `-Wl,-z,max-page-size=16384 -Wl,--build-id=sha1` for every target, physical-offset default OFF, GPU CMake does not require X11/Wayland pkg-config on Android |
| 0003 | Android surface + SDL3 touch | `NativeWindow::kAndroid`, `Surface` Android type/flag/`GetAndroidWindow()`, presenter `vkCreateAndroidSurfaceKHR` case and extension flag, SDL3 driver reads `SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER` and emits `TouchEvent`s from finger events |
| 0004 | unresolved function handler | `rex::ppc::SetUnresolvedFunctionHandler`: asked after the kernel hooks and before the trap function |
| 0005 | Android module dlopen | `DynamicLibrary::LoadNamed` falls back to the bare soname when no file is found next to the executable |
| 0006 | cross-compile host tool | `rexglue_project` uses `REXGLUE_HOST_TOOL` when `CMAKE_CROSSCOMPILING` (a warning, not an error, when unset: a project without codegen output never runs it); `src/rexglue` (the tool) is `EXCLUDE_FROM_ALL` in a cross build |
| 0007 | arm64 fibers | `src/base/fiber_ucontext_aarch64.{h,cpp,S}`: `GetContext`/`SetContext`/`SwapContext`/`MakeContext` on the kernel `ucontext_t` for bionic, `enable_language(ASM)` on Android, `rexbase` builds them, `fiber_posix.cpp` maps the POSIX names onto them under `REX_PLATFORM_ANDROID` |
| 0008 | Android plain blocks | `rex::memory::AllocBlock` → `BackendAlloc` + block counter, `DeleteBlock` → counter + `free(ptr)` (no header in front of the user block, so the recompiled code and the host cannot disagree about a block's origin), `HostSize` → `malloc_usable_size`; see B-05 |
| 0009 | Android device requirements: the three Vulkan features Mali lacks | The owner's Poco X7 Pro (Mali-G720 MC7) was refused three ways, one per run: `vertexPipelineStoresAndAtomics` (vertex shaders writing storage buffers — memory export), `fillModeNonSolid` (line/point polygon modes), and on older Mali `geometryShader` (the G720 reports it). New setting `gpu.vulkan.require_vertex_pipeline_stores_and_atomics` (`true`, **`false` on Android**); `require_fill_mode_non_solid` and `require_geometry_shader` keep `false` on macOS and now also on Android. With them off the device is accepted: memory-export writes of a vertex shader are dropped (the translator already emits none, and Xenia skips the ranges the same way — its compute-shader conversion is a TODO there), line/point modes fall back to solid fill and primitives to the conversion/expansion paths, each with a warning (the draw-time one logged once). The provider also logs the chosen device's features and limits. See B-07 |
| 0010 | UI window size query | `IUISystem::GetWindowSize()`: the window's client area in pixels, from the state the UI system already keeps on every resize. The host's touch controls are laid out and hit-tested in that space (the SDL driver delivers touch events in pixels); the only other size the UI system exposes, `GetVideoMode()`, is the title's 1280x720, and no event that reaches a `IUIEventListener` carries the pixel size (the resize `InputEvent` is sent to the input system alone). Device run five showed the controls need it from the first frame on: `TouchOverlay::Draw` reads it every frame and keeps the control state in step |

Each patch is generated from `scripts/sdk_patches/edit_sdk.py` (anchor-checked edits) by
`scripts/sdk_patches/regenerate.sh` against the pinned commit in
`patches/rexglue-sdk/PINNED_COMMIT`. To move to a newer SDK: bump the submodule, edit the
functions' anchors, regenerate, and re-read the upstream changelog for anything the patches touch.

## 6. Settings of interest

| Setting | Default here | Why |
|---|---|---|
| `hid.drivers` | `touch,sdl3` | the virtual pad and SDL pads; a connected code module serves `touch` |
| `hid.shared_pads` | `true` | every pad feeds user 0 (the upstream's SharedAssignment) |
| `touch.enabled` | `true` on Android, `false` on desktop | touch controls are drawn and the driver enumerates a pad |
| `touch.opacity`, `touch.scale`, `touch.labels`, `touch.layout`, `touch.edit_mode` | `0.55`, `1.0`, `true`, `""`, `false` | overlay appearance and the saved layout |
| `app.root` | Android: `Internal storage/WOB` from `MainActivity`; desktop: SDK default | config (`wos.toml`), saves; logs in `LOGS/` (`app.log_root`) |
| `title.game_root` | Android: `Internal storage/WOB/game`, where the launcher extracted the ISO; desktop: `game/` next to the EXE when present | the Xbox 360 dump with `default.xex` at its top level |
| `gpu.driver` | `any` (D3D12 on Windows, Vulkan elsewhere) | the SDK's per-platform default |
| Upstream cvars (`render_target_path_d3d12=rov`, `gpu_allow_invalid_fetch_constants`, `occlusion_query_enable`, texture cache, `async_shader_compilation`) | SDK equivalents under `gpu.*`/`gpu.xenos.*`, left at SDK defaults | to be re-evaluated on the first title run (WOS-VER-05) |

## 7. Security and legal boundaries

- No DRM circumvention: the XEX is loaded as the SDK's kernel loads any title; nothing here
  touches signature checks, media flags or keys.
- The game's executable and data never enter this repository or its artifacts (`.gitignore`,
  `game/README.md`); CI only decrypts an archive the repository owner uploads themselves.
- The upstream project has no license, so none of its code is copied; its behavior is
  re-implemented and cited (`src/hooks/hash_table.cpp`).
