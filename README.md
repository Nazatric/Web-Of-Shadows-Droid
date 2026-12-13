# Spider-Man: Web of Shadows — Android Port (`Web-Of-Shadows-Droid`)

Native recompilation port of **Spider-Man: Web of Shadows** (`Title ID: 41560815`, PowerPC Xbox 360) focused exclusively on **Android ARM64** using **ReXGlue** (`Vulkan` / `Xenos` GPU, `SDL3`, and native `XAM` runtime).

---

## Current Progress

- **Executable Recompilation & Runtime**: Title code statically recompiled from user-supplied `game/default.xex` (`14.5 MB`, image base `0x82000000`) with a runtime scalar PowerPC fallback interpreter (`src/hooks/ppc_interpreter.cpp`) for unindexed indirect calls and zero-pointer trap protection.
- **Arm Mali & Android Bring-Up**: Boots Bink FMV cutscenes, Title Screen (`PRESS START`), Main Menu, save/load flows, and **Prelude 3D gameplay** on Android ARM64 (`Mali-G720 MC7`, verified on Poco X7 Pro). Preserves `clear_memory_page_state`, CPU unclipped vertex draws, and `async_skip_incomplete_frames=false` for Bink/2D UI buffers.
- **Performance Optimizations (Android)**:
  - **Persistent Shader Cache & Non-Blocking Vulkan Async Pipelines (`patches/rexglue-sdk/0016-vulkan-async-pipeline-no-stall.patch`)**: Configures `app.cache_root` (`WOB/cache`) and fixes `VulkanCommandProcessor::CanEndSubmissionImmediately()` / `VulkanPipelineCache::EndSubmission()` to honor `gpu.xenos.async_shader_compilation` so Mali SPIR-V pipeline creation no longer stalls the GPU command thread mid-frame.
  - **Idle CPU, Event Loop & VBlank Pacing Fixes (`0x82962F78`/`0x82962F7C`/`0x82962FCC`, `0015`, `0017`, `TouchOverlay::NeedsContinuousPaint()`)**: Eliminates `SDLThread` JNI polling (`Pump()` on Android) so `SDLThread` sleeps cleanly in `SDL_WaitEventTimeout`; fixes the `JQ worker` `WaitForSingleObject(..., 1)` + manual-reset event spin (`0x82962F78`/`0x82962F7C`); and keeps Android `GPU VSync` at 60 Hz (`0017`) instead of flooding guest DPCs at 1,000 Hz when `gpu.vsync=false`.
  - **Persistent Vulkan Pipeline Cache (`patches/rexglue-sdk/0018-vulkan-pipeline-cache-persistence.patch`)**: The SDK created every pipeline with `VK_NULL_HANDLE` as its cache, so Mali recompiled all 299 of them on every cold start (29.5 s of black screen). The patch persists the blob under `cache/shaders/shareable/vulkan_pipeline_cache.bin`, discards foreign headers, and saves after the startup burst and at most every 5 s.
  - **Mali-Friendly Defaults (`src/wos/port.cpp`)**: Defaults to `Performance` preset on Android (`gpu.vsync=false`, `gpu.xenos.vblank_rate=60.0`, `gpu.vulkan.allow_present_mode_mailbox=true`, `gpu.frame_limit=60`, `gpu.vulkan.pipeline_creation_threads=2`, `gpu.xenos.occlusion_query_enable=false`, `native_2x_msaa=false`, `readback_memexport=false`, `gamma_render_target_as_unorm16=false`, `anisotropic_override=0`).
