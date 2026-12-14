# Mali-G720 Visual Parity & 60+ FPS Performance Audit

**Target Hardware:** Poco X7 Pro (Dimensity 8400 Ultra / Arm Mali-G720 MC7, `2712×1220`)
**Baseline Build:** `72c0ad7` (`LOGS/Spiderman Web Of Shadows_008.log`, `21:28–21:32`)

---

## Part 1: Proven Visual Parity Findings (`[OBSERVED]`)

### 1.1 Ground-Truth Comparison vs. Xbox 360 (`gameplay screenshots/`)
- **Minimap (`image_search_1797264226028.jpg` & `image_search_1797264311444.png`):**
  The circular bottom-left minimap in the real Xbox 360 game **is** a 3D perspective top-down city silhouette render where wide avenues produce grey/black radial building wedges (`media_1797265154818_ccb7a11d.jpg` matches `image_search_1797264226028.jpg` structurally).
- **Symbiotes & Spider-Man's Blue Suit (`media_1797265154818_ccb7a11d.jpg`, `media_1797265155292_224db6ac.jpg` vs. `image_search_1797264226028.jpg`):**
  On Xbox 360 (`image_search_1797264226028.jpg`), Prelude symbiotes are textured pale-grey with dark shading and Spider-Man's blue suit is deep dark metallic blue. On our Mali build, both have blown-out blinding chrome/white specular reflections.

### 1.2 Root Causes Found in `src/gpu/native/eot/`
1. **Scrambled Cubemap Packed Mip Tails (`textures.cpp:1679-1715` + `native_renderer.cpp:372`):**
   - `textures.cpp:1680` (`fix70`) documented that packed mip tails (`levels <= 16` texels, e.g., levels `3..7` of reflection cubemap `bccf000`) upload as scrambled noise (`levels 0-2 right, 3-7 noise; 2D tails are fine`), yet `wos_cube_tail_clamp()` in `native_renderer.cpp:372` returned **`false`**.
   - Enabling `wos_cube_tail_clamp() = true` clamps cubemap samplers to `packed_level - 1`, preventing reflective materials (Spider-Man's blue suit, Symbiotes, metal props) from sampling scrambled mip-tail noise.
2. **Broken City-Reflection Cube (`slot 3`, `draw.cpp:4002-4023`):**
   - `fix74`/`fix75` proved `sc.textureCubeIndices[3]` caused white/speckling reflections on building facades and substituted `sc.textureCubeIndices[0]` (sky-light cube) **only** for 4 hardcoded facade shaders (`0x5acb3796...`, `0x5f18a4e3...`, `0x6075f074...`, `0xc447a666...`), leaving character and prop shaders still sampling `slot 3` when bound.
   - Note: `fix100` (`draw.cpp:750-760`) only zeroes exact `0xBEBEBEBEu` stack fill (`-0.372549f` repeated 4 bytes) and is not zeroing general negative floats.

---

## Part 2: Proven Mali-G720 GPU Bottlenecks (`42.54–43.29 ms` -> `< 15 ms`)

### 2.1 `008.log` Frame Breakdown (`1.25x` / `2000×900`)
- **CPU (`capture 8.22–8.57 ms`, `draw 8.39–8.60 ms`, `winmiss 0`):** Already fast enough for 100+ FPS (`wait 23.69 ms` / `present submit 21.81 ms` is pure GPU fence wait).
- **GPU (`42.54–43.29 ms/frame`):**
  - `full 16f+z@1x`: `22.14–22.47 ms` (`1,848–2,052` draws)
  - `resolve`: `6.72–7.46 ms` (`47` resolves: **`38` copies, `0` handed, `3–5` dead**)
  - `present`: **`5.43–5.75 ms`** in gameplay (`7.09 ms` in Main Menu — tripled from `1.87 ms` in `006.log`!)
  - `full 8@1x`: `1.95–2.07 ms` (`1` draw)
  - `small 16f`: `1.98–2.02 ms` (`36` draws)
  - `resolve-depth`: `1.70–1.95 ms`
  - Post-resume hitch (`21:32:31.486`): `87.24 ms -> 83.39 ms -> 80.50 ms -> 76.02 ms` (Android DVFS ramp + redundant `resize()` after `createSwapChain()` in `device.cpp:1712-1715`).

### 2.2 Exact Root Causes & Fixes
1. **`resolve.cpp:504` & `resolve.cpp:522` Hardcoded `scale == 1.0f`:**
   - Because `008.log` ran at `1.25x` (`900p`), **`scale == 1.0f` rejected EVERY resolve** from both zero-copy `SurfaceTransferToMirror` (`#L517` -> **`0 handed`**!) and `copyTextureRegion` (`#L541`), forcing all 38 color + depth resolves through full-screen **`HelperBlit` (`#L593`)** render passes!
   - **Fix:** Remove `scale == 1.0f` from `#L504` and `#L522` (`at_k && whole_host && covers_image` already guarantees exact host dimension match!).
2. **`present` Tripled to `5.75–7.09 ms` (`blit_ps.hlsl:169-215`):**
   - `7823b0f` enabled FXAA at `2712×1220` (`3.31M` pixels), where `EvalPresentSample` ran `ApplyBlitColorAdjust` (3 LUT texture fetches) **9× per pixel** (`36` texture reads/pixel = `~119M` texture fetches/frame!).
   - **Fix:** Sample raw luma on 4 taps first, early-exit non-edge pixels (`85%+` of screen) before the extra FXAA taps, and run `ApplyBlitColorAdjust` **once** on the final output pixel! Also disable `host_aa` (`"off"`) in `FAST (MOBILE)` preset.
3. **Mali AFBC Status (`plume_vulkan.cpp:1040-1053`):**
   - Verified `RenderTextureFlag::STORAGE` (`VK_IMAGE_USAGE_STORAGE_BIT`) is **not** used anywhere in `src/`, and `VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT` is not set, so Mali AFBC is eligible on all render targets (`RENDER_TARGET` / `DEPTH_TARGET`).
4. **Raw Unoptimized SPIR-V (`assets/shaders/wos_shader_cache.cpp.gz`):**
   - Inspected all `1,161` shaders (`445` VS, `716` PS, `54 MB` decoded SPIR-V, up to `8,323` instructions/shader).
   - Can apply safe `RelaxedPrecision` / `B10G11R11_UFLOAT` fast-HDR (`k_2_10_10_10_FLOAT` / `FAST (MOBILE)`) and `ResumeSurface` swapchain cleanup (`device.cpp:1712-1715`) to eliminate redundant `resize()`.
