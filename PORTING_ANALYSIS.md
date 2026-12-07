# Porting analysis: Spider-Man: Web of Shadows (Xbox 360) → Android arm64 and Windows x64

Date: 2026-12-01. Inputs: the upstream Windows recompilation project
([lukerb52/WebOfShadowsRecomp](https://github.com/lukerb52/WebOfShadowsRecomp)), the ReXGlue SDK
v0.12.0 sources, the five reference repositories, and public release metadata. The game's own
executable and data were **not available**; everything below that depends on them is marked.

## 1. The original platform (auto-detected)

| Evidence | Conclusion |
|---|---|
| Upstream loads `default.xex` (Title ID 41560815) through a runtime derived from Xenia; hooks reference `XamInputGetState`, `VdSwap`, `RtlEnterCriticalSection`, guest addresses `0x82xxxxxx`, a 4 GB guest arena at `0xE0000000` | **Xbox 360**: PowerPC Xenon (3 cores, big endian), XEX executable, Xenos GPU (Xenos = R600-class with 10 MiB eDRAM), 512 MiB RAM, xboxkrnl/xam kernel API |
| Upstream renders with D3D12 + ROV through `rexgpu-xenos.dll` | The game's renderer goes through the Xenos GPU emulation; no original rendering source exists |
| Upstream uses `recomp_config.json` for FSR, frame generation, resolution, VRAM profile | The title runs with post-processing layered on the host side; the Android port uses Vulkan (no FSR/frame generation in this port) |

Not an original-Xbox XBE title, not a Windows-native build, no source code available → the only
viable method is static recompilation of the Xbox 360 executable.

## 2. Porting method selection

| Method | Feasibility | Verdict |
|---|---|---|
| **A. Source port** | No source code for the game; the engine (Transformers-era Aspyr/Activision internal engine, "Web of Shadows" engine) is proprietary and unavailable. | Rejected |
| **B. Static recompilation** (PPC → C++ ahead of time, host runtime provides kernel/GPU/audio/input) | Proven by the upstream Windows port with an older SDK; the current SDK (v0.12.0) provides the generator, the runtime, D3D12/Vulkan backends and a module system. Compiles per host: Windows x64 and **arm64 Android** are both reachable targets of the generated C++. | **Selected** |
| **C. Dynamic recompilation / emulation** (Xenia) | Xenia is x86-only (JIT to x86-64, D3D12/Vulkan) and has no Android arm64 target; also not a "port". | Rejected |
| **D. Reusable engine re-implementation** | No open engine re-implementation of this game exists. | Rejected |

The port therefore is: **SDK adaptation + host code**, not translation work. The generated C++ is
produced from the player's `default.xex` by `rexglue codegen` at build time.

## 3. What the upstream project established (requirements carried over)

1. The title runs end to end on Windows x64 through the ReXGlue runtime (upstream ships prebuilt
   `wos_recomp.exe`, `rexruntime.dll`, `rexgpu-xenos.dll`) — this validates the recompilation
   approach for this executable, on the older SDK API.
2. Guest-side fixes the upstream needed:
   - a guarded hash table lookup replacing `sub_82A1ACF0`;
   - a catch for indirect calls to invalid/null guest targets;
   - a fallback for guest code addresses the generator had not registered as functions;
   - `VdSwap` frame counting for telemetry.
3. Settings that mattered: `render_target_path_d3d12=rov`, `gpu_allow_invalid_fetch_constants=true`,
   `async_shader_compilation`, `occlusion_query_enable`, texture-cache limits, keyboard/mouse as a
   pad, XInput + SDL drivers, all pads → user 0.
4. Upstream's generated code: 18,622+ functions compiled with `clang-cl -O3 -march=haswell -mavx2
   -mfma` on Windows — a scale the current SDK's codegen handles with ~1 MiB partitioned sources.

## 4. Gap analysis against the current SDK (v0.12.0)

| Area | Upstream (old API) | SDK v0.12.0 | Work in this port |
|---|---|---|---|
| App entry | `REX_DEFINE_APP`, `ReXApp`, `OnPreSetup/OnPostSetup/OnLoadXexImage` | `rex::app::TitleApp(name, kPPCImageConfig)` + `REX_TITLE_APP` / `REX_TITLE_APP_MAIN` | `src/main.cpp`, `src/wos/port.cpp` |
| Settings | `rex::cvar::SetFlagByName` | Settings registry with layers (`OnConfigure` → title layer), TOML config file | `Port::Configure` |
| GPU module | manual `rexgpu-xenos.dll` load, D3D12 ROV | driver plugins `rexgpu-xenos-d3d12` / `rexgpu-xenos-vulkan`, selected by `gpu.driver` (`any` → D3D12 on Windows, Vulkan elsewhere) | none (defaults) |
| Input | `input->AddDriver(Mnk/Xinput/SDL)` | `hid.drivers` list; drivers are modules or code modules (`IDriverModule`) | **touch driver** as a code module |
| UI / touch | none (Windows) | SDL3 UI driver emits window events, **no touch events** | patch 0003 (`TouchEvent` from `SDL_EVENT_FINGER_*`) + listener + overlay |
| Android platform | n/a | runtime has Android branches; CMake/presenter/driver lack Android | patches 0001–0003, 0005, 0006 |
| Hooks | header hooks + IAT patching + mini interpreter | weak-symbol replacement (`sub_XXXXXXXX`), export replacement, detours; manifest `[entrypoint.functions]` | `src/hooks/*` |
| Cross builds | n/a | codegen tool from the same tree (`$<TARGET_FILE:rex::rexglue>`) | patch 0006 (`REXGLUE_HOST_TOOL`) |

## 5. Platform targets and rendering backend

| Target | OS/arch | Rendering | Why |
|---|---|---|---|
| Android | arm64-v8a, Android 8+ (API 26) | **Vulkan** through `VK_KHR_android_surface` (Xenos GPU emulation on Vulkan) | The SDK's Linux/arm64 CI proves the Vulkan backend on aarch64; D3D12 does not exist on Android. `VK_KHR_android_surface` loader entries were already in the SDK's Vulkan loader. |
| Windows | x64 | D3D12 with ROV (SDK default `gpu.driver=any`) | Same as upstream; the D3D12 backend is the SDK's primary one on Windows and the upstream's validated path. Vulkan is available by setting. |

Min SDK 26: the SDK's `AndroidInitialize` takes an ashmem fast path from API 26 and the Vulkan
loader is guaranteed on API 24+; SDL3 needs 21; Black-Android ships 29 for its own reasons. 26 is
the lowest level at which every SDK path is the "modern" one.

## 6. Risks

| Risk | Impact | Mitigation |
|---|---|---|
| Codegen on this executable has never been run with SDK v0.12.0 (upstream used an older API) | Unresolved functions, wrong function boundaries, crashes | Manifest `[entrypoint.functions]`, the unresolved-call handler's log (patch 0004), and the hash table hook; iterate on a real device (PORT_PROGRESS.md) |
| No executable here → no generated code → no APK/EXE artifact without the player's file | Build verification stops at the SDK + port sources | CI builds the port code without the title and the full app with it (WOS_GAME_* secrets) |
| SDK on Android is untested upstream | Compile/link errors in SDK CMake for the NDK | Six patches; CI is the verification loop (BUILDING.md) |
| Performance: 18k recompiled functions + Xenos GPU emulation on a phone GPU | Low frame rate | `-O2/-O3` generated code (`rexglue_recomp_options`), Vulkan pipeline caches, resolution scale settings; measurable only on device |
| 16 KiB page-size devices (Android 15+) | `dlopen` failure of unaligned `.so` | `-Wl,-z,max-page-size=16384` on every target (patch 0002) |
| Game data size (≈ 7 GB DVD dump) and distribution | None technically; legally the player supplies their own dump | `game/` is git-ignored; CI decrypts an upload the owner makes (BUILDING.md); no DRM circumvention anywhere (the XEX is run as the console would, through the SDK's kernel) |
