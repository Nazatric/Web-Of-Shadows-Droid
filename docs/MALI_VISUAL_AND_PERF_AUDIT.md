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
   - `textures.cpp:1680` (`fix70`) documented that packed mip tails (`levels <= 16` texels, e.g., levels `3..7` of reflection cubemap `bccf000`) upload as scrambled noise (`levels 0-2 right, 3-7 noise; 2D tails are fine`); `wos_cube_tail_clamp()` in `native_renderer.cpp:372` now returns **`true`** (the earlier "returned false" note here was stale).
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

---

## Part 3: 2026-12-15 Round — Shader Cache Repack, Resolve Allocation, Copy Telemetry

### 3.1 Shader cache: 191 orphaned modules found and dropped (`[OBSERVED]`)

`assets/shaders/wos_shader_cache.cpp.gz` was unpacked and its 1,161-entry table audited against
the ZSTD blob:

- `67,603,346` bytes decompressed, but only `50,947,973` bytes are pointed at by an entry
  (`spirvOffset/Size`, `full*`, `pos*`, `vel*`).
- The remaining `16,655,373` bytes are `191` complete SMOL-V modules (`0x534D4F4C` magic) that no
  entry references — leftovers of an older pack. They cost 25% of the blob for nothing: ZSTD
  decompression, RAM, APK size.
- Span geometry: 3,202 referenced modules, zero overlaps, every span starts with SMOL magic.

`scripts/shaders/optimize_shader_cache.py` + `tools/smolv_codec.cpp` now do this offline:

1. decode every referenced module with the runtime's own `third_party/smolv/smolv.cpp`;
2. `spirv-opt -O --target-env=vulkan1.1`, then `spirv-val` — a module that fails either step
   keeps its original bytes (338 modules had no size win and were kept verbatim);
3. re-encode to SMOL-V, drop the orphans, repack the blob contiguously, rewrite offsets/sizes and
   the `g_spirvCache*` constants;
4. decode and `spirv-val` the **repacked** blob before writing anything.

Measured on this host (release in `[VERIFIED IN CODE]`, device pending):

| | Before | After | Change |
|---|---:|---:|---:|
| Decompressed blob | 67,603,346 B | 50,658,512 B | **−25.1%** |
| ZSTD blob | 11,737,561 B | 8,390,807 B | **−28.5%** |
| `wos_shader_cache.cpp.gz` | 15,111,229 B | 10,824,992 B | **−28.4%** |
| Modules referenced | 3,202 | 3,202 | 0 |
| `spirv-val` pass | 3,202/3,202 | 3,202/3,202 | 100% |

Of the 25.1% blob reduction, **24.6 points are the orphan drop** and only **0.57 points** are
`spirv-opt -O` (50,947,973 → 50,658,512 bytes). The optimiser is still run and validated, but the
honest claim is the repack; do not attribute FPS to it. What it does buy is ~17 MB less
decompressed cache (`[shaders] cache ready: 1161 shaders, 64 MB decompressed` in
`LOGS/Spiderman Web Of Shadows_010.log`) and less ZSTD work at boot.

The new CI job **Shader cache (SPIR-V validation)** builds the codec and runs
`--verify` on every push, so a bad entry table/offset/module fails CI instead of booting to a
driver error.

`RelaxedPrecision`/FP16 was evaluated and **not** applied: `-O` never introduces FP16, and
`--relax-float-ops` decorates every float (positions, UVs, matrices, depth), which is exactly what
the brief forbids. Selective FP16 needs our own def-use taint pass and a device A/B; neither
exists yet.

### 3.2 Resolve: why a copy instead of a hand-off (`[OBSERVED]` + `[INFERRED]`)

`resolve.cpp:503-510` is the zero-copy `SurfaceTransferToMirror` gate; it requires the mirror and
the source image to have **equal** `desc.flags`, `desc.dimension`, `desc.committed` and
`transientPool`. `resolve.cpp:522-524` is the raw-copy gate that catches everything else.

`EnsureResolveMirror` (`textures.cpp`) allocated every colour mirror over 256 px from
`s.transient_mirror_pool` and set `committed = frame_shape && w*h >= 256²`, while
`CreateSurfaceImage` never uses the pool and sets `committed = w*h >= 256²`. So for any
non-frame-sized colour target (512², 1024×576, …) two of the four comparisons could never match,
and the resolve took the copy path every frame. `[INFERRED]` — the exact split of the 38 copies
was not logged on device.

Changes:
- `textures.cpp` (`fix102`): colour mirrors are allocated exactly like surface images (no
  transient pool, `committed` by pixel count); the pool stays for depth mirrors, which are never
  handed off (`!depth_source`).
- `resolve.cpp`: every raw copy now records why the hand-off gate refused it, and `present.cpp`
  prints it once per `[perf]` line:
  `[copies: depth N partial N mirror N meta N regret N other N]`. The next device log will say
  where the 38 copies actually come from instead of guessing.

### 3.3 B10G11R11 / transient depth (`[NOT APPLIED]`)

`B10G11R11_UFLOAT_PACK32` is not in Plume's `RenderFormat` list, and more importantly every
16f/2-10-10-10-FLOAT render target currently maps to `R16G16B16A16_FLOAT` in
`format.cpp:36`. Switching that on wholesale changes alpha from 4 half floats to none and the
mantissa from 10 bits to 5-6 bits on **every** HDR target (scene, bloom, adaptation). Whether the
game samples those alphas is unproven, and the port cannot verify banding without a device.
Per the project gates this stays out until shader evidence shows an alpha-free target and a
device A/B exists.

The same applies to forcing `VK_ATTACHMENT_STORE_OP_DONT_CARE` on depth: post passes sample the
depth mirror (soft particles/DOF), so a blanket discard would corrupt them. It needs a per-pass
"never sampled" proof first.

### 3.4 What is left for 60 FPS (`[OBSERVED]` in `_010.log`)

`38.62 ms/frame` at 600 frames: `full 16f+z@1x 22.30 ms / 1683 draws`, `resolve 7.00 ms`
(47 resolves: 38 copies, 1 handed, 3 dead), `full 8@1x 2.10 ms / 1 draw`, `small 16f 2.02 ms /
36 draws`, `resolve-depth 1.78 ms`, `present 1.44 ms`. The scene pass and the resolve copies are
the two big levers; this round makes the copies observable and removes the mirror-allocation
mismatch. Cut the 1,683-draw scene pass requires guest-side pass deduplication (RE), not renderer
tuning.

---

## Part 4: 2026-12-16 Round — Mali pool lifetime, committed vertex spans, batched resolves, fp16 fragment ALU

Baseline for this round is `015e5a5`; the device evidence is `LOGS/Spiderman Web Of Shadows_011.log`
and `LOGS/logcat.txt` (the crash run). No device is attached to this workstation, so every item
below is `[VERIFIED IN CODE]` / `[VERIFIED LOCALLY]` and **`[UNVERIFIED ON DEVICE]`** until the next
log is uploaded.

### 4.1 Mali `vkCmdSetViewport` `SIGSEGV` (`0x485e`) — command pool lifetime

`[OBSERVED]` `logcat.txt`: `SIGSEGV (SEGV_ACCERR)` in `libGLES_mali.so` (`pc 0x1c85afc`), thread
`reeot render`, `x2 = 0x485e` (18,526), `x21 = 0x485f`, `x10 - x0 = 0x6c8d0` (= 18,526 × 24 — a
stride-24 driver array indexed past its end). `18,526 ≈ 46.2 × 401`: the counter tracks the whole
session (`vkCmdSetViewport` runs ~46×/frame), so the array is driver state that survives
`vkResetCommandPool` rather than a single-frame overflow.

Changes (`third_party/plume/plume_vulkan.cpp`, `plume_vulkan.h`, `fix112`):
- `VulkanCommandList::createPoolAndBuffer()` factored out of `begin()`.
- On ARM Mali (`vendorID 0x13B5`) `begin()` now destroys and recreates the pool **and** its
  command buffer every 64 resets (`kMaliPoolRecreateEvery`), after the slot fence has been waited
  (`AdvanceAndWaitReused`), and resets with `VK_COMMAND_POOL_RESET_RELEASE_RESOURCES_BIT`.
  One-time stderr log: `[plume] ARM Mali: command pool recreated every 64 resets`.
- `hasCachedViewport`/`hasCachedScissor` are cleared on every reset (they were already), so no
  `vkCmdSetViewport` is skipped across a pool recreation.

The redundant-viewport half of the original plan was already in place (46.2 `vp` calls/frame vs
~1,450 draws), so no call sites were removed.

### 4.2 Dropped draws whose span ran past `D3DVertexBuffer.Size` (`fix113`)

`[OBSERVED]` `_010.log` (cap 40 lines): `stream 0 va 0x7780020 19520 bytes stride 4 obj 0x20f79bc:
vertices 5120..5123 (16 bytes from 20480) vs 4880 | vs a34717da2ac91573` (also
`ba677358934efae7`, `0696834fc6696f33`) — the requested span is 4 vertices past the *declared*
size but still inside mapped guest RAM, so the draw was dropped for a bookkeeping mismatch.

Change (`draw.cpp`, `BuildVertexViews`): when the span exceeds `st_info.sizeBytes` but starts below
`0x20000000`, ends below `0x20000000` and `mem::gpu_readable()` proves the pages exist, the full
span is uploaded and `[vfetch] … committed guest RAM, kept` is logged (first 4). Only genuinely
unreadable spans are clamped/dropped. The other three clamps (`draw.cpp:3343`, `3492`, `4710`) are
probe/verify hashes, not draw paths, and stay clamped.

### 4.3 Character/prop reflections still sampling a broken `Cube slot 3` (`fix114`)

`fix74`/`fix75` substituted the sky-light cube for four facade shader hashes only. Characters and
props still bound their own (scrambled-tail) cube. This round:
- `VideoState::frame_cube0_index/sampler/frame` cache the frame's *valid* `Cube slot 0`;
- `BindTexturesAndSamplers` takes the vertex-shader hash and, for
  `vs c03b94b072238697` / `vs 5fc06db9a2db0d56`, substitutes slot 3 with this frame's slot 0 sky
  cube when slot 0 is unbound and the cached cube is ≤ 2 frames old (24 logged substitutions);
- a one-time `[cube]` log (24 unique `vs/slot/va/size`) prints
  `slot, va, w×h, guest_fmt, host_fmt, mips, resolve_owned, depth, sign_x, sign_w, srgb_view` so the
  next device log identifies the real slot-3 root cause (dynamic vs static archive cube).

