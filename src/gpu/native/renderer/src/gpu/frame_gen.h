// gpu/frame_gen.h
// Dual-backend 2X Frame Generation for the native Plume Vulkan renderer:
//   - Primary (Vulkan 1.3 + sync2 + storageImageExtendedFormats): ZeroFG v1.3.0 (kReallyZero)
//   - Fallback (Vulkan 1.1/1.2 or ZeroFG unsupported): Win-FG Native (Model 3, alpha=0.35)
#pragma once

#include <cstdint>
#include <string>

#include <rex/types.h>

namespace plume {
struct RenderCommandList;
struct RenderCommandSemaphore;
struct RenderFramebuffer;
struct RenderTexture;
}  // namespace plume

namespace eot::gpu {

struct VideoState;
struct HostTexture;

enum class FgBackend : uint8_t {
  kNone = 0,
  kZeroFgAuto = 1,
  kZeroFgCompat = 2,
  kWinFg = 3,
};

struct FgPerfStats {
  u64 generated = 0;
  u64 bypassed = 0;
  f64 gpu_ms_total = 0.0;
  u64 gpu_frames = 0;
  const char *backend_name = "off";
};

struct FgFrameResult {
  bool did_generate = false;
  bool did_bypass = false;
  HostTexture *gen_texture = nullptr;
};

/** Called from the UI/main thread whenever game UI mode or Port Options open state changes. */
void FrameGenSetUiState(int ui_mode, bool options_open) noexcept;

/** True when FG is enabled & available and should keep the swapchain in FIFO mode. */
bool FrameGenWantsFifo() noexcept;

/** True ONLY when FG is actively generating frames (gameplay, not bypassed) so base FPS caps at hz/2. */
bool FrameGenIsPacingActive() noexcept;

/** True when FG generated frames in the recent HUD window (so HUD shows displayed 2X FPS). */
bool FrameGenIsCurrentlyGenerating() noexcept;

/** True while either backend has not failed initialization on this device. */
bool FrameGenIsAvailable() noexcept;

/** True when FG has auto-latched off for the session after repeatedly slowing frames. */
bool FrameGenIsLatchedOff() noexcept;

/** Human-readable backend name ("zerofg-auto", "zerofg-compat", "winfg", "none", "off"). */
const char *FrameGenBackendName() noexcept;

/** Returns and resets accumulated FG generated/bypassed counts for the [perf] window. */
FgPerfStats FrameGenTakePerfStats() noexcept;

/** Milliseconds spent inside the previous frame's midpoint sleep (excluded from real FPS check). */
double FrameGenTakeLastMidpointSleepMs() noexcept;

/** Invalidates temporal frame history (swapchain recreate, resize, resume, mode switch). */
void FrameGenResetHistory() noexcept;

/** Tears down FG GPU objects safely (must be called after GPU idle wait). */
void FrameGenShutdown(VideoState &s);

/** Waits any pending real-frame secondary command list for slot `slot`. */
void FrameGenWaitSlotFence(VideoState &s, u32 slot);

/** Waits all pending real-frame secondary command lists (resize/suspend/shutdown). */
void FrameGenWaitAllSlotFences(VideoState &s);

/** Releases FG swapchain-sized render semaphores before swapchain teardown/recreate. */
void FrameGenReleaseSwapchainSync();

/** Drains any in-flight async pair present on the FG present thread (before resize/teardown/bypass). */
void FrameGenFlushPresentThread();

/** Ensures an image index is not currently queued on the FG present thread before reusing its semaphore. */
void FrameGenWaitImageNotInFlight(u32 image_index);

/**
 * Ensures FG is initialized/resized lazily when enabled, captures `front` downscaled to the FG
 * working size (<= 1280x720, aspect-preserving, BEFORE any overlay/UI draws), and runs 2X
 * interpolation when allowed.
 *
 * Must be called with `s.mutex` held and `s.command_list_open == true` (outside any active
 * render pass). If FG is disabled, unavailable, initializing, or bypassed, returns
 * `did_generate=false` so PresentLocked falls through to the normal untouched real-frame path.
 */
FgFrameResult FrameGenProcessFrame(VideoState &s, HostTexture &front, u32 src_srv_index,
                                   u32 lut_srv_index, float fit_w, float fit_h,
                                   const float color_adjust[4], bool fxaa, u32 cur_slot,
                                   double real_work_ms);

/**
 * Records & submits the secondary command list for the REAL `front` frame at full crisp native
 * resolution (with replayed overlay UI), then queues BOTH the generated frame's present and the
 * real frame's present onto the lightweight FG present thread so `submit` never stalls on FIFO.
 * On 60 Hz FIFO displays, FIFO naturally spaces G and R by 1 vblank (zero extra sleep).
 */
bool FrameGenPresentRealAfterMidpoint(VideoState &s, HostTexture &front_tex, u32 front_srv_index,
                                      u32 lut_srv_index, const float color_adjust[4], bool fxaa,
                                      u32 cur_slot, u32 gen_image,
                                      plume::RenderCommandSemaphore *gen_signal_sem, float fit_x,
                                      float fit_y, float fit_w, float fit_h, u32 out_w, u32 out_h,
                                      double real_work_ms, bool *swapchain_failed = nullptr);

}  // namespace eot::gpu
