# Milestone 2.3 Blueprint — Native WoS Vulkan Renderer & Hot-Loop Lifting

Status date: 2026-12-13  
Verified against: `game/default.xex` (`41560815`), `LOGS/Spiderman Web Of Shadows_015.log` (Mali-G720 MC7), and `rimidalv333/oberon-webofshadows-native` (`title/wos/eot/`).

---

## 1. Proven Hardware Reality (`LOGS/Spiderman Web Of Shadows_015.log`)

Measured on Dimensity 8400 Ultra / Mali-G720 MC7 (`2712x1220` panel, commit `570b488` before `-O3`/ThinLTO/Mali optimizations):

- **Cold boot to front-end:** `4,266 ms` (`4.27 s`) with `21.8 MB` pipeline cache + `0019` deferred preload.
- **Pause menu:** `17.4 FPS` (`57.53 ms`), `cp_active_ms=57.28 ms`, `966 draws`, `201 passes`, `47 resolves`, `0 readbacks`.
- **City open-world gameplay:** `4.9–7.6 FPS` (`131–205 ms/frame`), `cp_active_ms=131–204 ms` on single Command Processor thread (`t14918`), `4,212–7,647 draws`, `299–445 passes`, `49–51 resolves`, `readbacks=0.0`, `vk_wait_ms` spikes to `56.41 ms`.

**Root architectural bottleneck:** Emulating Xenos PM4 command buffers + EDRAM multi-pass load/store forces 1 thread to translate `~7,500` draws/frame across `409+` `1280x2048` EDRAM passes and `51` EDRAM resolves on a mobile tile GPU.

---

## 2. Verified `default.xex` (`41560815`) D3D Entry Points & Device Offsets

Every entry point and offset below was verified directly in `game/default.xex` (`wos_decoded.img`) and cross-checked with `oberon-webofshadows-native/title/wos/eot/`:

### D3DDevice Struct Offsets
| Field | WoS Byte Offset | Notes |
| --- | --- | --- |
| Pending dirty groups 0..4 | `0x00, 0x08, 0x10, 0x18, 0x20` | Flushed pre-draw by `sub_82ACBAF8` |
| Fetch constants (`32 * 24 B`) | `0x480` (`1152`) | 6 dwords/slot (`SHADER_CONSTANT_FETCH_*`) |
| VS float constants (`256 * 16 B`) | `0x780` (`1920`) | |
| PS float constants (`256 * 16 B`) | `0x1780` (`6016`) | |
| VS/PS bool & loop constants | `0x2780..0x27E0` | |
| `VertexDeclaration` | `0x2E2C` | Verified in `sub_82AB4630` (`stw r4, 0x2E2C(r3)`) |
| `IndexBuffer` | `0x3094` | |
| `RenderTarget[0..3]` | `0x3098 + 4*i` | |
| `DepthStencilSurface` | `0x30A8` | |
| `StreamSource[0..15]` + strides | `0x30AC + 4*i`, `0x30F0 + i` | |
| `TextureObject[0..31]` | `0x3100 + 4*i` | |
| `PixelShader` / `VertexShader` | `0x3194` / `0x3198` | |
| `PresentationInterval` | `0x351C` (`13596`) | Overridden `2 -> 1 / 0x80000000` at `0x82AC4A10` |

### Verified D3D Hook Addresses (`default.xex`)
- `D3DDevice_DrawVertices`: `0x82ABECF0`
- `D3DDevice_DrawIndexedVertices`: `0x82ABF0E0`
- `D3DDevice_BeginVertices`: `0x82ABE800`
- `D3DDevice_ClearF`: `0x82ABE618`
- `D3DDevice_Resolve`: `0x82ABFCB0`
- `D3DDevice_SetViewport`: `0x82AB8B98`
- `D3DDevice_SetGammaRamp` / `SetPWLGamma`: `0x82AB8658` / `0x82AB8720`
- `D3DDevice_Swap` / `SynchronizeToPresentationInterval`: `0x82AC4E48` / `0x82AC4960`
- `D3DDevice_CreatePixelShader` / `CreateVertexShader`: `0x82AB48A8` / `0x82AB49B8`
- `XGRegisterVertexShader` / `D3D_UnlockResource`: `0x82AB4368` / `0x82AB5048`
- `D3DDevice_SetTexture` / `SetPixelShader` / `SetVertexShader`: `0x82ABD328` / `0x82AB41A8` / `0x82AB4460`
- `D3DDevice_SetRenderTarget` / `SetDepthStencilSurface`: `0x82AB8CC8` / `0x82AB9028`
- `D3DDevice_SetIndices` / `SetStreamSource` / `SetVertexDeclaration`: `0x82AB8540` / `0x82AB8420` / `0x82AB4630`

---

## 3. Staged Execution Path

1. **Completed in Xenos Backend (`0021`, `0022`, `wos_manifest.toml`):**
   - `-O3` (`RelWithDebInfo` + `Release`), `-march=armv8.2-a`, `-flto=thin`, `-Wl,-Bsymbolic-functions`.
   - `skip_lr`, `ctr/xer/reserved/cr/non_argument/non_volatile_as_local = true` + 164 verified pointer-to-member call thunks & missing functions in `wos_manifest.toml`.
   - `PosixEvent::Pulse` yield without 10 us sleep; `KernelThread::Delay(0)` real yield for `Main XThread`.
   - Lock-free `SharedMemory::RequestRanges` & `TextureCache::FindOrCreateTexture` scaled-resolve skip.
   - `VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC` for `kDescriptorSetConstants` (replaces ~7,500 per-draw `vkUpdateDescriptorSets` calls with dynamic offsets), texture descriptor cache, sampler parameter hash cache, float-constant coalesced `memcpy`.
   - Mali 16 px tile-aligned `renderArea` tightening per draw pass.
   - `0x82AC4A10` (`WoSUnlockPresentationInterval`) removing hardcoded 30 FPS lock.
2. **Next Milestone — Plume Native WoS Vulkan Renderer (`WOS_NATIVE_RENDERER`):**
   - Vendor MIT/BSD `plume` + adapted `eot/src/gpu` (`d3d.h` WoS offsets + `wos_eot_names.h` hooks) + zstd-compressed `XenosRecomp` SPIR-V shader cache (`ShaderCache`, ~15 MB gzipped C++ / ~10 MB zstd).
   - Route the 20 D3D hooks + `sub_8291F508` window-strip batcher (`0x8291F948`: merges multi-pair city facade strips, cutting city draw count by ~37%) directly to native Vulkan render passes without Xenos PM4/EDRAM emulation.
   - Expose `RENDERER: NATIVE VULKAN` / `XENOS COMPATIBILITY` live/relaunch toggle in `GRAPHICS` once Plume swapchain & Android `AHardwareBuffer`/Surface integration renders full parity frames.