### 4.4 Resolve copies: one barrier, N copies (`fix115`)

`[OBSERVED]` `_011.log` (gameplay window): `gpu 36.59 ms/frame: full 16f+z@1x 21.52 (1450 draws)
resolve 6.12 … small 16f 1.98 (36 draws) …`, `barrier 89.3/171.8` calls/resources, and
`[copies: depth 2 partial 36 mirror 0 meta 0 regret 0 other 0]`. The 36 `partial` copies are
resolution-independent (still 36 at `360p`, `gpu 17.71`, and in the Pause Menu, `gpu 14.60`), which
`[INFERRED]` matches 6 faces × 6 mips of one per-frame cube — the frame-1500 dump below settles it.

Before: every raw resolve copy issued its own `vkCmdPipelineBarrier` (ending the active render pass)
and its own `vkCmdCopyImage`, i.e. 36 resolve copies ≈ 36 render-pass breaks and 72 barrier
resources. Now (`resolve.cpp`, `device.h`, `frame_ring.cpp`):
- `QueueResolveCopy` appends `{src, dst, level, x, y, box, identity}` to
  `VideoState::pending_resolve_copies` (96 deep, flushed on a cross-dependency);
- `FlushPendingResolveCopies` emits **one** `vkCmdPipelineBarrier` covering every queued source
  (`COPY_SOURCE`) and destination (`COPY_DEST`), followed by N `vkCmdCopyImage`;
- the queue is flushed before anything can observe a destination: `SubmitOpenListLocked`,
  `BeginCommandList`, `BindImages`, `BindTexturesAndSamplers`, `UploadFromGuest`, `ClearSource`,
  `ClearResolveDestination`, `HelperBlit`, `SurfaceTransferToMirror`, `FlushAliasCopy`, `PresentLocked`
  and the framebuffer/descriptor teardown paths; a flush with no open command list now keeps the
  queue instead of dropping it;
- `TransitionManyLocked` no longer splits at 8 resources per `vkCmdPipelineBarrier` (the last split
  was a silent extra render-pass break every 8 barriers);
- the GPU timing marks stay on the `resolve` category around the flush, so the deferred copies are
  still counted as resolve time and not as whichever draw happened to flush them.

### 4.5 Evidence for the next device run (`--relax-fragment` / B10G11R11)

One-time dumps added at guest frame 1500 (2 frames of logging, cap 96/64 lines):
- `[resdump] t1500 <route> part N src <va> dst <va> src WxH host WxH fmt F guest_cfmt C guest_dfmt D
  dst WxH host WxH mips M arr A fmt F level L rect …,… dstrect …,… flags … alias … depth …
  whole_host … covers … samples …` — every resolve that cannot be handed off;
- `[small16f] t1500 target WxH (guest WxH cfmt C) colour …, depth …, samples …, additive …, vs …,
  ps …, rt0 <va>, prim …` — the 36 small 16f draws, paired with the copies.

`B10G11R11_UFLOAT_PACK32` still stays out: `format.cpp:36` maps `k_2_10_10_10_FLOAT`,
`k_2_10_10_10_FLOAT_AS_16_16_16_16`, `k_16_16_16_16` and `k_16_16_16_16_FLOAT` all to
`R16G16B16A16_FLOAT`, and the guest format of the 16f targets is not in any log yet. The `guest_cfmt`
/`cfmt` fields above are what decides it; only `k_2_10_10_10_FLOAT` is a provable 32-bit,
alpha-light source. A blanket switch would change alpha and mantissa on every HDR target.

### 4.6 Fragment-only `RelaxedPrecision` (`--relax-fragment`)

`spirv-opt` only offers the global `--relax-float-ops` (vertex positions included), so the pass is
implemented in `scripts/shaders/optimize_shader_cache.py` on the disassembly:
- it only runs on modules with `OpEntryPoint Fragment` and only inside that entry function;
- candidates are the ids on the **colour-output chain**: backwards from every `OpStore` to an
  `Output` variable through float arithmetic (`OpFAdd/FSub/FMul/FDiv/FMod/FNegate/OpDot/
  OpVectorTimesScalar/OpSelect/OpPhi/OpComposite*/OpVectorShuffle/OpConvertFToF/OpExtInst`);
- locals are resolved with a real **may-def (reaching definitions) analysis** over the fragment
  block graph rather than a "nearest previous store" guess: the guess is wrong as soon as a value
  is branch- or loop-carried (these shaders accumulate into a local and store it to the output at
  the end), and being wrong inside the taint closure is exactly how a varying would get relaxed.
  Every `OpLoad` is followed to the set of stores whose definition can reach it, in both the
  closure and the colour walk; a variable written through a pointer the analysis cannot follow
  stops the walk instead of being guessed;
- the walk **stops** at `OpLoad` from Input/Uniform/PushConstant (UVs, positions, matrices,
  constants), at image sample/fetch/read/gather results, at matrix results, and at calls/parameters;
- a taint closure excludes anything that feeds an image coordinate/lod, a derivative, an
  `InterpolateAt*`, an F→I conversion, an access-chain index or an atomic, even when it also feeds
  the colour output;
- the relaxed module is reassembled with `spirv-as --target-env=vulkan1.1` and must pass
  `spirv-val`; a module that fails either step keeps its original bytes. Vertex shaders are never
  touched;
- `scripts/shaders/relax_audit.py` re-checks the result with a separate parser and a producer graph
  built from value operands only (result types, sampled images, samplers and access-chain base
  pointers excluded), walked backwards from every sample/fetch/read coordinate, derivative,
  `InterpolateAt*`, pack/unpack, `Normalize`/`Reflect`/`Cross`/matrix helper, F→I conversion,
  access-chain index and atomic operand; it fails if a decorated id is inside that closure or
  outside the fragment entry function. `relax_audit.py <cache.gz>` audits the whole blob through
  the runtime's SMOL-V codec: the shipped cache gives **3,202/3,202 modules audited, 0 problems**;
- the walk also stops at matrix transforms (`OpVectorTimesMatrix`, `OpMatrixTimesVector`,
  `OpMatrixTimesMatrix`, `OpOuterProduct`, `OpTranspose`, `OpDeterminant`, `OpMatrixInverse`) and
  at `Normalize`/`Reflect`/`Refract`/`Cross`/`FaceForward`/`Length`/`Distance`, so a UV or a normal
  that feeds rasterisation maths is never relaxed even when its result eventually reaches colour.

Acceptance rule: a relaxed module is kept even though it is larger - each
`OpDecorate %id RelaxedPrecision` is three SPIR-V words and SMOL-V keeps them - as long as the
growth is `<= max(512, 64 + 24 * decorated_ids)` bytes (twice the measured 13.7 B/id). The allowance is derived from the module's
own decorations, so the pass is not defeated by the "only keep smaller modules" repack rule while a
module that grew for any other reason still has to get smaller. Measured on the samples: raw
`62,504 -> 65,720 B`, SMOL-V `20,176 -> 23,841 B` for 268 relaxed ids (about 13.7 B/id). The next
`--verify` run reports 3,202/3,202 as usual.

Result on the shipped cache: 1,431/3,202 modules relaxed (312,583 decorated ids) and 1,395 modules
repacked; blob `50,658,512 -> 54,677,882 B` (+7.9%), ZSTD `8,390,807 -> 10,984,025 B`, so the cache
is still `-19.1%` in blob and `-6.4%` in ZSTD against the original 67,603,346 / 11,737,561 B - the
decorations are the whole cost, and they are paid once at build time instead of every frame.

## Part 5: 2026-12-16/17 Round — Chrome reflections, restart-pending RENDERER row, zero-copy resolve hand-off, depth strip coalescing

### 5.1 Chrome Spider-Man / symbiotes: the port substituted the sky cube for every slot-3 reflection (`[OBSERVED]` + `[VERIFIED IN CODE]`)

`[OBSERVED]` `_014.log` (native `2712x1220`, `12:51:18`):
- `[cube] vs c03b94b072238697 slot 0 va 0xeb001140 128x128 guest_fmt 20 -> host_fmt 76 ...
  mips 8 resolve_owned false` — the only cube that VS binds is the 128x128 `k_DXT4_5` sky cube at
  slot 0.
- `[cube] vs 18770e8f0f1a01c2: slot 3 bound without slot 0; using this frame's slot-0 sky cube
  descriptor 70 (fix114)` (and `1fc664de2c8d3ee4`, `6ba7fc8e4d4d4edc`) — the character/prop vertex
  shaders bind their reflection cube at slot 3 only.
- `[textures] cube maps with packed mips sampled down to level 2 at most (128x128; fix70)` — every
  cube sample is LOD-clamped to level 2.

`[VERIFIED IN CODE]` `src/gpu/native/native_renderer.cpp:372-373`: `wos_cube_tail_clamp()` returns
`true` and `wos_facade_reflections()` returns `false`. With `reflections == false`,
`draw.cpp` `BindTexturesAndSamplers` replaced `textureCubeIndices[3]` with `textureCubeIndices[0]`
(the sky cube) for **every** draw that bound both, and with the frame's cached slot-0 sky cube for
slot-3-only draws (`fix114`). So characters and props never sampled their own city-reflection
cube: they reflected the sky cube, with the LOD clamp making that reflection sharp — the "chrome"
look. The pairing is confirmed by the PSO records: `cache/pso/*.csv` pairs
`18770e8f0f1a01c2 -> ps 13730b0e497655cd`, `1fc664de2c8d3ee4 -> ps 4c7428a0aa3a335b`,
`6ba7fc8e4d4d4edc -> ps e15df86969cf02b7`; the character VS `c03b94b072238697` pairs with
`ps a30e3d41af5d4cf2` (one Cube image type in its SPIR-V).

Fix in this round (`draw.cpp`):
- the sky-cube substitution now runs **only** when the slot-3 cube cannot be trusted as uploaded
  content: not uploaded, `uploadFailed`, `resolveOwned` (cube faces are not resolved by this port),
  or a single-mip / `< 8x8` dummy. An uploaded archive cube keeps its own descriptor, so the
  guest's reflection cube is sampled as authored;
- the fallback still applies when the cube is unusable, and logs *why* (`resolve-owned cube`,
  `upload failed`, `is not uploaded`, `is a dummy`, `not bound`) with the descriptor it used;
- `[cube]` now dumps every shader that binds a cube (48 unique `vs/slot/va/size`), not just the two
  character hashes, and adds `uploaded` / `upload_failed`, so the next device log proves which cube
  each VS binds and whether the fallback fired.

