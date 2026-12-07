# Spider-Man: Web of Shadows — Android Port (`Web-Of-Shadows-Droid`)

Native recompilation port of **Spider-Man: Web of Shadows** (`Title ID: 41560815`, PowerPC Xbox 360) focused exclusively on **Android ARM64** using **ReXGlue** (`Vulkan` / `Xenos` GPU, `SDL3`, and native `XAM` runtime).

---

## Current Progress

- **Executable Recompilation & Runtime**: Title code statically recompiled from user-supplied `game/default.xex` (`14.5 MB`, image base `0x82000000`) with a runtime scalar PowerPC fallback interpreter (`src/hooks/ppc_interpreter.cpp`) for unindexed indirect calls and zero-pointer trap protection.
- **Arm Mali & Android Bring-Up**: Boots Bink FMV cutscenes, Title Screen (`PRESS START`), Main Menu, save/load flows, and **Prelude 3D gameplay** on Android ARM64 (`Mali-G720 MC7`, verified on Poco X7 Pro). Preserves `clear_memory_page_state`, CPU unclipped vertex draws, and `async_skip_incomplete_frames=false` for Bink/2D UI buffers.
- **Performance Optimizations (Android)**:
  - **Persistent Shader Cache & Non-Blocking Vulkan Async Pipelines (`patches/rexglue-sdk/0016-vulkan-async-pipeline-no-stall.patch`)**: Configures `app.cache_root` (`WOB/cache`) and fixes `VulkanCommandProcessor::CanEndSubmissionImmediately()` / `VulkanPipelineCache::EndSubmission()` to honor `gpu.xenos.async_shader_compilation` so Mali SPIR-V pipeline creation no longer stalls the GPU command thread mid-frame.
  - **Idle CPU, Event Loop & VBlank Pacing Fixes (`0x82962F78`/`0x82962F7C`/`0x82962FCC`, `0015`, `0017`, `TouchOverlay::NeedsContinuousPaint()`)**: Eliminates `SDLThread` JNI polling (`Pump()` on Android) so `SDLThread` sleeps cleanly in `SDL_WaitEventTimeout`; fixes the `JQ worker` `WaitForSingleObject(..., 1)` + manual-reset event spin (`0x82962F78`/`0x82962F7C`); and keeps Android `GPU VSync` at 60 Hz (`0017`) instead of flooding guest DPCs at 1,000 Hz when `gpu.vsync=false`.
  - **Mali-Friendly Defaults (`src/wos/port.cpp`)**: Defaults to `Performance` preset on Android (`gpu.vsync=false`, `gpu.xenos.vblank_rate=60.0`, `gpu.vulkan.allow_present_mode_mailbox=true`, `gpu.frame_limit=60`, `gpu.vulkan.pipeline_creation_threads=2`, `gpu.xenos.occlusion_query_enable=false`, `native_2x_msaa=false`, `readback_memexport=false`, `gamma_render_target_as_unorm16=false`, `anisotropic_override=0`).
- **Native-Styled `OPTIONS` Hub (`VIDEO & GRAPHICS`, `CONTROLS`, `GAME`) & Live FPS Counter (`src/hooks/menu_options_hooks.cpp`, `src/touch/overlay.cpp`)**:
  - Hooks `UIMainMenu` (`0x82637DC0`, `0x8263C40C`, `0x8263C600`, `0x8263C1D8`) and raises the `UIMainMenu::MoveDown` clamp at `0x825E4B0C` (`WoSMainMenuMoveDownClamp`) from index `4` to `5` so both D-Pad Down from `CREDITS` and direct finger taps on **`OPTIONS`** highlight and open the built-in Options Hub, matching the Pause Menu `OPTIONS` tab and a top-bar gameplay Quick-Options button.
  - Styled to match Spider-Man: Web of Shadows' smoked-obsidian Xbox 360 HUD (`0 px` chamfered frames, white/crimson active highlights, clear top-center FPS/frame-time badge) and separated cleanly into **VIDEO & GRAPHICS**, **CONTROLS**, and **GAME** (direct guest memory toggles for Vibration `0x82F51388+0x7FE`, Easy Web Swinging `Options+0x6B`, and Gamma `Options+0x6C`).