- **Native Full-Screen `OPTIONS` Menu (`src/hooks/menu_options_hooks.cpp`, `src/touch/overlay.cpp`)**:
  - Hooks `UIMainMenu` (`0x82637DC0`, `0x8263C40C`, `0x8263C600`, `0x8263C1D8`) and raises the `UIMainMenu::MoveDown` clamp at `0x825E4B0C` (`WoSMainMenuMoveDownClamp`) from index `4` to `5` so both D-Pad Down from `CREDITS` and direct finger taps on **`OPTIONS`** highlight and open the port menu, matching the Pause Menu `OPTIONS` tab and `Y` while paused. Start always stays the game's.
  - Drawn from the game's own extracted textures and `i_positec` bitmap font (`GAME.XEPACK`): banner hive pattern, wordmark, mural, crimson rules, selector boxes and the `ui_buttons_flat_*` face glyphs. Nine sections — `GAME`, `SAVES`, `DISPLAY`, `GRAPHICS`, `AUDIO`, `CONTROLS`, `TWEAKS`, `MODS`, `EXIT` — every row reading real state (settings registry, guest vibration/gamma/easy-swinging bytes), **navigable by controller, D-Pad and touch**, with a tappable bottom-bar `BACK`.
  - Text is rasterised at panel resolution: the atlas is never magnified (`Skin::CrispSize()` caps type at one 42 px em and glyphs snap to whole device pixels), hairlines are measured in device pixels (`MenuPx`), and the scrollbar matches the shipped charcoal/crimson palette. Engineering state lives behind `TWEAKS → DEVELOPER DIAGNOSTICS` (default off); no floating gameplay gear button.
- **Dedicated AAA Mobile Touch Controls (`src/touch/`)**:
  - Versioned `Layout` (`v3`) with **left floating virtual stick ONLY** (`0.0..0.40`, `0.32..0.90`, outer-rim auto-sprint) — **right joystick (`rstick`) completely removed** in favor of direct screen-drag camera look (`0.35..1.0` outside buttons) with instant reversal and zero accidental tap-on-lift.
  - Ergonomic lower-right thumb arc (`JUMP`, `ATTACK`, `WEB`, `STRIKE`, `DODGE`), upper-right traversal & suit cluster (`SWING`, `SPRINT`, `SENSE`, `SUIT`), compact top-left Ally D-pad, slim top utility strip (`CAM`, `MAP`, `PAUSE`), generous touch hit targets (`>= 0.044 * min(w, h)`), **zero circular tap ripple rings**, and `< Tab` / `Tab >` fixed to emit `LT` / `RT` triggers (`255`) so Pause Menu tab switching works reliably.

---

## Controls & Modes

The touch overlay adapts automatically using verified guest-memory state (`src/hooks/game_state.cpp` & `src/hooks/game_state_model.cpp`):

| Mode | Behaviour |
| --- | --- |
| **Title / Start Screen** | Tap anywhere on screen to send a read-counted `Start` pulse. |
| **Main Menu & Pause** | Tap any row directly (`NEW GAME` through `OPTIONS`), swipe up/down, or use D-Pad / `Select` / `Back` / `Storage` pills. |
| **Cutscenes & FMVs** | HUD stays unobtrusive; quick corner `Skip` and `Pause` targets always respond on first tap. |
| **3D Gameplay** | Left thumb floats anywhere on the left zone (`0.0..0.40`, `0.32..0.90`, clear of the upper D-pad) with outer-rim auto-sprint; direct finger drag anywhere outside buttons (`x >= 0.35`) drives camera look with zero virtual right stick. |

Physical Bluetooth/USB controllers (`sdl3` driver alongside virtual `touch` driver) automatically switch prompt glyphs between touch and controller icons when used.

---

## Repository Layout

- `src/wos/` — Application host, Android performance defaults (`port.cpp`), `VideoSettings` (`video_settings.h`), loose-gamepad bridge.
- `src/hooks/` — Guest state classifier (`game_state_model.cpp`), guest memory sampler (`game_state.cpp`), built-in `OPTIONS` injection hooks (`menu_options_hooks.cpp`), scalar PPC fallback interpreter (`ppc_interpreter.cpp`).
- `src/touch/` — Context-aware hybrid touch pad state (`state.cpp`), layout JSON persistence (`layout.cpp`, `json.cpp`), atlas/icon mapping (`sprites.cpp`), ImGui native Options menu, FPS HUD, & layout editor (`overlay.cpp`).
- `patches/rexglue-sdk/` — Reproducible Android NDK, Mali Vulkan, SDL3 lifecycle, and performance SDK patches (`0001`–`0018`).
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