`[UNVERIFIED ON DEVICE]`: needs a device run to confirm the character reflections are now the city
cube (and not the port's old "broken/white" state that motivated `fix74`).

Still open (`[UNKNOWN]`, no device evidence): the packed-mip tail of cubes (levels 3-7 of a 128x128
cube were dumped as noise when `fix70` was written; the upload path does call
`GetGuestTextureLayout` / `GetPackedMipOffset` with `depth = 1` for cubes, and the SDK computes the
same `z_blocks = 4` for `depth = 1` and `depth = 6`, so the clamp stays until a dump shows the tail
is right) and the missing skyscraper walls (no `[layout]`/`[vfetch]` drop evidence in `_014.log`).

### 5.2 `RENDERER *` row snapped back after a tap (`[VERIFIED IN CODE]`)

`src/wos/video_settings.h:52` declares `renderer` with `rex::kRequiresRestart`. In the pinned SDK
(`rexglue-sdk` `80d48f4`, `include/rex/setting.h`), `Setting<T>::Set()` writes the *staged* value
for a restart-pending setting while `Get()` returns the *active* value; `GetText()` renders the
staged value. `src/touch/overlay.cpp` read `Video().renderer.Get()`, so after tapping `<`/`>`
the row re-rendered with the old active backend until relaunch even though the config had been
written. It now reads `GetText()` and shows `(APPLIES ON RESTART)` while staged differs from the
active backend.

### 5.3 Zero-copy bloom resolves: host targets were padded 80x64 against an exact mirror (`[OBSERVED]` + `[VERIFIED IN CODE]`)

`[OBSERVED]` `_014.log` steady gameplay (`12:52:03`, native `2712x1220`):
- `[perf] ... resolve 0.34 (47; 38 copies, 1 handed, 0 noop, 6 dead, ...) ... gpu 32.48 ms/frame:
  full 16f+z@1x 17.65 (1771 draws) resolve 3.38 other 2.64 small 16f 2.17 (36 draws)
  full 8@1x 1.93 (1 draws) resolve-depth 1.45 ... [copies: depth 2 partial 36 mirror 0
  meta 0 regret 0 other 0]` (`12:52:33`: `resolve 2.56`, `resolve-depth 0.96`, again
  `[copies: ... partial 36]`).
- `[resdump] t1500` (43 lines): 36 `copy` resolves, all `guest_cfmt 7` consonant with the 36
  `[small16f]` draws (`cfmt 7`, sizes `512x256`, `256x128`, `128x64`, `64x32`, `32x16`, `16x8`,
  `8x4`, `4x2`, `2x1`, `1x1`), and for example `src 512x256 host 560x256 ... dst 512x256
  host 512x256 ... whole_host 0 covers 1`; one `blit` for a `1x1` `guest_cfmt 14`; six `blit`
  depth strips (`0,0,1280,256`, `0,256,1280,256`, `0,512,1280,208`, each twice,
  `0x82f70d80 -> 0x82f70d4c`).

`[VERIFIED IN CODE]` root cause: `surfaces.cpp` `HostAllocationSize` (before fix121) padded
**every** non-full-render surface to `80x64` multiples (`w = (w+79)/80*80`, `h = (h+63)/64*64`),
so a `512x256` bloom target became a `560x256` host image (etc.). `EnsureResolveMirror`
(`textures.cpp:1421-1422`) allocates the resolve mirror at `ScaleDimBy(InfoWidth(info), kx)` =
the exact `512x256`, so the hand-off gate in `resolve.cpp` (`whole_host = whole &&
src_host->width == mip_w_host && src_host->height == mip_h_host`) was false for all 36 targets
and each took `QueueResolveCopy` instead of `SurfaceTransferToMirror`.

Fix in `surfaces.cpp:113-129` (fix121): `HostAllocationSize` uses the guest `width x height`
exactly and only keeps the `IsTextureCameraShape` bucket minimum (`>= 1280x720` / 80x64
aligned) for picture-in-picture camera targets. All bloom/adaptation targets are `<= 256` on at
least one axis, so `SurfaceRenderScale` returns `1.0` (`surfaces.cpp:185-186`) and
`DescribeSurfaceImage` now produces `width x height` equal to the mirror size. With
`same_format` (host `fmt 10` = `R16G16B16A16_FLOAT` on both sides), `at_k`, `whole_host`,
`covers_image` (`mips 1`), and matching flags/dimension/committed/pool (`fix102`), the hand-off
gate in `resolve.cpp:624-644` now takes `SurfaceTransferToMirror` (zero copy).

Expected on device: `partial` copies `36 -> 0`, `handed` `1 -> 37+`, `resolve` drops by most of
`3.3-3.7 ms`; the `1x1` `cfmt 14` resolve has different source/mirror formats (`fmt 35` vs
`fmt 10`) and stays a 1x1 blit. `[UNVERIFIED ON DEVICE]`.

### 5.4 Predicated-tiling depth strips coalesced to one full-surface resolve (`[OBSERVED]` + `[VERIFIED IN CODE]`)

`[OBSERVED]` `_014.log` `[tiling]` `12:51:17`: `surface 0x82f70e08 drawn whole at 1280x720
(predicated tiling)` and `0x82f70d80`; `[resdump] t1500` shows `0x82f70d80 -> 0x82f70d4c` as
three full-width bands (`0,0,1280,256`; `0,256,1280,256`; `0,512,1280,208`) issued twice per
frame (`6` blits), costing `resolve-depth 1.45-1.50 ms` GPU.

Fix (fix122): `GuestSurface` (`resources.h:191-215`) carries per-source strip state.

- Only `depth_source` resolves whose destination geometry equals the source (`dest_level 0`,
  `mips 1`, same width/height), that are not `redirect_hit`/`alias_src`, and whose rects are
  full-width bands (`vx == 0 && vw == surface width`) enter learning.
- A frame's bands accumulate contiguous coverage from row 0 (`stripCovered`, `stripBottom`); a
  strip starting above `stripBottom` marks a gap and prevents learning. On the next frame the
  first band promotes only if the previous frame's set covered `[0, height)` (and was not
  interrupted by a sub-rect/alias/redirect).