- **Spider-Man Context-Aware Hybrid Touch HUD (`src/touch/`)**:
  - Versioned `Layout` (`v2`) auto-migrating legacy colliding D-pad presets clear of the bottom-left Minimap and bottom-right Suit/Health HUD, floating dynamic left movement stick (`0.0..0.38`, `0.34..0.88`) with outer-rim auto-sprint (`LB`), right-half (`0.48..1.0`, `0.14..1.0`) direct swipe-to-orbit follow-cam, vector directional Ally D-pad chevrons (`0.055..0.135`), smoked-glass Spider-Man action buttons (`SWING`, `JUMP`, `ATTACK`, `STRIKE`, `WEB`, `SENSE`, `DODGE`, `SUIT`, `CAM`, `MAP`, `PAUSE`), interactive layout editor, and read-counted Start/Menu tap pulses.

---

## Controls & Modes

The touch overlay adapts automatically using verified guest-memory state (`src/hooks/game_state.cpp` & `src/hooks/game_state_model.cpp`):

| Mode | Behaviour |
| --- | --- |
| **Title / Start Screen** | Tap anywhere on screen to send a read-counted `Start` pulse. |
| **Main Menu & Pause** | Tap any row directly (`NEW GAME` through `OPTIONS`), swipe up/down, or use D-Pad / `Select` / `Back` / `Storage` pills. |
| **Cutscenes & FMVs** | HUD stays unobtrusive; quick corner `Skip` and `Pause` targets always respond on first tap. |
| **3D Gameplay** | Left thumb floats anywhere on the left zone (`0.0..0.38`, `0.34..0.88`, clear of the Minimap and upper D-pad) with outer-rim auto-sprint; right half (`0.48..1.0`, `0.14..1.0`) orbits camera anywhere outside the Spider-Man action buttons. |

Physical Bluetooth/USB controllers (`sdl3` driver alongside virtual `touch` driver) automatically switch prompt glyphs between touch and controller icons when used.

---

## Repository Layout

- `src/wos/` — Application host, Android performance defaults (`port.cpp`), `VideoSettings` (`video_settings.h`), loose-gamepad bridge.
- `src/hooks/` — Guest state classifier (`game_state_model.cpp`), guest memory sampler (`game_state.cpp`), built-in `OPTIONS` injection hooks (`menu_options_hooks.cpp`), scalar PPC fallback interpreter (`ppc_interpreter.cpp`).
- `src/touch/` — Context-aware hybrid touch pad state (`state.cpp`), layout JSON persistence (`layout.cpp`, `json.cpp`), atlas/icon mapping (`sprites.cpp`), ImGui Options Hub, FPS HUD, & layout editor (`overlay.cpp`).
- `patches/rexglue-sdk/` — Reproducible Android NDK, Mali Vulkan, SDL3 lifecycle, and performance SDK patches (`0001`–`0017`).
- `tests/` — Host unit test suites (`touch_test.cpp`, `unresolved_hook_test.cpp`, `fiber_ucontext_test.cpp`).
- `docs/RE_CONTROLS.md` & `PORT_PROGRESS.md` — Guest reverse-engineering notes and chronological bring-up log.

---

## Building & Testing

This repository does not ship copyrighted game assets. Place `default.xex` and the game's data folders under `game/` (or `Internal storage/WOB/` on Android).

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

See [BUILDING.md](file:///storage/emulated/0/WOB/BUILDING.md) and [PORT_PROGRESS.md](file:///storage/emulated/0/WOB/PORT_PROGRESS.md) for full cross-compile and Android APK instructions.