- The promoted frame resolves the whole surface once via `blit(*dest, 0, 0, 0, surf width,
  surf height, 0, 0)`, recording `stripPromotedFrame/Serial/Dest/Level`; all following strips
  (including the guest's duplicate set) no-op while `writeSerial` is unchanged
  (`resolve.cpp:886-890`). Because the whole-surface resolve is now `whole_host`, the existing
  depth copy route (`QueueResolveCopy` with `depth=true`) is used - a route already exercised on
  device (`[copies: depth 2]` in `_014.log`); the 6 sampled strip blits become one copy + 5
  no-ops per frame.
- A non-band sub-rect resets learning (`stripFullLearn=false`), so a changed tiling shape never
  skips pixels. A mid-frame redraw (`writeSerial` change) or destination/level switch resets
  accumulation without promoting; promotion only happens on a new frame's first strip.
- Bounded logs `[strip122] learned depth strips ...` and `[strip122] promote depth ...` (4 each)
  let the next device log confirm the learned shape. Skipped strips increment
  `perf.resolve_noops`.

Expected on device: `resolve-depth` blits/dispatch disappear and `[perf]` shows `copies: depth`
+1 while `resolve-depth` drops from `1.45-1.50 ms`; the visual depth must match the strips.
`[UNVERIFIED ON DEVICE]`.

### 5.5 B10G11R11 audit and `full 8@1x` pass identification (`[OBSERVED]` + `[VERIFIED IN CODE]`)

- `_014.log` contains **zero** `cfmt 3`/`cfmt 12`/`guest_cfmt 3`/`guest_cfmt 12`
  (`k_2_10_10_10_FLOAT` / `_AS_16_16_16_16`) targets: all 36 `[small16f]` draws are `cfmt 7`
  (`k_16_16_16_16_FLOAT`), all 36 partial resolves are `guest_cfmt 7`, and the PSO dump only has
  host `rtFormats` `10`, `20`, `35`. Plume's `RenderFormat` has no `B10G11R11_UFLOAT_PACK32`, and
  switching the `cfmt 7 -> R16G16B16A16_FLOAT` hosts to 11/11/10 would drop alpha and 16-bit
  mantissa on the entire bloom/adaptation chain and break the same-format zero-copy hand-off
  that fix121 enables. **Decision: not enabled.** The new `[full16]` audit (first 4 unique
  full-frame host-fmt-10 targets, `draw.cpp:4360-4380`) will catch any future `cfmt 3` pass on
  device without guessing.
- `full 8@1x` is `[perf]`'s name (from `GpuTargetCategory`) for a single full-frame
  `1280x720`, host format `20` (`R8G8B8A8_UNORM`), no-depth, 1x, non-additive draw: `1.93 ms`
  (1 draw) in `_014.log` `12:52:03` (`2.18 ms` in `12:52:33`). New bounded `[full8]` dump
  (`draw.cpp:4317-4358`, first 8 unique `vs/ps/rt0`) prints target/guest cfmt/vs/ps/rt0/prim so
  the next device log names the pass before any optimization is attempted.
  `[UNVERIFIED ON DEVICE]` (log emission only).

### 5.6 Preset row honesty and live 720p/900p/1080p apply (`[OBSERVED]` + `[VERIFIED IN CODE]`)

`[OBSERVED]` `_014.log:32`: `[gpu] internal render 2712x1220 (display = 1.694x the guest's
1280x720)` while Options previously showed `FAST (MOBILE)`: the saved config
`Spiderman Web Of Shadows.toml` has `[wos] render_scale = 0.0` (`NATIVE (PANEL)`) with no
`perf_preset` (default label `performance`). The preset row rendered the stored label without
comparing the live values, and a preset only writes its fields when the row is changed
(`overlay.cpp:1729-1760`).

Fix in `overlay.cpp:1730-1785` (fix123): the row resolves the stored preset's expected values
per active backend (native: `render_scale`, `msaa`, `anisotropy`, `host_aa`; Xenos fallback:
`resolution_scale_x/y`, `native_2x_msaa`, `gamma_render_target_as_unorm16`,
`anisotropic_override`) and shows `CUSTOM` whenever the live config differs from the stored
preset. Choosing a preset still performs the same one-shot writes (including
`render_scale = 1.0/1.25/1.5` for FAST/CONSOLE/HIGH); it does not pin the resolution row, and
the preset is **not** auto-applied at boot so user-chosen 720p/900p/1080p survives restarts.

Live path verified in code: INTERNAL RESOLUTION (`overlay.cpp:1624-1650`) writes
`Video().render_scale` and calls `native_renderer::SyncSettings()` →
`ApplyLiveEotTargetsAndTuning` (`native_renderer.cpp:155-190`) sets
`eot_resolution = "native"`, `eot_render_scale = scale` (or `"display"` for `0.0` =
NATIVE PANEL) and raises `live_targets_dirty`; `PresentLocked` (`present.cpp:839-853`)
increments `surface_generation`/`texture_generation`, so the next surface lookup recreates
host images at the new scale (`surfaces.cpp:496-501`). Resolution rows are 720 rows
(`640/1280/1600` width per aspect), 900 rows (1.25x) and 1080 rows (1.5x); a new log line
`[gpu] live targets: internal render WxH (scale X.XXXx = native, msaa N)` (`present.cpp:849-853`)
proves each change applied live in the next device log. `[UNVERIFIED ON DEVICE]`.

## Part 6: 2026-12-18 Round — Bindless slot safety, debounced live targets, stale resolve mirrors (`fix124`)

### 6.1 Bindless descriptor slot crash (`[OBSERVED]` + `[VERIFIED IN CODE]`)

`[OBSERVED]` device evidence from the 15:16 crash run (`LOGS/Spiderman Web Of Shadows_002.log`):
- startup log line 31 reports `Vulkan on Mali-G720 MC7 ready: swapchain 2712x1220, 32768
  bindless texture slots`;
- the runtime log ends abruptly at `2026-12-17 15:16:24.777` (`_002.log:894`) right after
  `wos: load gate ...` / `wos: jobs [job=0090F810 ...]` with no orderly shutdown line;
- the corresponding device tombstone captured in that run (logcat rotated out of the current
  `LOGS/`, recorded in the prior session) is `15:16:24.818` `SIGSEGV` in the `reeot render`
  thread (`tid 22340`), fault address `0x6ca35ca00c`, registers `x2 = 0x485e` (18,526),
  `x21 = 0x485f`, with the faulting access at `x10 + 0x84`; `18,526 * 24 = 0x6c8d0` is the
  descriptor-array stride, and frames `#04-#08` resolve inside `libGLES_mali.so`
  (`0x15c1160`, `0x1692470`, `0x168a740`, `0x16af3fc`, `0x16b1924`).

`[OBSERVED]` limitation: the crashing APK's `libmain.so` is not present in the workspace
(`find` found no matching artifact), so the `libmain.so`/guest-side addresses could not be
symbolized with `addr2line`/`llvm-symbolizer`; the `libGLES_mali.so` addresses are library
offsets from a different device build and are not portable. This remains an open symbolization
item for the next crash capture (upload `libmain.so` + unstripped APK build).

`[INFERRED]` root cause: 18,526 is inside the old 32,768-slot bindless table, and the old
allocator linearly scanned `descriptor_slot_used` from slot 3 while retired texture views were
only freed through the two-frame graveyard. Slots were never bounded safely nor reused in O(1),
so a long-lived set of cached/swizzled views could walk descriptors into high index territory
inside the Mali driver's descriptor buffer.

Fix (`fix124`, `[VERIFIED IN CODE]`):
- `device.h:37` lowers the bindless texture table from `32,768` to `12,288`
  (`kBindlessTextureCount = 12288`) — below the observed 18,526 faulting index — and adds
  `descriptor_free_list` plus active/peak/exhausted/recycled counters (`device.h:243-247`).
- `device.cpp:1039-1049` initializes a LIFO free list of all slots `12287..3` (keeping slots
  `0..2` for the null 2D/cube/3D descriptors), sets `descriptor_active = 3`,
  `descriptor_peak = 3`, and clears retired graveyards on layout creation.
- `frame_ring.cpp:495-513` `AllocateDescriptorSlot` now pops a free slot in O(1) and tracks the
  active peak; `DrainDescriptorSlotsLocked` clears the descriptor back to the null view and
  pushes retired slots back onto the free list. Retirement is unchanged in being deferred to the
  graveyard of the recording frame and drained only in `AdvanceAndWaitReused` after
  `waitForCommandFence` for that frame (`frame_ring.cpp:127-150`), so a recycled slot cannot be
  overwritten while the in-flight GPU still references it.
- `frame_ring.cpp:546-575` bounds exhaustion logging to the first 8 events and reports active,
  peak and pending retired counts so a device log proves whether the cap is approached.

`[UNVERIFIED ON DEVICE]`: crash freedom with the 12,288 cap and free-list recycling still needs a
device run; the next log's ready line will print `12288 bindless texture slots`.

### 6.2 Live target changes debounced and mirror rebuilds (`[OBSERVED]` + `[VERIFIED IN CODE]`)

`[OBSERVED]` `_004.log`:
- `12:01:25.701` `[gpu] live targets: internal render 3202x1440 (scale 2.000x = native, msaa 1)`;
- `12:01:26.580..28.629` six rapid changes in ~3 seconds:
  `800x360 -> 1200x540 -> 1600x720 -> 2000x900 -> 1600x720 -> 2000x900`.
The old path flipped an atomic `live_targets_dirty` flag and rebuilt targets on the very next
present for every slider tick/preset write, churning surface images and orphaned mirrors.

Fix (`fix124`, `[VERIFIED IN CODE]`):
- `device.h:39,414-415`: `kLiveTargetsSettleNs = 120 ms`; `live_targets_epoch` +
  `live_targets_deadline_ns` replace the boolean dirty flag.
- `native_renderer.cpp:175-194` (`ApplyLiveEotTargetsAndTuning`): on a changed scale/MSAA/aniso/
  aspect it stores the new deadline (release) then increments the epoch (release), so a later
  present that observes the new epoch also observes the new deadline.
- `present.cpp:836-861`: applies only when `live_epoch != live_targets_applied_epoch` and
  `now >= live_deadline`; then bumps `surface_generation`/`texture_generation`, sets
  `resolve_mirrors_stale`, and logs `[gpu] live targets: ... epoch N`. Rapid drags coalesce into
  one rebuild 120 ms after the last change.

`[OBSERVED]` stale resolve mirrors in `_003.log`/`_004.log`:
- `_003.log:317` (`15:49:12.433`, 14 s after the live change to `2712x1220` at `15:48:57.971`):
  `[resdump] t1500 blit part 1 src ... host 2712x1220 ... dst ... host 2000x900 ... whole_host 0`
  — the source surface had the new `2.0x`/panel size but its resolve-own texture mirror was still
  at the old `1.25x` `2000x900`, forcing a blit on every resolve.
- `_004.log:332` (`12:01:40.844`) mirrors the same mismatch after the `2.000x` change.
- `[VERIFIED IN CODE]` cause: `EnsureResolveMirror` (`textures.cpp:1395`) only reallocated when
  `!t.resolveOwned || t.resolveProvisional`, so once a `GuestTexture` became resolve-owned its
  host never followed a live `render_scale` change; `resolve.cpp` passed the surface's new scale
  but the mirror stayed at its old dimensions.

Fix (`fix124`, `[VERIFIED IN CODE]`):
- `textures.cpp:1408-1514` `EnsureResolveMirror` now always tests whether the existing host
  matches the requested depth/format/width/height (`host_fits`) and rebuilds it when not, even if
  resolve-owned; it also records the mirror's scale/base-scale metadata
  (`resources.h:133-138`, `textures.cpp:1511-1514`).
- `textures.cpp:1526-1580` adds `RebuildResolveMirrorsForLiveScale`: after a debounced live target
  change it walks resolve-owned textures with hosts, predicts the new scale (shadow 1024x1024 ->
  `ShadowMapTargetScale`, `<=256` -> `1x`, otherwise previous mirror scale projected by
  `new_base / old_base`), skips already-matching hosts, and otherwise releases the old mirror
  (`SurfacesReleaseMirror`, `TextureReleaseBorrower`, `FlushAliasDependents`, `ParkHostTexture`)
  and recreates it via `EnsureResolveMirror` at the new scale.
- `present.cpp:893-899` calls the rebuild once after `FlushPendingResolveCopies` when
  `resolve_mirrors_stale` is set and logs
  `[mirrors] rebuilt N stale resolve mirrors for live scale X.XXXx (WxH)`.
- Because `EnsureResolveMirror` itself now enforces `host_fits` on every resolve, a prediction
  that differs from a special surface rule (e.g. camera/PiP buckets) is still corrected to the
  exact passed surface scale on its next resolve; the sweep exists so untouched mirrors are also
  updated immediately (preventing stale-mirror copies across all resolve-owned textures).

`[UNVERIFIED ON DEVICE]`: needs a device log showing one `[gpu] live targets ... epoch` line per
settled change, a matching `[mirrors] rebuilt N ...` line, and `[resdump]` entries whose
`src host WxH` equals `dst host WxH` after a live scale change.

### 6.3 Local verification for this round

- Syntax checks (`-fsyntax-only`, Android defines): `device.cpp`, `frame_ring.cpp`, `textures.cpp`,
  `present.cpp`, `native_renderer.cpp` all pass after adding temporary out-of-tree stubs for the
  build-generated `shaders/*.hlsl.spirv.h` headers and `SDL3/SDL_events.h` used only by the
  standalone syntax checker.
- Local host tests: `wos_touch_test` (`touch tests passed`) and `wos_runtime_test`
  (`unresolved_hook_test: all checks passed`) both exit 0.
- Shader cache untouched by this commit (`fix124` changes no shader blobs).

## Part 7: Commit 2 — Visual parity audit (packed cube tails, format gaps, Xenos signs/swizzle, COLOR0, FP16)

### 7.1 Packed-mip-tail diagnostic (`[OBSERVED]` + `[VERIFIED IN CODE]`)

`_004.log:353-354` shows the only guest cubes bound in gameplay (`vs 346a3edd1e861b0c slot 0
va 0xeb001140 128x128 guest_fmt 20 -> host_fmt 76 mips 8 resolve_owned false uploaded true`,
and the same for `guest_fmt 18` at slot 5) and `_004.log` has **zero** `[packed]` lines because
the diagnostic did not exist. The math was verified against the SDK: `textures.cpp:607-654`
passes `depth = is_3d ? depth : 1`, absolute `level`, block-space `x/y/z_blocks` and
`array_layer_stride_bytes` per face to `GetGuestTextureLayout`/`GetPackedMipOffset`, matching
`rexglue-sdk/src/xenos/texture_layout.cpp`; `TextureInfo::FromFetchConstant`
(`rexglue-sdk/src/xenos/texture_info.cpp:68`) sets `has_packed_mips = fetch.packed_mips`, so the
packed path is live for cubes in our build too.

**Change:** `textures.cpp:715-733` (fix: bounded 48-line `[packed]`) logs `va w h fmt level
stored address x/y/z_blocks guest_pitch extent host_fmt host_size host_slice out_pitch out_bpb
slices tiled` for every packed level uploaded. This is the device-side proof needed before
touching `fix70`'s cube LOD clamp or the uploader; no behavior change.
`[UNVERIFIED ON DEVICE]`.

### 7.2 Texture format gaps (`[VERIFIED IN CODE]` + `[OBSERVED]`)

`MapTextureFormat` (`format.cpp:56-173`) maps all formats observed in `_004.log`
(`fmt 2 k_8 -> R8_UNORM` for the 1280x720/640x360 Bink frames at `12:01:18-19`, `fmt 18/20`
BC2/BC3 -> ASTC host fmt 76 for cubes, `fmt 10` RGBA16F targets, `fmt 20` RGBA8
`full8` targets). Still unmapped: `k_10_11_11` (16), `k_11_11_10` (17),
`k_10_11_11_AS_16_16_16_16`, `k_11_11_10_AS_16_16_16_16`, `k_1_REVERSE`,
`k_Cr_Y1_Cb_Y0_REP`, `k_Y1_Cr_Y0_Cb_REP`. The reference maps 10/11/11 and 11/11/10 to
`R16G16B16A16_UNORM` through load shaders (`texture_cache.cpp:163-170`), but our uploader has
no such converter; mapping them to a host format without one would sample uninitialized memory
(they currently fail safely at `textures.cpp:288`). No `_004.log` texture uses them.
`convert = true` formats (`DXT3A*`, `CTX1`, packed 10/10/10 etc.) still take the early return at
`textures.cpp:582-590`; none appeared in `_004.log` either (the only `[textures]` lines are
`fmt 2` Bink slices). No speculative mapping added; audit stands.

### 7.3 Xenos gamma/signed swizzle, `DecodeDeclType`, `COLOR0` (`[VERIFIED IN CODE]`)

- `DecodeDeclType` (`format.cpp:337-454`) matches the Xenos declaration encoding: `COLOR0`
  `k_8_8_8_8` gets `B8G8R8A8_UNORM` when the D3DCOLOR swizzle field is `0x18`
  (`format.cpp:355,377-378`) and otherwise RGBA8 UNORM/SNORM/SINT/UINT; bit 9 is cleared for
  float decls `30/31/32/36/37/38/57` (fix38), `k_16_16`/integer variants are SINT/UINT
  (fix58), packed DEC3N (7) and 10/11/11 (16/17) are `R32_UINT` with the shader-decode flags
  (`vertex_layout.cpp:358-410`; MVK path binds `R32_FLOAT`). `_004.log` layouts show
  `[COLOR0 s0 +12 fmt 25]` / `[POSITION0 fmt 6]` etc. and no unmapped-decl warnings.
- Sampling signs: `GuestTexture::gammaSigned` (`textures.cpp:1189`) uses only
  `fetch.sign_x == TextureSign::kGamma`, and `draw.cpp:2223-2237` derives the biased/gamma/
  signed masks from `sign_x` and `sign_w` only, with an `srgb_view` exemption for BC/RGBA8/ASTC
  sRGB views. Reference `SwizzleSigns` (`texture_layout.cpp:429-462`) derives a **per-output
  component** sign from `fetch.dword_0` bits `2 + swizzle*2` (`X/Y/Z/W` signs at bits
  2-3/4-5/6-7/8-9) and marks constant swizzles. So our path does not consume `sign_y`/`sign_z`
  or the swizzle-selected sign per output lane; that is a `[VERIFIED IN CODE]` discrepancy, but
  the current mapping is device-tuned (fix101 etc.) and the SPIR-V is precompiled guest code, so
  it is **not changed** without a device A/B. `[cube]` (`draw.cpp:2306-2325`) now logs all four
  signs and the 12-bit fetch swizzle (`sign_y`, `sign_z`, `swizzle` added) for the next device
  run. `[UNVERIFIED ON DEVICE]`.

### 7.4 FP16 / B10G11R11 (`[VERIFIED IN CODE]` + audit decision)

`k_2_10_10_10_FLOAT` and `k_2_10_10_10_FLOAT_AS_16_16_16_16` (`cfmt 3/12`) map to
`R16G16B16A16_FLOAT` in `ConvertColorRenderTargetFormat`/`ResolveDestinationFormat`
(`format.cpp:32-36,203`). No FP16 decoration was added: guest SPIR-V is precompiled and
`RelaxedPrecision` would taint positions/UV/depth as noted in Part 2.1. `B10G11R11_UFLOAT`
is not a Plume `RenderFormat` and would drop alpha and mantissa bits; decision unchanged.

## Part 8: Commit 3 — Resolve hand-off copy provenance, cfmt 12, full8 pass

### 8.1 `[copies: depth 3 ... regret 25 ...]` provenance (`[OBSERVED]` + `[VERIFIED IN CODE]`)

`_004.log:1066` steady gameplay: `resolve 0.32 (48; 29 copies, 10 handed, 2 noop, 1 dead, ...
10 twin ...)` with `[copies: depth 3 partial 0 mirror 0 meta 0 regret 25 other 0]`. The
per-frame split shows `fix121`/`fix102` removed the 36 partial bloom copies (`partial 0`): all
remaining copies are the 3 depth resolves and 25 `regret` copies. Code path verified:
`resolve.cpp:624-643` is the zero-copy hand-off gate (now `host_fits` in `EnsureResolveMirror`
and exact mirror sizes from `HostAllocationSize` removed the partial misses), and the copy path
at `resolve.cpp:644-679` covers the rest. `regret` copies arise by design: `NoteHandoffRegret`
(`surfaces.cpp:664-669`) sets a per-ordinal bit when handed content is taken back
(`SurfaceTakeBack`, `surfaces.cpp:876-920`), and `resolve.cpp:543` refuses a second hand-off
for that ordinal so a surface that is redrawn after being resolved is copied into its mirror
instead of ping-ponging take-back copies. No provably redundant copy exists in that set under
the current single-host-target model; no hand-off gate was loosened without device evidence.

**Changes (bounded, diagnostic only):**
- `resolve.cpp:656-686`: `[copyreason]` (max 32 lines each for `depth` and `regret`) logs
  source/destination VAs, host sizes/formats, level, rect/dest rect, scale, surface size,
  ordinal, regret mask and every gate term (`own/dstref/whole_host/covers/at_k/ms/alias/
  fmt_same`). The next device log identifies every remaining copy and validates the 3 depth
  copies (`resolve-depth` strips after `fix122`).
- `surfaces.cpp:900-911`: `[twin]` (max 16 lines) logs each take-back (`surf va, mirror va,
  w, h, formats, serials`), naming the 10 `twin` transfers.
No copy elision beyond the already-committed `host_fits`/allocation fixes; `[UNVERIFIED ON
DEVICE]` for the new logs.

### 8.2 `0x82f70e08` / `cfmt 12` audit — keep RGBA16F, no B10G11R11 (`[OBSERVED]`)

`_004.log:355-362` `[full16] t1722 target 1280x720 (guest 1280x720 cfmt 12) color 1 depth true
... rt0 0x82f70e08 host_fmt 10` for four pixel shaders (`ef121786372856bc` 4056 verts,
`117e93e7c2d2a72a` 600, `9358f9a65d58526a` 606, `f6fbcecea904ac2b` 39); `[tiling]`
`_004.log:346,351` shows `0x82f70e08 drawn whole at 1280x720 (predicated tiling)` and its
resolve. `cfmt 12 = k_2_10_10_10_FLOAT_AS_16_16_16_16` (7e3 RGB + UNORM alpha, reference
`format.h:71`) is represented as `R16G16B16A16_FLOAT` (`format.cpp:32-36`), and because
`ResolveDestinationFormat` defaults to `R16G16B16A16_FLOAT` (`format.cpp:203`) the target and
mirror share host format 10. The decoded SPIR-V dumps in
`/data/user/0/com.oc.ide/files/usr/tmp/opencode/shaders/` store a `v4float` RGBA output
(`ef121786372856bc_spirv.spvasm:2513-2514`, `117e93e7c2d2a72a_spirv.spvasm:6193-6194`,
likewise `9358f9a65d58526a` and `f6fbcecea904ac2b`), with `FClamp` on the `v4float` value;
switching to `B10G11R11_UFLOAT`/`R11G11B10` would drop the alpha lane (and reduce mantissa
precision for 7e3) on this resolved full-frame pass. **Decision: keep RGBA16F, no
B10G11R11**, consistent with Part 5.5; `clamp7e3` blit path stays.

### 8.3 `full 8@1x` pass identification (`[OBSERVED]` + SPIR-V evidence)

`_004.log:349,572-575,603` `[full8]` names the full-frame RGBA8 draws: mostly
`vs b3a008449dbb3fa1` with four pixel shaders — `539fc9f00bfb0b9c` (3 samples, `t1721`),
`ab7c930ca8025eb0` (8 samples, `t2358` ×4 targets), `195fa714edc41a84` (2 samples, `t2467`) —
and intro draws `01254d650ae4ac5f` / `a25695e6484bf8fa` (5 samples, `t232/t233`). `full 8@1x`
costs `1.65 ms/frame` (1 draw) steady in `_004.log:1066` and up to `2.4-3.2 ms` in
`_003.log:536/590`. The decoded SPIR-V confirms these are fragment passes performing 2-8
texture fetches/samples into one RGBA8 target; no host-side texture-slot change or duplicate
state is evident from the recorder, so no optimization is forced without device profiling.
The existing bounded `[full8]`/`[full16]` logs (`draw.cpp:4317-4380`) stay as the device
provenance gate. `[UNVERIFIED ON DEVICE]`.

### 8.4 Verification (local)

- `/data/user/0/com.oc.ide/files/usr/tmp/ccheck.sh` (`-fsyntax-only` on all modified files):
  clean.
- `wos_touch_test`: `touch tests passed`; `wos_runtime_test`: `unresolved_hook_test: all checks
  passed` (exit 0 each).
- `python3 scripts/shaders/optimize_shader_cache.py --verify --codec .../smolv_codec`:
  `decode: 3202 ok, 0 failed`, `spirv-val: 3202/3202 modules valid` (cache untouched).
- All code changes in Commit 2 (`textures.cpp`, `draw.cpp`) and Commit 3 (`resolve.cpp`,
  `surfaces.cpp`) are diagnostics/audit only; device verification is pending.

## Part 9: 2026-12-19/20 Commit 1 — direct BC decode, packed cube-tail validation (visual parity)

This is the first **fix** commit after the two diagnostic-only commits (`d1aa20b`, `f81dee3`).
It changes runtime behaviour; it is not another telemetry round.

### 9.1 BC1/2/3/4/5 decode is no longer replaced by ASTC/EAC (`[OBSERVED]` + `[VERIFIED IN CODE]`)

- `bc_decode.h:128-211` already contained a complete CPU decoder for BC1, BC2, BC3, BC4 and BC5
  (including sRGB aliases, explicit BC2/BC3 alpha, the BC4 `a0 > a1` / `a0 <= a1` modes, odd
  width/height clipping and destination pitch). The problem was the selection function:
  `bc_decode.h:216-240` (HEAD) returned `ASTC_4X4_UNORM(_SRGB)` whenever
  `caps.astcCompression`, and `ETC2_EAC_R11(_G11)` whenever `caps.etc2Compression`, so on Mali
  the decoder was bypassed by a lossy/limited encoder path.
- Commit 1 makes `TranscodeTargetFormat` (`bc_decode.h:220-225`) always return
  `UncompressedTargetFormat(f)`; `DecodeLinearSlice` is now the only path. The header is also
  self-contained (`bc_decode.h:8-14` local `u8/u16/u32/u64` aliases instead of `rex/types.h`).
- `tests/texture_bc_test.cpp` is an independent test: BC1 opaque/punch-through/sRGB, BC2
  nibble alpha, BC3 interpolated alpha, BC4 both endpoint modes, BC5 RG, odd `7x5` BC1 and
  `5x3` BC4 clipping/padding, and packed-tail placement. It is wired as `wos_texture_bc_test`
  (`CMakeLists.txt:55-85`, `:101`, `:462`) and built by CI
  (`.github/workflows/build.yml:58`).
- The packed-tail test compares the SDK's `GetPackedMipOffset` against an independent
  implementation for the two real cases in the device logs: `1024x2048` DXT1 (`fmt 18`) levels
  `6..10`, and the `128x128` DXT4_5 cube (`fmt 20`) levels `3..7`; it then decodes every packed
  cube level from its offset inside one shared 32x32-block tile
  (`tests/texture_bc_test.cpp:341-449`). Local ctest with `REXSDK_DIR` set passed, so the
  SDK-compared branches were compiled and matched.

### 9.2 Cube mip clamp/bias removed (`[VERIFIED IN CODE]`, `[UNVERIFIED ON DEVICE]`)

- HEAD forced `wos_cube_tail_clamp() == true` (`native_renderer.cpp:380`) and
  `textures.cpp:1777-1812` clamped every packed cube map's sampler to `packed_level - 1`; an
  optional `wos_debug_cube_lod_bias()` added whole mip levels. That was a diagnostic workaround
  for the old tail upload/decode path.
- Commit 1 removes the two `extern "C"` declarations (`textures.cpp:39-42`), the clamp/bias
  block (`textures.cpp:1776` onward) and both hook definitions (`native_renderer.cpp:377-386`).
  Cube maps now sample all levels. The unit test above proves the packed placement/decode the
  clamp was hiding; it does not prove the on-device shimmer is gone. **Device A/B is still
  required** before claiming the glass/reflection shimmer is fixed.

### 9.3 Deliberately not changed without device evidence (`[OBSERVED]`)

- `fix67` depth precision, `fix83` streaming/slice hash invalidation, `COLOR0` BGRA vs RGBA,
  `kGamma`/`k_8_8_8_8_GAMMA`, `cfmt 12` FP16 and cube face sign/swizzle remain as documented in
  Parts 7/8. No code change was made for them in this commit: the logs and shader dumps bound the
  behaviour, but there is no device A/B proving a change would improve it rather than shift it.
- No shader cache file was modified, so the earlier `3202/3202` `spirv-val` result remains valid.

### 9.4 Verification (local, this round)

- `bash /data/user/0/com.oc.ide/files/usr/tmp/ccheck.sh` on `bc_decode.h` consumers and
  `native_renderer.cpp`: clean.
- `ctest --test-dir .../oc-build-tests --output-on-failure`: `wos_touch_test`,
  `wos_runtime_test`, `wos_texture_bc_test` all passed (`100% tests passed out of 3`).
- `git diff --check`: clean.
- Status: `[VERIFIED IN CODE + UNIT TEST]` for decode/placement; `[UNVERIFIED ON DEVICE]` for
  the visual result (cube tails, reflections, textures).

## Part 10: 2026-12-19/20 Commit 2 — zero-copy take-back, depth hand-off, copy elimination

### 10.1 Baseline copied work (`[OBSERVED]` in `LOGS/Spiderman Web Of Shadows_006.log`)

- Steady frame `_006.log:639` / `:676`: `28 copies, 11 handed, ... 11 twin` and
  `[copies: depth 3 partial 0 mirror 0 meta 0 regret 25 other 0]`.
- `_006.log:1143` (19:42:29): `gpu 30.48 ms/frame: full 16f+z@1x 16.80 (2212 draws)
  resolve 3.77 ... full 8@1x 1.75 (1 draws)`; `resolve` line still `28 copies, 11 handed,
  11 twin`.
- Camera-drag hitch `_006.log:1123-1124`: frames 8324/8325 at `45.69/45.83 ms` GPU, with
  `full 8@1x 8.86/8.93` and `resolve 6.66/6.51`.
- Depth copies `_006.log:338,340,431,432`: `1024x1024 fmt34`
  `0xbf79f8->0xbf79c4` and `0xc20038->0xc20004`; strip promotion at `_006.log:399-401`
  (`0x82f70d80 -> 0x82f70d4c`, 3 strips) still copied the whole `2400x1080` surface.

### 10.2 Take-back is now a `HostTexture` swap, not a copy (`[VERIFIED IN CODE]`)

- HEAD `surfaces.cpp:899-927`: `SurfaceTakeBack` transitioned both images to
  `COPY_SOURCE`/`COPY_DEST`, recorded `copyTextureRegion`, incremented
  `surf.perfTransfers`/`s.perf.surface_transfers` (the `twin` column) and called
  `NoteHandoffRegret`.
- Commit 2 `surfaces.cpp:871-913`: the same function flushes queued resolve copies and
  deferred transitions, then `std::swap(lender->host, dst)`; the drawn image returns to the
  surface and the mirror receives the old image with `needsClear=true`. The mirror's
  `contentSerial`/`bindingGeneration` are bumped, no GPU copy is recorded, and
  `surface_transfers` is no longer incremented. `SurfaceTransferToMirror`
  (`surfaces.cpp:782-810`) flushes both queues before its own swap and sets
  `host_keeps=false` for depth.
- Every bind/clear path that can meet a Borrowed surface now takes the image back first:
  `SelectTargetImages` (`draw.cpp:368-373`), `ReplayClearLocked`
  (`draw.cpp:5571-5590`), `ClearSource` (`resolve.cpp:110-116`), the resolve redirect
  (`resolve.cpp:407-419`), the deferred source prep (`resolve.cpp:895-926`),
  `SurfaceImageForDraw` (`surfaces.cpp:972-987`) and `SurfaceDepthSingle`
  (`surfaces.cpp:1010-1027`).
- Result in code: the 11 take-back copies disappear and the `twin` counter has no remaining
  increment in this path. Target: `twin 0`. Redirect-region copies (`SurfaceRedirectEnd`) still
  count in that column if the redirect path is used; the baseline logs show none in gameplay.

### 10.3 Regret bookkeeping removed (`[VERIFIED IN CODE]`)

- `resources.h:120-125` and `:170-173` (HEAD) held `resolveOrdinal`, `handoffRegretMask`,
  `handoffFrame`, `handoffMirror`, `handoffMirrorOrdinal`; `surfaces.cpp:664-669` set a regret
  bit in `NoteHandoffRegret`. Commit 2 removes those fields and the function.
- `resolve.cpp:519-521` now uses `const bool regretted = pk.refresh;` and the hand-off gate
  (`:600-617`) no longer excludes a second hand-off by ordinal. The copy-provenance counter
  (`resolve.cpp:635-670`) no longer increments `copy_reason_regret`; the column stays in the
  `[copies:]` line as a zero-valued diagnostic rather than being silently repurposed.
- Result in code: no path can produce a "regret" copy. Target: `regret 0`; actual device
  numbers are pending.

### 10.4 Depth hand-off and exact mirror descriptors (`[VERIFIED IN CODE]`)

- `EnsureResolveMirror` (`textures.cpp:1441-1513`) now validates every descriptor field the
  hand-off gate compares: renderable, exact width/height, `depth=1`, `arraySize=1`, single mip
  for depth (`want_mips=1`), `sampleCount=1`, `TEXTURE_2D`, `isDepth`, desc dimension/format/
  flags, `COUNT_1`, `committed = w*h >= 256*256`, and no transient pool. It allocates with the
  same `committed` rule and `nullptr` pool as `CreateSurfaceImage` (`surfaces.cpp:147-174`).
  This is what lets a depth surface and a depth mirror pass the hand-off gate instead of
  falling back to a full copy.
- `SameTextureShape` now compares `committed` (`frame_ring.cpp:36-40`), so a recycled host
  image cannot silently change allocation policy.
- The depth hand-off gate no longer has the `!depth_source` exclusion (`resolve.cpp:600-617`),
  and `SurfaceTransferToMirror` lets depth borrow the single image (`surfaces.cpp:786-791`).
  The deferred source prep (`resolve.cpp:371-375`, `:895-926`) keeps a handed-off whole-surface
  depth resolve in the mirror for the remaining strips of the same frame; the promoted-strip
  skip now also requires the exact destination texture (`stripPromotedTexture`,
  `resources.h:204-210`, `resolve.cpp:828-840`, `:943-954`), so a take-back or mirror rebuild
  cannot turn later strips into blank no-ops.
- Target: `depth 0` copies. `[UNVERIFIED ON DEVICE]`.

### 10.5 `full 8@1x` / `full 16f+z+add@1x` / `full 16f+z@1x` spikes (`[OBSERVED]` + pending profiling)

- The full8 spike is not an extra host copy: `_006.log:1119-1122` shows four full-frame RGBA8
  draws with `ps ab7c930ca8025eb0` into `rt0 0x1428738/0x10cdd88/0x1037a28/0x1102a68`, and
  `_006.log:1211` a fifth at `ps 195fa714edc41a84`. The decoded SPIR-V dump
  (`/data/user/0/com.oc.ide/files/usr/tmp/opencode/shaders/ab7c930ca8025eb0.spvasm`) has eight
  `OpImageSampleImplicitLod`, 127 `OpSelect`, 84 `OpBranch` and 57
  `OpSelectionMerge`/`OpBranchConditional`, with runtime descriptor arrays and no debug names.
  `539fc9f00bfb0b9c` (3 samples) and `195fa714edc41a84` (2 samples) are smaller but similar.
- The full16 spike `_006.log:360-393` is `cfmt 12`/`host_fmt 10` at `rt0 0x82f70e08`, 2212
  draws in the steady `full 16f+z@1x` bucket (`_006.log:1143`) and 37/36 draws in
  `full 16f+z+add@1x`/`small 16f`. The hitch frames `_006.log:1123-1124` coincide with the touch
  camera drag recorded at `_006.log:1115` (`touch: pointer down in gameplay -> camera`), and the
  four extra full-screen RGBA8 passes account for the `full 8@1x 8.86-8.93 ms` component.
- No host-side change is proven to remove these spikes without changing the guest's visual
  output. `clamp7e3` remains; RGBA16F remains (Part 8.2). The next step is on-device Mali
  counters/GPU trace and a frame capture of the touch-drag window, not another speculative
  host-side shortcut. `[UNVERIFIED ON DEVICE]`.

### 10.6 Verification (local, this round)

- `bash /data/user/0/com.oc.ide/files/usr/tmp/ccheck.sh` on `resolve.cpp`, `surfaces.cpp`,
  `textures.cpp`, `frame_ring.cpp`, `draw.cpp`, `native_renderer.cpp`: all `OK`.
- `ctest --test-dir .../oc-build-tests --output-on-failure`: `3/3` passed
  (`wos_touch_test`, `wos_runtime_test`, `wos_texture_bc_test`).
- `git diff --check`: clean.
- Shader cache untouched; the earlier `decode: 3202 ok, 0 failed` /
  `spirv-val: 3202/3202 modules valid` result still applies.
- Status: `[VERIFIED IN CODE]` for the copy paths removed and the descriptor/hand-off
  invariants; `[UNVERIFIED ON DEVICE]` for `regret 0`, `twin 0`, `depth 0`, `handed 36+` and
  for the full8/full16 milliseconds. No post-fix device log exists in this workspace yet.

---

## Part 11 — `fix125` Black-Screen Regression, `VUID-08740` Vertex Layout Parity Fix, and `resolve` / Barrier Optimization

### 11.1 Observed `007.log` Baseline (`866fdde` / `f1ff02c`)

From `LOGS/Spiderman Web Of Shadows_007.log` via `tools/analyze_wos_log.py`:

- `[OBSERVED]` `12:48:57`: `26.13 ms` wall (`38.3 FPS`), GPU `25.15 ms` (`full 16f+z@1x 16.40`, `resolve 3.14`, `small 16f 1.35`, `present 1.21`, `full 8@1x 1.00`, `other 0.66`), `0 copies, 40 handed, 0 twin, 0 regret`, `barrier 33.3/60.4`.
- `[OBSERVED]` `12:49:50`: `30.93 ms` wall (`32.3 FPS`), GPU `30.63 ms`, `resolve 3.86`.
- `[OBSERVED]` `[drop]` lines: `0` (confirms `fix113` eliminated the dynamic VB drop regression).
- `[OBSERVED]` `0x82f70e08` (main `1280x720` `cfmt 12` `k_2_10_10_10_FLOAT_AS_16_16_16_16`, `host_fmt 10` `RGBA16F`) resolves every frame while `[resolve]` still shows `0 copies` yet `resolve` costs `3.14–3.86 ms` GPU time.

### 11.2 Fix 1 — `fix125` Full-Screen Black Flicker (`surfaces.cpp`, `draw.cpp`, `resolve.cpp`)

- `[OBSERVED]` Root cause in `866fdde`:
  1. `SurfaceTakeBack` (`src/gpu/native/eot/src/gpu/surfaces.cpp`) replaced `copyTextureRegion` with `std::swap(lender->host, dst)` and marked `lender->host.needsClear = true`. Whenever a borrowed surface needed its pixels back while another pass (combat post-fx `ps 195fa714edc41a84` / `ab7c930ca8025eb0`, tonemap, pause blur) still sampled the resolve mirror `lender`, `lender->host` became an uninitialized/cleared black texture.
  2. `ReplayClearLocked` (`src/gpu/native/eot/src/gpu/draw.cpp`) and `ClearSource` (`src/gpu/native/eot/src/gpu/resolve.cpp`) called `SurfaceTakeBack` before **whole-surface** clears, needlessly triggering the take-back against live resolve mirrors right before overwriting the entire target.
  3. `NoteSurfaceClearedDepth` (`surfaces.cpp`) did not call `DropBorrow(surf)` on whole depth clears (unlike `NoteSurfaceClearedColor`).
- `[VERIFIED IN CODE]` Changes applied:
  1. `SurfaceTakeBack` (`surfaces.cpp`) restores `TransitionManyLocked` (`COPY_SOURCE` / `COPY_DEST`) + `copyTextureRegion(dst, lender->host)` + `GpuTimingMark` cleanup so `lender->host` remains valid whenever pixels must be copied back.
  2. `ReplayClearLocked` (`draw.cpp`) calls `SurfaceTakeBack` only for partial clears (`!whole` for color; `!(whole && clears_all(surf.host))` for depth).
  3. `ClearSource` (`resolve.cpp`) no longer calls `SurfaceTakeBack` before wiping the whole surface; `NoteSurfaceClearedDepth` (`surfaces.cpp`) now calls `DropBorrow(surf)` when `whole` is true.

### 11.3 Fix 2 — Direct `eot` vs `rexgpu-xenos-vulkan` Visual Parity: Vertex Attribute Formats (`vertex_layout.cpp`)

- `[OBSERVED]` SPIR-V inspection of all 445 Vertex Shaders in `assets/shaders/wos_shader_cache.cpp.gz` via `tools/inspect_shader.py` proved that **only** `BLENDINDICES0` (`51` occurrences) is declared `type=u32x4`; every other VS input (`POSITION0`, `NORMAL0`, `TANGENT0`, `BINORMAL0`, `TEXCOORD0..`, `COLOR0`) is declared `type=f32x4` (`OpTypeVector f32 4`).
- `[OBSERVED]` Direct comparison with `rexgpu-xenos-vulkan` (`spirv_translator_fetch.cpp`): `rexgpu-xenos-vulkan` reads raw `u32` words from an SSBO buffer (`VkBuffer` storage fetch), avoiding Vulkan vertex attribute format/shader-input type matching. `eot` instead binds hardware vertex attributes via `VkVertexInputAttributeDescription`.
- `[OBSERVED]` In `src/gpu/native/eot/src/gpu/vertex_layout.cpp`:
  1. `t.packedDec3 || t.packed111110` (`NORMAL0`, `TANGENT0`, `BINORMAL0` on Spider-Man `c03b94b072238697`, Symbiotes `5fc06db9a2db0d56`, buildings `346a3edd1e861b0c`, rooftops `39330dbb37f4b405`) mapped to `RenderFormat::R32_UINT` (`fmt 36`) when `!g_mvk` — binding `VK_FORMAT_R32_UINT` (`UINT`) to an `f32x4` (`SFLOAT`) shader input violates `VUID-VkGraphicsPipelineCreateInfo-pVertexInputState-08740` and corrupts packed normal/tangent/binormal vectors on Mali-G720 (causing collapsed `NdotV`, saturated Schlick Fresnel, and liquid-chrome specular wrap on suits, symbiotes, and metal props).
  2. `TexCoord` `t.integer && t.sixteenBit` (`4fbcab03c97f0de8`, `076881bf06ffa95b`, `39330dbb37f4b405`, logged with `fmt 29` `sintTex 0x1`/`0x3`) mapped to `R16G16_UINT` (`fmt 29`) / `R16G16B16A16_UINT` + `sintTexcoords` on `!g_mvk`, also binding a `UINT` format to an `f32x4` input.
- `[VERIFIED IN CODE]` Changes applied (`vertex_layout.cpp`):
  1. Unconditionally set `t.format = plume::RenderFormat::R32_FLOAT` when `t.packedDec3 || t.packed111110` (matching the SPIR-V `f32x4` input + `OpBitcast u32(f32)` unpack).
  2. On non-MVK Vulkan, map 16-bit integer `TexCoord` to `R16G16_SINT` / `R16G16B16A16_SINT` with `fix58` `scaled = 0x100` (`VK_FORMAT_R16G16_SSCALED` / `VK_FORMAT_R16G16B16A16_SSCALED`, matching `POSITION256` `fmt 14` already verified on Mali-G720) and `sintTexcoords` left `0`, so hardware delivers `SFLOAT` values with `.yxwz` swap via `swappedTexcoords`.
- `[UNVERIFIED ON DEVICE]` Visual result on Spider-Man blue suit, Symbiotes, metal props, and rooftops pending next device APK test.

### 11.4 Fix 3 — `0-copy` `resolve` Bandwidth (`clamp7e3`) & Vulkan Image Barrier Tightening (`resolve.cpp`, `plume_vulkan.cpp`)

- `[OBSERVED]` `resolve.cpp` set `clamp7e3 = !depth_source && (surf->colorFormat == 3 || surf->colorFormat == 12)` unconditionally, blocking `0x82f70e08` (`cfmt 12` `RGBA16F`) from zero-copy `SurfaceTransferToMirror` or raw copy and forcing every resolve through `HelperBlit` (`blit_ps.hlsl`, `3.14–3.86 ms` @ `2400x1080` in `007.log`), while `rexgpu-xenos-vulkan` (`render_target_cache.cpp`) stores same-format `k_2_10_10_10_FLOAT[_AS_16_16_16_16]` resolves directly without clamping.
- `[OBSERVED]` `ReplayResolveLocked` (`resolve.cpp`) opened `GpuTimingMark(s, s.command_list, kGpuCatResolve)` without closing it back to `kGpuCatOther` on no-op/handoff exits.
- `[OBSERVED]` `VulkanCommandList::barriers` (`third_party/plume/plume_vulkan.cpp`) hardcoded `VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT` on every `VkImageMemoryBarrier` and always OR'd `VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT` into `dstStageMask`.
- `[VERIFIED IN CODE]` Changes applied:
  1. Gated `clamp7e3` behind `Settings::ResolveClamp7e3()` (`eot_resolve_clamp_7e3`, default `false` in `settings.h`/`settings.cpp`) so same-format `7e3` (`cfmt 3/12`) resolves can use zero-copy `SurfaceTransferToMirror`.
  2. Added an RAII `ResolveTimingGuard` at entry of `ReplayResolveLocked` to restore `kGpuCatOther` on every exit path.
  3. Replaced global `VK_ACCESS_MEMORY_READ|WRITE_BIT` on `VkImageMemoryBarrier` in `plume_vulkan.cpp` with per-`RenderTextureLayout` `toTextureSrcAccessFlags` / `toTextureDstAccessFlags` / `toTextureStageFlags`, avoiding `SHADER_READ` source-write flushes and `ALL_GRAPHICS` / `MEMORY_READ|WRITE` stalls across ~33 barriers / ~60 image transitions per frame.
- `[UNVERIFIED ON DEVICE]` Measured `resolve` ms, `handed` count, barrier stalls, and overall FPS after these changes pending next device run.

---

## Part 12 — `app main.49` (`db095ee`) Results, Mali `0x485e` Disassembly, Multi-Mirror Resolve `twin` Fix, Inverse-Aspect Icon Fix, and Minimap Verification

### 12.1 On-Device Confirmation from `db095ee` (`app main.49`)

- `[OBSERVED]` 3D visual parity confirmed fixed on Poco X7 Pro / Mali-G720 MC7 (`m49_45.png`, `m49_50.png`): Spider-Man red/blue suit, brick buildings, glowing windows, crosswalks, trees, lighting, and shadows render cleanly; combat black-screen flicker is gone.
- `[OBSERVED]` `tools/analyze_wos_log.py --compare _007.log _008.log`: wall ms `22.95 -> 18.98` (`-17.3%`, `43.6 -> 52.7 FPS`), GPU ms `18.92 -> 14.92` (`-21.1%`), `resolve` `2.42 -> 1.80 ms` (`-25.6%`), `full 8@1x` `1.23 -> 0.67 ms` (`-45.0%`), `present` `1.72 -> 0.97 ms` (`-43.3%`).
- `[OBSERVED]` `_010.log` (`2000x900` `1.250x`, `382` draws/frame): `resolve 0.12 (12; 0 copies, 11 handed, 0 noop, 1 dead, 0 refresh, 10 twin)` — reverting `SurfaceTakeBack` to `copyTextureRegion` brought back `10` twin take-backs/frame during gameplay transitions.

### 12.2 Priority 1 — `0x485e` `SIGSEGV` Crash Disassembly (`libGLES_mali.so` + `libmain.so`)

- `[OBSERVED]` Exact crash from `LOGS/logcat.txt` (`2026-12-20 22:06:20.665`, `pid 6387`, `tid 7310`, `reeot render`):
  - `signal 11 (SIGSEGV), code 2 (SEGV_ACCERR), fault addr 0x0000006cb087d00c`
  - `x0 = 0xb400006cb08106b8`, `x1 = 0x1`, `x2 = 0x485e`, `x10 = 0xb400006cb087cf88` (`x0 + 18526 * 24`), `x19 = x0`, `x21 = 0x485f`, `x22 = 0xb400006eed4a9570`, `x23 = 0x2`.
- `[OBSERVED]` Symbolized/disassembled call chain against installed `libmain.so` (`BuildId: 3582177e83c1a9c64a7e5c2f954cd9624cdfcac6`) and `/vendor/lib64/egl/mt6899/libGLES_mali.so` (`BuildId: 90214b78e0ca250d`):
  - `#08 libmain.so + 0x16b4038` -> `#07 + 0x16b1b10` -> `#06 + 0x168c88c` (`ReplayDrawLocked` -> `0x168c964`)
  - `#05 libmain.so + 0x1694a80` -> `cmd->setViewports(&vp, 1)` (vtable `+0xb0`)
  - `#04 libmain.so + 0x15c1998` -> `VulkanCommandList::setViewports` -> `vkCmdSetViewport(vk, 0, 1, &viewport)` (`w1 = 0, w2 = 1`)
  - `#03 libGLES_mali.so + 0x914b34` (`0x914a70` `vkCmdSetViewport`/`vkCmdSetScissor`): reads `w9 = [boundPipeline + 0x6e0]` (`viewportState.viewportCount = 2` -> `x23 = 2`), calls `0x1c24440`
  - `#02 libGLES_mali.so + 0x1c244c4`: `x2 = cmd + 0x378` (`0xb400006cb08106b8`), calls `0x1c85750`
  - `#01 libGLES_mali.so + 0x1c859cc`: `0x1c85794` loads `w8 = [x19 + 0xa4]` (`[cmd + 0x41c]`, initialized to `1` at `0x1c1e344`, updated by `vkCmdBindPipeline` at `0x1c22930` and `vkCmdSetScissor` at `0x1c241f8`). When `w8 != 0 && w8 != 1`, `0x1c859b4..0x1c859e4` loops `w21 = 1..[x19 + 0xa4]`, passing `w2 = w21 - 1` into `0x1c85ad0`
  - `#00 libGLES_mali.so + 0x1c85afc`: `ldr s3, [x10, #0x84]` (`x10 = x0 + w2 * 24`), walking off the end of the `0x6d000`-byte `VkCommandBuffer` allocation at `w2 = 0x485e` (`18526`).
- `[OBSERVED]` Defect in `third_party/plume/plume_vulkan.cpp`: `viewportState.viewportCount = renderTargetCount; viewportState.scissorCount = renderTargetCount;` emitted `2..4` on MRT passes (matching `x23 = 2` when combat attack VFX binds MRT) and `0` on attachment-less pipelines, even though `eot` only ever calls `setViewports`/`setScissors` with `count = 1` (`VUID-vkCmdDraw-viewportCount-03417`).
- `[VERIFIED IN CODE]` Changes applied:
  1. `third_party/plume/plume_vulkan.cpp`: forced `viewportState.viewportCount = 1` and `viewportState.scissorCount = 1`, and clamped `setViewports`/`setScissors` submissions to `count = 1`.
  2. `src/gpu/native/eot/src/gpu/draw.cpp`, `resolve.cpp`, `present.cpp`: emitted `setScissors` before `setViewports` so Mali's `[cmd + 0x41c]` scissorCount is updated to `1` prior to `vkCmdSetViewport`.
- `[UNVERIFIED ON DEVICE]` Also note no static Mali instruction in `0x1c18000..0x1c90000` writes `>= 0x485f` into `cmd + 0x41c` (only `1` or `scissorCount` at `0x1c1e344`, `0x1c22930`, `0x1c241f8`), so hardware test must confirm eliminating `viewportCount = 2` prevents the `[cmd + 0x41c]` corruption/overflow loop on attack VFX.

### 12.3 Priority 2 — Multi-Mirror `twin` Copy Elimination & Pipeline Cache v2

- `[VERIFIED IN CODE]` `src/gpu/native/eot/src/gpu/resolve.cpp`: when a non-depth borrowed surface (`surf->content == Borrowed`) is resolved to a *different* mirror (`lender.get() != dest`) and `!alias_src`, peek directly at `lender->host` via `SurfaceContentPeek` instead of calling `SurfaceTakeBack`. Keeps `lender->host` untouched (zero black flicker) while eliminating unnecessary full-screen `twin` take-back copies in multi-mirror resolve chains.
- `[VERIFIED IN CODE]` `src/gpu/native/eot/src/gpu/device.cpp`: bumped `plume_vk_pipeline_cache.bin` to `plume_vk_pipeline_cache_v2.bin` and removed the stale v1 file on boot so the new `fmt 35` / `fmt 31` / `viewportCount = 1` layouts warm cleanly instead of stalling mid-gameplay on `mali-compiler`.
- Kept lossless `RGBA8` BC decoding (`bc_decode.h`) unchanged in this round to avoid mixing encoder risk with the Priority 1 crash verification.
- `[UNVERIFIED ON DEVICE]` `twin`, `resolve-depth`, `resolve` ms, and mid-gameplay shader compile hitches pending next device log.

### 12.4 Priority 3 — Misaligned Inline Button Icons Under `ULTRAWIDE HOR+`

- `[OBSERVED]` Measured icon X offset drift relative to text start across three Ultrawide (`2.2230`) screenshots:
  - `m49_38_tip.png` (`[p(BACK)ress   ]`): `230 / 285 = 0.807`
  - `media_1797785321342_16f63ee9.jpg` (`[t(LT)p   ]`, `the(B)press   `): `~0.81` and `~0.79`
  - `m49_50.png` (`Press(X)   to attack`): `75 / 94 = 0.798`
  - Exact ratio: `1.7778 / 2.2230 = 0.7997` (`0.5625 * 2.2230 = 1.2504`, reciprocal `0.7997`).
- `[OBSERVED]` Decoded `game/default.xex` (`scripts/decode_xex.py`) and found the stale inverse-aspect partner globals:
  - `0x8206E73C` (`.rdata`, `16/9 = 1.777778f`): patched by `SyncGuestAspectRatio` to `aspect`.
  - `0x8203B0BC` (`.rdata`, `9/16 = 0.562500f`): copied at boot (`0x8290b3ec -> 0x8290b3fc`) into `0x82CDB470` (`.data`), never updated!
  - `0x82CDB470` (`.data`, live inverse aspect): read at `0x826c7290`, `0x828987a8`, `0x82898c14`, `0x82898f90`, `0x828991f0`, `0x8289cd68`, `0x8289ee24`.
- `[VERIFIED IN CODE]` Added `kInvAspectRatio16x9Addr = 0x8203B0BCu` and `kInvAspectRatioLiveAddr = 0x82CDB470u` in `src/hooks/game_state_model.h` and updated `SyncGuestAspectRatio` in `src/hooks/game_state.cpp` to write `1.0f / aspect` to both in lockstep with `0x8206E73C = aspect`.
- `[UNVERIFIED ON DEVICE]` Inline `LT`, `B`, `X`, and `BACK` prompt icon alignment on loading screens and gameplay prompts pending next device test.

### 12.5 Priority 4 — Bottom-Left Circular Minimap

- `[OBSERVED]` Side-by-side comparison of `m49_minimap.png` (from `Screenrecorder-2026-12-20-22-05-29-857.mp4` at `00:45`) against the real Xbox 360 capture `Gameplay screenshots/image_search_1797264226028.jpg` confirms the circular radar is structurally identical (top-down 3D perspective skyscraper silhouettes, black `+` avenues, blue player arrow, circular border). No code change made.
