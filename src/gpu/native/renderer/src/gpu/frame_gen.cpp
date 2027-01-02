// gpu/frame_gen.cpp
#include "gpu/frame_gen.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#if !defined(EOT_D3D12)
#include <plume_vulkan.h>
#include <zerofg/zerofg.h>
#include <framegen.hpp>
#include <vk_dispatch.hpp>
#endif

#include "core/logging.h"
#include "gpu/backend.h"
#include "gpu/device.h"
#include "gpu/draw.h"
#include "gpu/gpu_timing.h"
#include "gpu/imgui_overlay.h"
#include "gpu/resources.h"
#include "gpu/settings.h"

namespace eot::gpu {

void UploadRingFlushSlot(u32 slot);

namespace {

// Must match wos::hooks::GameUiMode::kGameplay (4) without pulling host headers into eot::gpu.
constexpr int kUiModeGameplay = 4;
constexpr u32 kRealHistoryCount = 3;   // >= kNumFrames + 1 so prev is never overwritten in flight
constexpr u32 kFgContextCount = 3;     // ZeroFG frame_context_count & Win-FG kGmSlots
// Cap FG working resolution: on Android mobile GPUs use 960x540 (960x432 on ultrawide, 1.78x fewer
// pixels than 1280x574) so ZeroFG stays fast enough to avoid queue stalls and auto-bypass.
// Real frames are still presented straight from full-res `front` so sharpness is preserved.
#if defined(__ANDROID__)
constexpr u32 kFgMaxWidth = 960;
constexpr u32 kFgMaxHeight = 540;
#else
constexpr u32 kFgMaxWidth = 1280;
constexpr u32 kFgMaxHeight = 720;
#endif
// Low-FPS bypass hysteresis (measured on un-paced real work time, excluding sleep/midpoint waits).
constexpr double kBypassBelowFps = 20.0;
constexpr double kRecoverAboveFps = 26.0;
constexpr u32 kBypassEnterFrames = 12;
constexpr u32 kBypassExitFrames = 20;
constexpr u32 kBypassCooldownLatched = ~0u;  // Latched off for session until user toggles FG off/on.
constexpr float kZeroFgPhase = 0.5f;
constexpr float kWinFgAlpha = 0.35f;   // Snappier 2X responsiveness on Win-FG

std::atomic<int> g_ui_mode{0};
std::atomic<bool> g_options_open{false};
std::atomic<bool> g_history_reset_pending{false};
std::atomic<bool> g_fg_available{true};
std::atomic<bool> g_fg_wants_fifo{false};
std::atomic<bool> g_fg_latched_off{false};
std::atomic<bool> g_fg_pacing_active{false};
std::atomic<bool> g_fg_generating_now{false};
std::atomic<u8> g_backend_kind{static_cast<u8>(FgBackend::kNone)};
std::atomic<u8> g_perf_backend_kind{static_cast<u8>(FgBackend::kNone)};
std::atomic<u64> g_perf_gen{0};
std::atomic<u64> g_perf_bypass{0};
std::atomic<double> g_last_midpoint_sleep_ms{0.0};

const char *BackendToString(FgBackend b) noexcept {
  switch (b) {
    case FgBackend::kZeroFgAuto:
      return "zerofg-auto";
    case FgBackend::kZeroFgCompat:
      return "zerofg-compat";
    case FgBackend::kWinFg:
      return "winfg";
    case FgBackend::kNone:
    default:
      return "none";
  }
}

void ComputeFgTargetSize(u32 src_w, u32 src_h, float fit_w, float fit_h, u32 *out_w, u32 *out_h) {
  const u32 base_w = std::max(64u, std::min(src_w, static_cast<u32>(std::max(64.0f, fit_w))));
  const u32 base_h = std::max(64u, std::min(src_h, static_cast<u32>(std::max(64.0f, fit_h))));
  const double scale_w = static_cast<double>(kFgMaxWidth) / static_cast<double>(base_w);
  const double scale_h = static_cast<double>(kFgMaxHeight) / static_cast<double>(base_h);
  const double scale = std::min(1.0, std::min(scale_w, scale_h));
  u32 w = static_cast<u32>(std::lround(static_cast<double>(base_w) * scale));
  u32 h = static_cast<u32>(std::lround(static_cast<double>(base_h) * scale));
  w = std::max(64u, w & ~1u);
  h = std::max(64u, h & ~1u);
  *out_w = w;
  *out_h = h;
}

#if !defined(EOT_D3D12)
const char *VkFormatShortName(VkFormat fmt) noexcept {
  switch (fmt) {
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
      return "A2B10G10R10";
    case VK_FORMAT_R8G8B8A8_UNORM:
      return "RGBA8";
    case VK_FORMAT_B8G8R8A8_UNORM:
      return "BGRA8";
    default:
      return "OTHER";
  }
}

struct FgState {
  bool init_attempted = false;
  bool ready = false;
  FgBackend backend = FgBackend::kNone;
  bool init_logged = false;
  bool direct_10bit = false;

  u32 fg_width = 0;
  u32 fg_height = 0;
  std::string active_quality = "balanced";
  std::string active_mode_name = "none";
  VkFormat in_format = VK_FORMAT_UNDEFINED;
  VkFormat out_format = VK_FORMAT_UNDEFINED;
  plume::RenderFormat plume_in_format = plume::RenderFormat::R8G8B8A8_UNORM;
  plume::RenderFormat plume_out_format = plume::RenderFormat::R8G8B8A8_UNORM;

  std::unique_ptr<zerofg::Interpolator> zerofg;
  winfg::InstanceDispatch winfg_id{};
  winfg::DeviceDispatch winfg_dd{};
  std::unique_ptr<winfg::FrameGen> winfg;

  // Offscreen real-frame history ring (downscaled to fg_width x fg_height, BEFORE overlay/UI)
  // and per-context generated targets. Triple-buffering gen_tex prevents frame N+1's compute
  // dispatch from racing with frame N's fragment swapchain blit on TBDR GPUs (Mali/Adreno).
  HostTexture real_tex[kRealHistoryCount];
  std::unique_ptr<plume::RenderFramebuffer> real_fb[kRealHistoryCount];
  HostTexture gen_tex[kFgContextCount];
  u32 real_write_idx = 0;
  u32 real_history_count = 0;
  u64 sequence_counter = 1;
  u64 real_sequence[kRealHistoryCount] = {};
  u32 fg_ctx_idx = 0;
  u32 fg_ctx_last_slot[kFgContextCount] = {0, 0, 0};
  bool fg_ctx_used[kFgContextCount] = {false, false, false};

  // Secondary command lists for presenting the full-res real frame after the generated frame.
  std::unique_ptr<plume::RenderCommandList> real_cmd[kNumFrames];
  std::unique_ptr<plume::RenderCommandFence> real_fence[kNumFrames];
  std::unique_ptr<plume::RenderCommandSemaphore> real_acquire_sem[kNumFrames];
  std::vector<std::unique_ptr<plume::RenderCommandSemaphore>> real_render_sem;
  bool real_cmd_submitted[kNumFrames] = {};

  // Low-FPS hysteresis (un-paced real work time) & midpoint pacing state.
  double real_work_ms_ema = 0.0;
  double pre_fg_work_ms = 0.0;
  bool low_fps_bypass = false;
  u32 bypass_below_streak = 0;
  u32 bypass_above_streak = 0;
  u32 fg_active_frames = 0;
  u32 fg_slow_trips = 0;
  u32 bypass_cooldown_frames = 0;
  std::chrono::steady_clock::time_point last_real_present{};

  bool did_last_frame_bypass = false;

  // Lightweight async present thread: keeps both FIFO vkQueuePresentKHR calls (gen + real) off
  // the render thread so frame N+1 overlaps cleanly with frame N's display pacing.
  struct PresentJob {
    plume::RenderSwapChain *swap_chain = nullptr;
    u32 gen_image = 0;
    plume::RenderCommandSemaphore *gen_sem = nullptr;
    u32 real_image = 0;
    plume::RenderCommandSemaphore *real_sem = nullptr;
    u32 hz = 60;
    double real_work_ms = 0.0;
  };
  std::mutex present_mu;
  std::condition_variable present_cv;
  std::thread present_thread;
  bool present_thread_started = false;
  bool present_stop = false;
  bool present_pending = false;
  bool present_busy = false;
  std::atomic<bool> present_any_inflight{false};
  PresentJob present_job{};
  PresentJob active_job{};
  std::atomic<bool> present_failed{false};
};

FgState g_fg;

bool HasOptimalFormatFeatures(VkPhysicalDevice phys, VkFormat fmt, VkFormatFeatureFlags want) {
  VkFormatProperties props{};
  vkGetPhysicalDeviceFormatProperties(phys, fmt, &props);
  return (props.optimalTilingFeatures & want) == want;
}

bool PopulateWinFgDispatch(winfg::InstanceDispatch &id, winfg::DeviceDispatch &dd,
                           VkInstance instance, VkDevice device) {
  if (!vkGetInstanceProcAddr || !vkGetDeviceProcAddr || !instance || !device) {
    return false;
  }
  id = {};
  id.GetInstanceProcAddr = vkGetInstanceProcAddr;
  id.DestroyInstance =
      reinterpret_cast<PFN_vkDestroyInstance>(vkGetInstanceProcAddr(instance, "vkDestroyInstance"));
  id.GetPhysicalDeviceMemoryProperties =
      reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
          vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceMemoryProperties"));
  id.GetPhysicalDeviceQueueFamilyProperties =
      reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
          vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
  id.GetPhysicalDeviceProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
      vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties"));
  id.GetPhysicalDeviceProperties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
      vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties2"));
  if (!id.GetPhysicalDeviceMemoryProperties || !id.GetPhysicalDeviceProperties) {
    return false;
  }

  dd = {};
  dd.GetDeviceProcAddr = vkGetDeviceProcAddr;
  winfg::load(dd.DestroyDevice, vkGetDeviceProcAddr, device, "vkDestroyDevice");
  winfg::load(dd.GetDeviceQueue, vkGetDeviceProcAddr, device, "vkGetDeviceQueue");
  winfg::load(dd.QueueSubmit, vkGetDeviceProcAddr, device, "vkQueueSubmit");
  winfg::load(dd.QueueSubmit2, vkGetDeviceProcAddr, device, "vkQueueSubmit2");
  winfg::load(dd.QueueSubmit2KHR, vkGetDeviceProcAddr, device, "vkQueueSubmit2KHR");
  winfg::load(dd.QueueWaitIdle, vkGetDeviceProcAddr, device, "vkQueueWaitIdle");
  winfg::load(dd.DeviceWaitIdle, vkGetDeviceProcAddr, device, "vkDeviceWaitIdle");
  winfg::load(dd.CreateImage, vkGetDeviceProcAddr, device, "vkCreateImage");
  winfg::load(dd.DestroyImage, vkGetDeviceProcAddr, device, "vkDestroyImage");
  winfg::load(dd.CreateImageView, vkGetDeviceProcAddr, device, "vkCreateImageView");
  winfg::load(dd.DestroyImageView, vkGetDeviceProcAddr, device, "vkDestroyImageView");
  winfg::load(dd.AllocateMemory, vkGetDeviceProcAddr, device, "vkAllocateMemory");
  winfg::load(dd.FreeMemory, vkGetDeviceProcAddr, device, "vkFreeMemory");
  winfg::load(dd.BindImageMemory, vkGetDeviceProcAddr, device, "vkBindImageMemory");
  winfg::load(dd.GetImageMemoryRequirements, vkGetDeviceProcAddr, device,
              "vkGetImageMemoryRequirements");
  winfg::load(dd.CreateBuffer, vkGetDeviceProcAddr, device, "vkCreateBuffer");
  winfg::load(dd.DestroyBuffer, vkGetDeviceProcAddr, device, "vkDestroyBuffer");
  winfg::load(dd.GetBufferMemoryRequirements, vkGetDeviceProcAddr, device,
              "vkGetBufferMemoryRequirements");
  winfg::load(dd.BindBufferMemory, vkGetDeviceProcAddr, device, "vkBindBufferMemory");
  winfg::load(dd.MapMemory, vkGetDeviceProcAddr, device, "vkMapMemory");
  winfg::load(dd.UnmapMemory, vkGetDeviceProcAddr, device, "vkUnmapMemory");
  winfg::load(dd.CreateSampler, vkGetDeviceProcAddr, device, "vkCreateSampler");
  winfg::load(dd.DestroySampler, vkGetDeviceProcAddr, device, "vkDestroySampler");
  winfg::load(dd.CreateShaderModule, vkGetDeviceProcAddr, device, "vkCreateShaderModule");
  winfg::load(dd.DestroyShaderModule, vkGetDeviceProcAddr, device, "vkDestroyShaderModule");
  winfg::load(dd.CreateDescriptorSetLayout, vkGetDeviceProcAddr, device,
              "vkCreateDescriptorSetLayout");
  winfg::load(dd.DestroyDescriptorSetLayout, vkGetDeviceProcAddr, device,
              "vkDestroyDescriptorSetLayout");
  winfg::load(dd.CreatePipelineLayout, vkGetDeviceProcAddr, device, "vkCreatePipelineLayout");
  winfg::load(dd.DestroyPipelineLayout, vkGetDeviceProcAddr, device, "vkDestroyPipelineLayout");
  winfg::load(dd.CreateComputePipelines, vkGetDeviceProcAddr, device, "vkCreateComputePipelines");
  winfg::load(dd.DestroyPipeline, vkGetDeviceProcAddr, device, "vkDestroyPipeline");
  winfg::load(dd.CreateDescriptorPool, vkGetDeviceProcAddr, device, "vkCreateDescriptorPool");
  winfg::load(dd.DestroyDescriptorPool, vkGetDeviceProcAddr, device, "vkDestroyDescriptorPool");
  winfg::load(dd.ResetDescriptorPool, vkGetDeviceProcAddr, device, "vkResetDescriptorPool");
  winfg::load(dd.AllocateDescriptorSets, vkGetDeviceProcAddr, device, "vkAllocateDescriptorSets");
  winfg::load(dd.UpdateDescriptorSets, vkGetDeviceProcAddr, device, "vkUpdateDescriptorSets");
  winfg::load(dd.CreateCommandPool, vkGetDeviceProcAddr, device, "vkCreateCommandPool");
  winfg::load(dd.DestroyCommandPool, vkGetDeviceProcAddr, device, "vkDestroyCommandPool");
  winfg::load(dd.AllocateCommandBuffers, vkGetDeviceProcAddr, device, "vkAllocateCommandBuffers");
  winfg::load(dd.FreeCommandBuffers, vkGetDeviceProcAddr, device, "vkFreeCommandBuffers");
  winfg::load(dd.BeginCommandBuffer, vkGetDeviceProcAddr, device, "vkBeginCommandBuffer");
  winfg::load(dd.EndCommandBuffer, vkGetDeviceProcAddr, device, "vkEndCommandBuffer");
  winfg::load(dd.CmdBindPipeline, vkGetDeviceProcAddr, device, "vkCmdBindPipeline");
  winfg::load(dd.CmdBindDescriptorSets, vkGetDeviceProcAddr, device, "vkCmdBindDescriptorSets");
  winfg::load(dd.CmdDispatch, vkGetDeviceProcAddr, device, "vkCmdDispatch");
  winfg::load(dd.CmdPipelineBarrier, vkGetDeviceProcAddr, device, "vkCmdPipelineBarrier");
  winfg::load(dd.CmdCopyImage, vkGetDeviceProcAddr, device, "vkCmdCopyImage");
  winfg::load(dd.CmdBlitImage, vkGetDeviceProcAddr, device, "vkCmdBlitImage");
  winfg::load(dd.CmdClearColorImage, vkGetDeviceProcAddr, device, "vkCmdClearColorImage");

  return dd.DeviceWaitIdle && dd.CreateImage && dd.DestroyImage && dd.CreateImageView &&
         dd.DestroyImageView && dd.AllocateMemory && dd.FreeMemory && dd.BindImageMemory &&
         dd.GetImageMemoryRequirements && dd.CreateBuffer && dd.DestroyBuffer &&
         dd.GetBufferMemoryRequirements && dd.BindBufferMemory && dd.MapMemory && dd.UnmapMemory &&
         dd.CreateSampler && dd.DestroySampler && dd.CreateShaderModule && dd.DestroyShaderModule &&
         dd.CreateDescriptorSetLayout && dd.DestroyDescriptorSetLayout &&
         dd.CreatePipelineLayout && dd.DestroyPipelineLayout && dd.CreateComputePipelines &&
         dd.DestroyPipeline && dd.CreateDescriptorPool && dd.DestroyDescriptorPool &&
         dd.AllocateDescriptorSets && dd.UpdateDescriptorSets && dd.CmdBindPipeline &&
         dd.CmdBindDescriptorSets && dd.CmdDispatch && dd.CmdPipelineBarrier && dd.CmdCopyImage &&
         dd.CmdClearColorImage;
}

void DestroyWorkingImages(VideoState &s) {
  for (u32 i = 0; i < kRealHistoryCount; ++i) {
    g_fg.real_fb[i].reset();
    DestroyHostTexture(s, g_fg.real_tex[i]);
    g_fg.real_sequence[i] = 0;
  }
  for (u32 i = 0; i < kFgContextCount; ++i) {
    DestroyHostTexture(s, g_fg.gen_tex[i]);
  }
  g_fg.real_write_idx = 0;
  g_fg.real_history_count = 0;
}

bool CreateWorkingImages(VideoState &s, u32 width, u32 height) {
  DestroyWorkingImages(s);
  auto make_tex = [&](HostTexture &out, plume::RenderFormat fmt, plume::RenderTextureFlags flags,
                      const char *tag) -> bool {
    plume::RenderTextureDesc desc;
    desc.dimension = plume::RenderTextureDimension::TEXTURE_2D;
    desc.width = width;
    desc.height = height;
    desc.depth = 1;
    desc.mipLevels = 1;
    desc.arraySize = 1;
    desc.format = fmt;
    desc.flags = flags;
    desc.committed = true;
    out.texture = CreateHostTexture(s.device.get(), desc, tag);
    if (!out.texture) {
      return false;
    }
    out.desc = desc;
    out.format = fmt;
    out.viewDimension = plume::RenderTextureViewDimension::TEXTURE_2D;
    out.width = width;
    out.height = height;
    out.depth = 1;
    out.mipLevels = 1;
    out.arraySize = 1;
    out.layout = plume::RenderTextureLayout::UNKNOWN;
    out.renderable = (flags & plume::RenderTextureFlag::RENDER_TARGET) != 0;
    return true;
  };

  for (u32 i = 0; i < kRealHistoryCount; ++i) {
    if (!make_tex(g_fg.real_tex[i], g_fg.plume_in_format,
                  plume::RenderTextureFlag::RENDER_TARGET, "fg-real")) {
      DestroyWorkingImages(s);
      return false;
    }
    const plume::RenderTexture *colors[1] = {g_fg.real_tex[i].texture.get()};
    plume::RenderFramebufferDesc fb_desc(colors, 1);
    fb_desc.discardInitialColor = true;
    g_fg.real_fb[i] = s.device->createFramebuffer(fb_desc);
    if (!g_fg.real_fb[i]) {
      DestroyWorkingImages(s);
      return false;
    }
  }
  // gen_tex supports STORAGE (direct ZeroFG A2B10G10R10 / Win-FG rgba8 write), SAMPLED (upscale
  // blit), and TRANSFER_DST (ZeroFG format-fallback blit when A2B10G10R10 is unavailable).
  const plume::RenderTextureFlags gen_flags =
      plume::RenderTextureFlag::STORAGE | plume::RenderTextureFlag::RENDER_TARGET;
  for (u32 i = 0; i < kFgContextCount; ++i) {
    if (!make_tex(g_fg.gen_tex[i], g_fg.plume_out_format, gen_flags, "fg-gen")) {
      DestroyWorkingImages(s);
      return false;
    }
  }
  for (u32 i = 0; i < kRealHistoryCount; ++i) {
    if (static_cast<plume::VulkanTexture *>(g_fg.real_tex[i].texture.get())->imageView ==
        VK_NULL_HANDLE) {
      DestroyWorkingImages(s);
      return false;
    }
  }
  for (u32 i = 0; i < kFgContextCount; ++i) {
    if (static_cast<plume::VulkanTexture *>(g_fg.gen_tex[i].texture.get())->imageView ==
        VK_NULL_HANDLE) {
      DestroyWorkingImages(s);
      return false;
    }
  }
  // Pre-bind SRVs while GPU is idle so non-bindless Vulkan 1.1 drivers never mutate descriptor
  // sets mid-frame.
  for (u32 i = 0; i < kRealHistoryCount; ++i) {
    if (BindTextureSRVLocked(s, g_fg.real_tex[i]) == kInvalidDescriptorIndex) {
      DestroyWorkingImages(s);
      return false;
    }
  }
  for (u32 i = 0; i < kFgContextCount; ++i) {
    if (BindTextureSRVLocked(s, g_fg.gen_tex[i]) == kInvalidDescriptorIndex) {
      DestroyWorkingImages(s);
      return false;
    }
  }
  return true;
}

bool EnsureSecondarySync(VideoState &s) {
  for (u32 i = 0; i < kNumFrames; ++i) {
    if (!g_fg.real_cmd[i]) {
      g_fg.real_cmd[i] = s.queue->createCommandList();
    }
    if (!g_fg.real_fence[i]) {
      g_fg.real_fence[i] = s.device->createCommandFence();
    }
    if (!g_fg.real_acquire_sem[i]) {
      g_fg.real_acquire_sem[i] = s.device->createCommandSemaphore();
    }
    if (!g_fg.real_cmd[i] || !g_fg.real_fence[i] || !g_fg.real_acquire_sem[i]) {
      return false;
    }
  }
  const u32 swap_count = s.swap_chain ? s.swap_chain->getTextureCount() : 0;
  if (g_fg.real_render_sem.size() != swap_count) {
    g_fg.real_render_sem.clear();
    g_fg.real_render_sem.reserve(swap_count);
    for (u32 i = 0; i < swap_count; ++i) {
      auto sem = s.device->createCommandSemaphore();
      if (!sem) {
        g_fg.real_render_sem.clear();
        return false;
      }
      g_fg.real_render_sem.push_back(std::move(sem));
    }
  }
  return true;
}

zerofg::Capabilities BuildZeroFgCapabilities(const plume::VulkanDevice *vk_dev) {
  zerofg::Capabilities caps;
  caps.effective_api_version = vk_dev->effectiveApiVersion;
  caps.synchronization2_enabled = vk_dev->synchronization2Enabled;
  caps.shader_storage_image_extended_formats_enabled =
      vk_dev->shaderStorageImageExtendedFormatsEnabled;
  caps.shader_float16_enabled = vk_dev->shaderFloat16Enabled;
  caps.maintenance4_enabled = vk_dev->maintenance4Enabled;
  caps.filter_cubic_enabled = vk_dev->filterCubicEnabled;
  caps.subgroup_size = vk_dev->subgroupProperties.subgroupSize;
  caps.subgroup_min_size = vk_dev->subgroupMinSize;
  caps.subgroup_max_size = vk_dev->subgroupMaxSize;
  caps.max_compute_workgroup_subgroups = vk_dev->maxComputeWorkgroupSubgroups;
  caps.subgroup_supported_stages = vk_dev->subgroupProperties.supportedStages;
  caps.subgroup_supported_operations = vk_dev->subgroupProperties.supportedOperations;
  caps.required_subgroup_size_stages = vk_dev->requiredSubgroupSizeStages;
  return caps;
}

bool TryInitZeroFg(plume::VulkanDevice *vk_dev, u32 width, u32 height, zerofg::Backend backend,
                   zerofg::Mode mode, uint32_t zero_options, const char *mode_name,
                   VkFormat in_fmt, VkFormat out_fmt) {
  zerofg::CreateInfo info;
  info.vulkan.instance = vk_dev->renderInterface->instance;
  info.vulkan.physical_device = vk_dev->physicalDevice;
  info.vulkan.device = vk_dev->vk;
  info.vulkan.get_instance_proc_addr = vkGetInstanceProcAddr;
  info.mode = mode;
  info.zero_options = zero_options;
  info.backend = backend;
  info.frame_context_count = kFgContextCount;
  info.capabilities = BuildZeroFgCapabilities(vk_dev);

  zerofg::Status status = zerofg::Status::kSuccess;
  auto interp = zerofg::Interpolator::Create(info, &status);
  if (!interp || status != zerofg::Status::kSuccess) {
    EOT_WARN("[fg] ZeroFG Create({}, {}) failed (status={})",
             backend == zerofg::Backend::kAuto ? "auto" : "compat", mode_name,
             static_cast<int>(status));
    return false;
  }
  status = interp->Resize(width, height, in_fmt, out_fmt);
  if (status != zerofg::Status::kSuccess) {
    EOT_WARN("[fg] ZeroFG Resize({}, {}, {}x{}) failed (status={})",
             backend == zerofg::Backend::kAuto ? "auto" : "compat", mode_name, width, height,
             static_cast<int>(status));
    return false;
  }
  g_fg.zerofg = std::move(interp);
  g_fg.active_mode_name = mode_name;
  g_fg.backend = (backend == zerofg::Backend::kAuto) ? FgBackend::kZeroFgAuto
                                                     : FgBackend::kZeroFgCompat;
  return true;
}

bool TryInitZeroFgForQuality(plume::VulkanDevice *vk_dev, u32 width, u32 height,
                             const std::string &quality, VkFormat in_fmt, VkFormat out_fmt) {
  // Ordered fallback chain so fast-swinging motion gets layered object mattes (kZero / kZeroLight)
  // whenever supported, dropping to kReallyZero only if requested or unsupported.
  struct Attempt {
    zerofg::Mode mode;
    uint32_t opts;
    const char *name;
  };
  Attempt attempts[3];
  int n = 0;
  const std::string gpu_name = vk_dev->getDescription().name;
  const bool is_mali_or_panfrost =
      gpu_name.find("Mali-") != std::string::npos ||
      gpu_name.find("Immortalis-") != std::string::npos ||
      gpu_name.find("Panfrost") != std::string::npos ||
      gpu_name.find("panfrost") != std::string::npos;
  if (quality == "quality") {
    attempts[n++] = {zerofg::Mode::kZero, 0u, "zero"};
    attempts[n++] = {zerofg::Mode::kZero, zerofg::ZeroOption::kZeroLight, "zero-light"};
    attempts[n++] = {zerofg::Mode::kReallyZero, 0u, "really-zero"};
  } else if (quality == "fast" || is_mali_or_panfrost) {
    // Mali/Immortalis (subgroupSize=16, sg64=0) stalled with zero-light (+21-25 ms/frame on
    // Mali-G720 MC7, tripping auto-bypass). Use dense ReallyZero by default on Mali for balanced.
    attempts[n++] = {zerofg::Mode::kReallyZero, 0u, "really-zero"};
    if (is_mali_or_panfrost) {
      attempts[n++] = {zerofg::Mode::kZero, zerofg::ZeroOption::kZeroLight, "zero-light"};
    }
  } else {
    attempts[n++] = {zerofg::Mode::kZero, zerofg::ZeroOption::kZeroLight, "zero-light"};
    attempts[n++] = {zerofg::Mode::kReallyZero, 0u, "really-zero"};
  }
  for (int i = 0; i < n; ++i) {
    if (TryInitZeroFg(vk_dev, width, height, zerofg::Backend::kAuto, attempts[i].mode,
                      attempts[i].opts, attempts[i].name, in_fmt, out_fmt)) {
      return true;
    }
    if (TryInitZeroFg(vk_dev, width, height, zerofg::Backend::kCompat, attempts[i].mode,
                      attempts[i].opts, attempts[i].name, in_fmt, out_fmt)) {
      return true;
    }
  }
  return false;
}

bool TryInitWinFg(plume::VulkanDevice *vk_dev, plume::VulkanCommandQueue *vk_queue, u32 width,
                  u32 height) {
  if (!vk_queue || !vk_queue->queue) {
    return false;
  }
  if (!PopulateWinFgDispatch(g_fg.winfg_id, g_fg.winfg_dd, vk_dev->renderInterface->instance,
                             vk_dev->vk)) {
    EOT_WARN("[fg] Win-FG dispatch load failed");
    return false;
  }
  auto fg = std::make_unique<winfg::FrameGen>();
  winfg::Config cfg;
  cfg.enabled = true;
  cfg.model = 3;       // Fast symmetric optical flow (~2 ms)
  cfg.multiplier = 2;
  cfg.perfPreset = 1;  // Balanced (1/4-res solved flow)
  cfg.gmMode = 0;      // Auto global-motion prewarp
  cfg.frMode = 0;      // Auto TV-L1 flow regularization
  cfg.sanitize();
  fg->configure(cfg);
  if (!fg->init(&g_fg.winfg_dd, &g_fg.winfg_id, vk_dev->physicalDevice, vk_dev->vk,
                vk_queue->familyIndex, vk_queue->queue->vk)) {
    EOT_WARN("[fg] Win-FG init failed");
    return false;
  }
  if (!fg->onResize({width, height}, VK_FORMAT_R8G8B8A8_UNORM, true)) {
    EOT_WARN("[fg] Win-FG onResize({}x{}) failed", width, height);
    fg->destroy();
    return false;
  }
  g_fg.winfg = std::move(fg);
  g_fg.backend = FgBackend::kWinFg;
  return true;
}

void WaitQueueIdleLocked(VideoState &s) {
  if (s.command_list_open) {
    SubmitOpenListLocked(s);
  }
  WaitAllSubmittedFramesLocked(s);
  FrameGenWaitAllSlotFences(s);
  auto *vk_queue = static_cast<plume::VulkanCommandQueue *>(s.queue.get());
  if (vk_queue && vk_queue->queue) {
    const std::scoped_lock queue_lock(*vk_queue->queue->mutex);
    vkQueueWaitIdle(vk_queue->queue->vk);
  }
}

void LogInitOnce(const plume::VulkanDevice *vk_dev) {
  if (g_fg.init_logged) {
    return;
  }
  g_fg.init_logged = true;
  const uint32_t api = vk_dev ? vk_dev->effectiveApiVersion : VK_API_VERSION_1_0;
  const uint32_t sg = vk_dev ? vk_dev->subgroupProperties.subgroupSize : 0;
  const uint32_t sg_min = vk_dev ? vk_dev->subgroupMinSize : 0;
  const uint32_t sg_max = vk_dev ? vk_dev->subgroupMaxSize : 0;
  const uint32_t sg_ops = vk_dev ? vk_dev->subgroupProperties.supportedOperations : 0;
  const bool sg_compute =
      vk_dev && ((vk_dev->subgroupProperties.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT) != 0);
  const bool use_quad =
      (g_fg.backend == FgBackend::kZeroFgAuto) && sg >= 8 && (sg_min == 0 || sg_min >= 8) &&
      ((sg_ops & VK_SUBGROUP_FEATURE_SHUFFLE_BIT) != 0) && sg_compute;
  const bool use_sg64 =
      (g_fg.backend == FgBackend::kZeroFgAuto) && sg >= 64 && (sg_min == 0 || sg_min >= 64) &&
      ((sg_ops & VK_SUBGROUP_FEATURE_ARITHMETIC_BIT) != 0) && sg_compute;
  EOT_INFO("[fg] init backend={} mode={} quality={} vk_api={}.{}.{} size={}x{} formats=in:{},out:{} direct={} "
           "sg={}({}-{}) ops={:#x} quad={} sg64={} f16={}",
           BackendToString(g_fg.backend), g_fg.active_mode_name, g_fg.active_quality,
           VK_API_VERSION_MAJOR(api), VK_API_VERSION_MINOR(api),
           VK_API_VERSION_PATCH(api), g_fg.fg_width, g_fg.fg_height,
           VkFormatShortName(g_fg.in_format), VkFormatShortName(g_fg.out_format),
           g_fg.direct_10bit ? 1 : 0, sg, sg_min, sg_max, sg_ops, use_quad ? 1 : 0,
           use_sg64 ? 1 : 0, (vk_dev && vk_dev->shaderFloat16Enabled) ? 1 : 0);
}

bool InitializeOrResizeLocked(VideoState &s, u32 width, u32 height) {
  auto *vk_dev = static_cast<plume::VulkanDevice *>(s.device.get());
  auto *vk_queue = static_cast<plume::VulkanCommandQueue *>(s.queue.get());
  if (!vk_dev || !vk_queue) {
    return false;
  }
  width = std::max(64u, width & ~1u);
  height = std::max(64u, height & ~1u);

  const std::string want_quality = Settings::FrameGenQuality();
  if (g_fg.ready && g_fg.fg_width == width && g_fg.fg_height == height &&
      (g_fg.backend == FgBackend::kWinFg || g_fg.active_quality == want_quality)) {
    return EnsureSecondarySync(s);
  }

  // Always resize/recreate outside any active command list or in-flight GPU work.
  WaitQueueIdleLocked(s);

  if (g_fg.ready) {
    const bool quality_changed = (g_fg.backend != FgBackend::kWinFg &&
                                  g_fg.active_quality != want_quality);
    DestroyWorkingImages(s);
    g_fg.fg_width = width;
    g_fg.fg_height = height;
    g_fg.active_quality = want_quality;
    bool ok = false;
    if (g_fg.backend == FgBackend::kZeroFgAuto || g_fg.backend == FgBackend::kZeroFgCompat) {
      if (quality_changed) {
        g_fg.zerofg.reset();
        ok = TryInitZeroFgForQuality(vk_dev, width, height, want_quality, g_fg.in_format,
                                     g_fg.out_format);
      } else {
        zerofg::Status st = g_fg.zerofg->Resize(width, height, g_fg.in_format, g_fg.out_format);
        if (st != zerofg::Status::kSuccess && g_fg.backend == FgBackend::kZeroFgAuto) {
          g_fg.zerofg.reset();
          ok = TryInitZeroFgForQuality(vk_dev, width, height, want_quality, g_fg.in_format,
                                       g_fg.out_format);
        } else {
          ok = (st == zerofg::Status::kSuccess);
        }
      }
      if (!ok) {
        g_fg.zerofg.reset();
        g_fg.direct_10bit = false;
        g_fg.in_format = VK_FORMAT_R8G8B8A8_UNORM;
        g_fg.out_format = VK_FORMAT_R8G8B8A8_UNORM;
        g_fg.plume_in_format = plume::RenderFormat::R8G8B8A8_UNORM;
        g_fg.plume_out_format = plume::RenderFormat::R8G8B8A8_UNORM;
        ok = TryInitWinFg(vk_dev, vk_queue, width, height);
      }
    } else if (g_fg.backend == FgBackend::kWinFg && g_fg.winfg) {
      ok = g_fg.winfg->onResize({width, height}, VK_FORMAT_R8G8B8A8_UNORM, true);
      if (ok) {
        g_fg.winfg->resetHistory();
      }
    }
    if (ok && CreateWorkingImages(s, width, height) && EnsureSecondarySync(s)) {
      g_backend_kind.store(static_cast<u8>(g_fg.backend), std::memory_order_release);
      EOT_INFO("[fg] resized backend={} size={}x{} direct={}", BackendToString(g_fg.backend), width,
               height, g_fg.direct_10bit ? 1 : 0);
      BeginCommandList(s);
      return true;
    }
    g_fg.ready = false;
    g_fg.backend = FgBackend::kNone;
    g_fg_available.store(false, std::memory_order_release);
    g_fg_wants_fifo.store(false, std::memory_order_release);
    g_fg_pacing_active.store(false, std::memory_order_release);
    g_backend_kind.store(static_cast<u8>(FgBackend::kNone), std::memory_order_release);
    BeginCommandList(s);
    return false;
  }

  if (g_fg.init_attempted) {
    BeginCommandList(s);
    return false;
  }
  g_fg.init_attempted = true;
  g_fg.fg_width = width;
  g_fg.fg_height = height;

  const bool zfg_eligible = vk_dev->effectiveApiVersion >= VK_API_VERSION_1_3 &&
                            vk_dev->synchronization2Enabled &&
                            vk_dev->shaderStorageImageExtendedFormatsEnabled;
  bool ok = false;
  if (zfg_eligible) {
    // Prefer A2B10G10R10_UNORM_PACK32 (still 32 bpp) so ZeroFG writes output directly with zero
    // fallback_output_ copy, zero vkCmdBlitImage, and zero extra barriers.
    const VkFormatFeatureFlags want_10 = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                                         VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                         VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                                         VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
                                         VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                                         VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    const bool use_a2b10 = HasOptimalFormatFeatures(
        vk_dev->physicalDevice, VK_FORMAT_A2B10G10R10_UNORM_PACK32, want_10);
    g_fg.direct_10bit = use_a2b10;
    g_fg.in_format = use_a2b10 ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_R8G8B8A8_UNORM;
    g_fg.out_format = g_fg.in_format;
    g_fg.plume_in_format = use_a2b10 ? plume::RenderFormat::R10G10B10A2_UNORM
                                     : plume::RenderFormat::R8G8B8A8_UNORM;
    g_fg.plume_out_format = g_fg.plume_in_format;

    g_fg.active_quality = want_quality;
    ok = TryInitZeroFgForQuality(vk_dev, width, height, want_quality, g_fg.in_format,
                                 g_fg.out_format);
    if (!ok && use_a2b10) {
      // Retry ZeroFG once with RGBA8 fallback before dropping to Win-FG.
      g_fg.direct_10bit = false;
      g_fg.in_format = VK_FORMAT_R8G8B8A8_UNORM;
      g_fg.out_format = VK_FORMAT_R8G8B8A8_UNORM;
      g_fg.plume_in_format = plume::RenderFormat::R8G8B8A8_UNORM;
      g_fg.plume_out_format = plume::RenderFormat::R8G8B8A8_UNORM;
      ok = TryInitZeroFgForQuality(vk_dev, width, height, want_quality, g_fg.in_format,
                                   g_fg.out_format);
    }
  }

  if (!ok) {
    // Win-FG's wfg_synth.comp writes layout(rgba8), so input/output use R8G8B8A8_UNORM.
    g_fg.direct_10bit = false;
    g_fg.in_format = VK_FORMAT_R8G8B8A8_UNORM;
    g_fg.out_format = VK_FORMAT_R8G8B8A8_UNORM;
    g_fg.plume_in_format = plume::RenderFormat::R8G8B8A8_UNORM;
    g_fg.plume_out_format = plume::RenderFormat::R8G8B8A8_UNORM;
    ok = TryInitWinFg(vk_dev, vk_queue, width, height);
  }

  if (ok && CreateWorkingImages(s, width, height) && EnsureSecondarySync(s)) {
    g_fg.ready = true;
    g_backend_kind.store(static_cast<u8>(g_fg.backend), std::memory_order_release);
    g_fg_available.store(true, std::memory_order_release);
    LogInitOnce(vk_dev);
    BeginCommandList(s);
    return true;
  }

  if (g_fg.winfg) {
    g_fg.winfg->destroy();
    g_fg.winfg.reset();
  }
  g_fg.zerofg.reset();
  DestroyWorkingImages(s);
  g_fg.ready = false;
  g_fg.direct_10bit = false;
  g_fg.backend = FgBackend::kNone;
  g_backend_kind.store(static_cast<u8>(FgBackend::kNone), std::memory_order_release);
  g_fg_available.store(false, std::memory_order_release);
  g_fg_wants_fifo.store(false, std::memory_order_release);
  g_fg_latched_off.store(false, std::memory_order_release);
  g_fg_pacing_active.store(false, std::memory_order_release);
  LogInitOnce(vk_dev);
  BeginCommandList(s);
  return false;
}

void FlushResetIfPending() {
  if (!g_history_reset_pending.exchange(false, std::memory_order_acq_rel)) {
    return;
  }
  g_fg.real_history_count = 0;
  for (u32 i = 0; i < kRealHistoryCount; ++i) {
    g_fg.real_sequence[i] = 0;
  }
  g_fg.last_real_present = {};
  g_fg.bypass_below_streak = 0;
  g_fg.bypass_above_streak = 0;
  // Intentionally preserve pre_fg_work_ms, fg_slow_trips, and bypass_cooldown_frames across
  // UI/cutscene resets so slow GPUs never re-enter a 2-second ON/OFF oscillation loop.
  if (g_fg.winfg) {
    g_fg.winfg->resetHistory();
  }
}

void SleepUntilMidpoint(std::chrono::steady_clock::time_point when) {
  using clock = std::chrono::steady_clock;
  constexpr auto kSpinTail = std::chrono::microseconds(400);
  const auto now = clock::now();
  if (when <= now) {
    return;
  }
  if (when - now > kSpinTail) {
    std::this_thread::sleep_until(when - kSpinTail);
  }
  while (clock::now() < when) {
    std::this_thread::yield();
  }
}
#endif

}  // namespace

void FrameGenSetUiState(int ui_mode, bool options_open) noexcept {
  const int prev_mode = g_ui_mode.exchange(ui_mode, std::memory_order_acq_rel);
  const bool prev_opt = g_options_open.exchange(options_open, std::memory_order_acq_rel);
  if (prev_mode != ui_mode || prev_opt != options_open) {
    g_history_reset_pending.store(true, std::memory_order_release);
  }
}

bool FrameGenWantsFifo() noexcept {
  return Settings::FrameGenEnabled() && g_fg_available.load(std::memory_order_acquire) &&
         g_fg_wants_fifo.load(std::memory_order_acquire);
}

bool FrameGenIsPacingActive() noexcept {
  return Settings::FrameGenEnabled() && g_fg_available.load(std::memory_order_acquire) &&
         g_fg_pacing_active.load(std::memory_order_acquire);
}

bool FrameGenIsCurrentlyGenerating() noexcept {
  return Settings::FrameGenEnabled() && g_fg_available.load(std::memory_order_acquire) &&
         g_fg_generating_now.load(std::memory_order_acquire);
}

bool FrameGenIsAvailable() noexcept {
  return g_fg_available.load(std::memory_order_acquire);
}

bool FrameGenIsLatchedOff() noexcept {
  return g_fg_latched_off.load(std::memory_order_acquire);
}

const char *FrameGenBackendName() noexcept {
  if (!Settings::FrameGenEnabled()) {
    return "off";
  }
  return BackendToString(static_cast<FgBackend>(g_backend_kind.load(std::memory_order_acquire)));
}

FgPerfStats FrameGenTakePerfStats() noexcept {
  FgPerfStats out;
  out.generated = g_perf_gen.exchange(0, std::memory_order_acq_rel);
  out.bypassed = g_perf_bypass.exchange(0, std::memory_order_acq_rel);
  const FgBackend last_b =
      static_cast<FgBackend>(g_perf_backend_kind.load(std::memory_order_acquire));
  out.backend_name = (last_b != FgBackend::kNone) ? BackendToString(last_b) : FrameGenBackendName();
  return out;
}

double FrameGenTakeLastMidpointSleepMs() noexcept {
  return g_last_midpoint_sleep_ms.exchange(0.0, std::memory_order_acq_rel);
}

void FrameGenResetHistory() noexcept {
  // WoS port: a swap-chain rebuild flushes the present thread first, so any queued async
  // present failure belonged to the retired chain and must not poison the new one.
  g_fg.present_failed.store(false, std::memory_order_release);
  g_history_reset_pending.store(true, std::memory_order_release);
}

void FrameGenWaitSlotFence(VideoState &s, u32 slot) {
#if !defined(EOT_D3D12)
  if (slot >= kNumFrames || !g_fg.real_cmd_submitted[slot] || !s.queue ||
      !g_fg.real_fence[slot]) {
    return;
  }
  s.queue->waitForCommandFence(g_fg.real_fence[slot].get());
  g_fg.real_cmd_submitted[slot] = false;
#else
  (void)s;
  (void)slot;
#endif
}

void EnsurePresentThreadLocked() {
#if !defined(EOT_D3D12)
  if (g_fg.present_thread_started) {
    return;
  }
  g_fg.present_stop = false;
  g_fg.present_thread_started = true;
  g_fg.present_thread = std::thread([]() {
    for (;;) {
      FgState::PresentJob job;
      {
        std::unique_lock<std::mutex> lock(g_fg.present_mu);
        g_fg.present_cv.wait(lock, []() { return g_fg.present_stop || g_fg.present_pending; });
        if (g_fg.present_stop && !g_fg.present_pending) {
          break;
        }
        job = g_fg.present_job;
        g_fg.active_job = job;
        g_fg.present_pending = false;
        g_fg.present_busy = true;
      }

      bool ok = true;
      if (job.swap_chain && job.gen_sem) {
        plume::RenderCommandSemaphore *gsem = job.gen_sem;
        ok = job.swap_chain->present(job.gen_image, &gsem, 1);
      }
      // On 60 Hz FIFO panels, FIFO spaces consecutive vkQueuePresentKHR calls by 1 vblank
      // (16.67 ms), so sleeping here would double-pace. Only sleep on >65 Hz panels.
      if (ok && job.hz > 65u) {
        const auto sleep_t0 = std::chrono::steady_clock::now();
        const double base_period_ms =
            std::clamp(job.real_work_ms > 1.0 ? job.real_work_ms : 16.67,
                       1000.0 / static_cast<double>(job.hz / 2u), 50.0);
        const double target_gap_ms = std::max(0.0, base_period_ms * 0.5 - 1.5);
        if (target_gap_ms > 0.5) {
          SleepUntilMidpoint(
              sleep_t0 + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                             std::chrono::duration<double, std::milli>(target_gap_ms)));
          const double slept_ms =
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sleep_t0)
                  .count();
          g_last_midpoint_sleep_ms.store(slept_ms, std::memory_order_release);
        }
      }
      if (ok && job.swap_chain && job.real_sem) {
        plume::RenderCommandSemaphore *rsem = job.real_sem;
        ok = job.swap_chain->present(job.real_image, &rsem, 1);
      }
      if (!ok) {
        const u32 res = job.swap_chain ? job.swap_chain->getLastPresentResult() : 0u;
        EOT_WARN("[fg] async present failed ({:#010x}); requesting swap-chain recovery", res);
        g_fg.present_failed.store(true, std::memory_order_release);
      }

      {
        std::lock_guard<std::mutex> lock(g_fg.present_mu);
        g_fg.present_busy = false;
        if (!g_fg.present_pending) {
          g_fg.present_any_inflight.store(false, std::memory_order_release);
        }
      }
      g_fg.present_cv.notify_all();
    }
  });
#endif
}

void FrameGenFlushPresentThread() {
#if !defined(EOT_D3D12)
  if (!g_fg.present_any_inflight.load(std::memory_order_acquire)) {
    return;
  }
  std::unique_lock<std::mutex> lock(g_fg.present_mu);
  g_fg.present_cv.wait(lock, []() { return !g_fg.present_pending && !g_fg.present_busy; });
#endif
}

void FrameGenWaitImageNotInFlight(u32 image_index) {
#if !defined(EOT_D3D12)
  if (!g_fg.present_any_inflight.load(std::memory_order_acquire)) {
    return;
  }
  std::unique_lock<std::mutex> lock(g_fg.present_mu);
  g_fg.present_cv.wait(lock, [image_index]() {
    if (g_fg.present_pending &&
        (g_fg.present_job.gen_image == image_index || g_fg.present_job.real_image == image_index)) {
      return false;
    }
    if (g_fg.present_busy &&
        (g_fg.active_job.gen_image == image_index || g_fg.active_job.real_image == image_index)) {
      return false;
    }
    return true;
  });
#else
  (void)image_index;
#endif
}

void FrameGenWaitAllSlotFences(VideoState &s) {
  FrameGenFlushPresentThread();
  for (u32 i = 0; i < kNumFrames; ++i) {
    FrameGenWaitSlotFence(s, i);
  }
}

void FrameGenReleaseSwapchainSync() {
#if !defined(EOT_D3D12)
  FrameGenFlushPresentThread();
  g_fg.real_render_sem.clear();
#endif
}

void FrameGenShutdown(VideoState &s) {
#if !defined(EOT_D3D12)
  FrameGenFlushPresentThread();
  {
    std::lock_guard<std::mutex> lock(g_fg.present_mu);
    if (g_fg.present_thread_started) {
      g_fg.present_stop = true;
    }
  }
  g_fg.present_cv.notify_all();
  if (g_fg.present_thread.joinable()) {
    g_fg.present_thread.join();
  }
  g_fg.present_thread_started = false;
  g_fg.present_stop = false;
  g_fg.present_failed.store(false, std::memory_order_release);
  FrameGenWaitAllSlotFences(s);
  g_fg.zerofg.reset();
  if (g_fg.winfg) {
    g_fg.winfg->destroy();
    g_fg.winfg.reset();
  }
  DestroyWorkingImages(s);
  g_fg.real_render_sem.clear();
  for (u32 i = 0; i < kNumFrames; ++i) {
    g_fg.real_acquire_sem[i].reset();
    g_fg.real_fence[i].reset();
    g_fg.real_cmd[i].reset();
    g_fg.real_cmd_submitted[i] = false;
  }
  g_fg.ready = false;
  g_fg.direct_10bit = false;
  g_fg.init_attempted = false;
  g_fg.init_logged = false;
  g_fg.backend = FgBackend::kNone;
  g_fg.real_work_ms_ema = 0.0;
  g_fg.pre_fg_work_ms = 0.0;
  g_fg.low_fps_bypass = false;
  g_fg.bypass_below_streak = 0;
  g_fg.bypass_above_streak = 0;
  g_fg.fg_active_frames = 0;
  g_fg.fg_slow_trips = 0;
  g_fg.bypass_cooldown_frames = 0;
  g_fg_wants_fifo.store(false, std::memory_order_release);
  g_fg_latched_off.store(false, std::memory_order_release);
  g_fg_pacing_active.store(false, std::memory_order_release);
  g_fg_generating_now.store(false, std::memory_order_release);
  g_backend_kind.store(static_cast<u8>(FgBackend::kNone), std::memory_order_release);
#else
  (void)s;
#endif
}

FgFrameResult FrameGenProcessFrame(VideoState &s, HostTexture &front, u32 src_srv_index,
                                   u32 lut_srv_index, float fit_w, float fit_h,
                                   const float color_adjust[4], bool fxaa, u32 cur_slot,
                                   double real_work_ms) {
  FgFrameResult res;
#if defined(EOT_D3D12)
  (void)s;
  (void)front;
  (void)src_srv_index;
  (void)lut_srv_index;
  (void)fit_w;
  (void)fit_h;
  (void)color_adjust;
  (void)fxaa;
  (void)cur_slot;
  (void)real_work_ms;
  return res;
#else
  const bool want_fg = Settings::FrameGenEnabled();
  if (!want_fg) {
    g_fg_wants_fifo.store(false, std::memory_order_release);
    g_fg_pacing_active.store(false, std::memory_order_release);
    g_fg_generating_now.store(false, std::memory_order_release);
    if (g_fg.ready) {
      // User toggled FG OFF live: tear down cleanly so OFF holds zero extra memory.
      WaitQueueIdleLocked(s);
      FrameGenShutdown(s);
      BeginCommandList(s);
    }
    return res;
  }

  const int ui_mode = g_ui_mode.load(std::memory_order_acquire);
  const bool options_open = g_options_open.load(std::memory_order_acquire);
  const bool ui_bypass = (ui_mode != kUiModeGameplay) || options_open;

  // Compute aspect-preserving FG working resolution capped inside 1280x720.
  u32 target_w = 0, target_h = 0;
  ComputeFgTargetSize(front.width, front.height, fit_w, fit_h, &target_w, &target_h);
  if (!InitializeOrResizeLocked(s, target_w, target_h)) {
    g_fg_wants_fifo.store(false, std::memory_order_release);
    g_fg_pacing_active.store(false, std::memory_order_release);
    res.did_bypass = true;
    g_perf_bypass.fetch_add(1, std::memory_order_relaxed);
    return res;
  }
  // If FG has permanently latched off for this session due to repeated slowdowns on this GPU,
  // release FIFO pacing so the player returns smoothly to MAILBOX/uncapped presentation.
  const bool fg_latched_off = (g_fg.low_fps_bypass &&
                               g_fg.bypass_cooldown_frames == kBypassCooldownLatched);
  g_fg_latched_off.store(fg_latched_off, std::memory_order_release);
  g_fg_wants_fifo.store(!fg_latched_off, std::memory_order_release);
  g_perf_backend_kind.store(static_cast<u8>(g_fg.backend), std::memory_order_release);
  FlushResetIfPending();

  // Track smoothed UN-PACED real gameplay frame time with wide hysteresis so single hitches
  // never cause bypass/FIFO oscillation.
  if (!ui_bypass && real_work_ms > 2.0 && real_work_ms < 250.0) {
    g_fg.real_work_ms_ema = (g_fg.real_work_ms_ema <= 0.0)
                                ? real_work_ms
                                : (g_fg.real_work_ms_ema * 0.90 + real_work_ms * 0.10);
    const double fps = 1000.0 / g_fg.real_work_ms_ema;
    if (!g_fg.low_fps_bypass) {
      ++g_fg.fg_active_frames;
      if (fps < kBypassBelowFps) {
        if (++g_fg.bypass_below_streak >= kBypassEnterFrames) {
          g_fg.low_fps_bypass = true;
          g_fg.bypass_below_streak = 0;
          g_fg.bypass_above_streak = 0;
          const bool slowed_vs_base =
              (g_fg.pre_fg_work_ms > 0.0 && g_fg.real_work_ms_ema > g_fg.pre_fg_work_ms + 8.0);
          const bool slow_on_entry =
              (g_fg.fg_active_frames >= 45u && g_fg.fg_active_frames <= 300u &&
               g_fg.real_work_ms_ema > 45.0);
          if (slowed_vs_base || slow_on_entry) {
            g_fg.fg_slow_trips = std::min(g_fg.fg_slow_trips + 1u, 3u);
            if (g_fg.fg_slow_trips >= 3u) {
              g_fg.bypass_cooldown_frames = kBypassCooldownLatched;
              g_fg_latched_off.store(true, std::memory_order_release);
              g_fg_wants_fifo.store(false, std::memory_order_release);
              EOT_WARN("[fg] latched OFF for session: FG repeatedly slowed frames ({:.1f} ms -> "
                       "{:.1f} ms on this GPU/driver); toggle Frame Gen off/on to retry",
                       g_fg.pre_fg_work_ms, g_fg.real_work_ms_ema);
            } else {
              g_fg.bypass_cooldown_frames = g_fg.fg_slow_trips == 1u ? 600u : 1800u;
              EOT_WARN("[fg] auto-bypass cooldown {} frames (trip {}/3): FG slowed frames ({:.1f} ms "
                       "-> {:.1f} ms on this GPU/driver)",
                       g_fg.bypass_cooldown_frames, g_fg.fg_slow_trips, g_fg.pre_fg_work_ms,
                       g_fg.real_work_ms_ema);
            }
          } else {
            EOT_INFO("[fg] low-FPS bypass ON (real {:.1f} fps, unpaced {:.1f} ms)", fps,
                     g_fg.real_work_ms_ema);
          }
        }
      } else {
        g_fg.bypass_below_streak = 0;
      }
    } else {
      // Continuously update the non-FG gameplay baseline while bypassed.
      g_fg.pre_fg_work_ms = (g_fg.pre_fg_work_ms <= 0.0)
                                ? real_work_ms
                                : (g_fg.pre_fg_work_ms * 0.90 + real_work_ms * 0.10);
      if (g_fg.bypass_cooldown_frames == kBypassCooldownLatched) {
        g_fg.bypass_above_streak = 0;
      } else if (g_fg.bypass_cooldown_frames > 0u) {
        --g_fg.bypass_cooldown_frames;
        g_fg.bypass_above_streak = 0;
      } else if (fps >= kRecoverAboveFps) {
        if (++g_fg.bypass_above_streak >= kBypassExitFrames) {
          g_fg.low_fps_bypass = false;
          g_fg.bypass_below_streak = 0;
          g_fg.bypass_above_streak = 0;
          g_fg.pre_fg_work_ms = g_fg.real_work_ms_ema;
          g_fg.fg_active_frames = 0;
          EOT_INFO("[fg] low-FPS bypass OFF (real {:.1f} fps, unpaced {:.1f} ms)", fps,
                   g_fg.real_work_ms_ema);
        }
      } else {
        g_fg.bypass_above_streak = 0;
      }
    }
  }

  if (ui_bypass || g_fg.low_fps_bypass) {
    // Only pace base FPS to hz/2 while actively generating frames (never throttle menus or
    // bypassed low-FPS gameplay!).
    g_fg_pacing_active.store(false, std::memory_order_release);
    g_fg_generating_now.store(false, std::memory_order_release);
    if (!g_fg.did_last_frame_bypass) {
      g_fg.real_history_count = 0;
      if (g_fg.winfg) {
        g_fg.winfg->resetHistory();
      }
      g_fg.did_last_frame_bypass = true;
    }
    res.did_bypass = true;
    g_perf_bypass.fetch_add(1, std::memory_order_relaxed);
    return res;
  }
  g_fg_pacing_active.store(true, std::memory_order_release);
  g_fg.did_last_frame_bypass = false;

  if (!s.command_list_open || !s.command_list) {
    res.did_bypass = true;
    g_perf_bypass.fetch_add(1, std::memory_order_relaxed);
    return res;
  }

  auto *cmd = s.command_list;
  const u32 curr_idx = g_fg.real_write_idx;
  const u32 prev_idx = (curr_idx + kRealHistoryCount - 1) % kRealHistoryCount;
  HostTexture &curr_tex = g_fg.real_tex[curr_idx];
  HostTexture &prev_tex = g_fg.real_tex[prev_idx];

  // Attribute the ENTIRE Frame Gen pass (downscale/tonemap blit + barrier + ZeroFG/Win-FG)
  // to kGpuCatFrameGen instead of hiding downscale cost inside the preceding full 8+z@1x pass.
  GpuTimingMark(s, cmd, kGpuCatFrameGen);
  GpuTimingDiagMark(s, cmd, "framegen");

  // 1) Downscale & tone-map the real frame into curr_tex (<= 1280x720, NO UI/touch overlay!).
  TransitionLocked(s, curr_tex, plume::RenderTextureLayout::COLOR_WRITE);
  cmd->setFramebuffer(g_fg.real_fb[curr_idx].get());
  s.bound_framebuffer = nullptr;
  const plume::RenderViewport vp(0.0f, 0.0f, static_cast<float>(g_fg.fg_width),
                                 static_cast<float>(g_fg.fg_height), 0.0f, 1.0f);
  const plume::RenderRect sc(0, 0, static_cast<i32>(g_fg.fg_width),
                             static_cast<i32>(g_fg.fg_height));
  cmd->setScissors(&sc, 1);
  cmd->setViewports(&vp, 1);
  CopyPushConstants pc;
  pc.resourceDescriptorIndex = src_srv_index;
  pc.resourceDescriptorIndex2 = lut_srv_index != kInvalidDescriptorIndex ? lut_srv_index : 0u;
  pc.param0 = 1.0f;
  SelectPresentBlitMode(front.width, front.height, static_cast<float>(g_fg.fg_width),
                        static_cast<float>(g_fg.fg_height), pc.extra);
  pc.extra[3] = fxaa ? 1.0f : 0.0f;
  pc.colorAdjust[0] = color_adjust[0];
  pc.colorAdjust[1] = color_adjust[1];
  pc.colorAdjust[2] = color_adjust[2];
  pc.colorAdjust[3] = color_adjust[3];
  pc.param1 = lut_srv_index != kInvalidDescriptorIndex ? 2.0f : 1.0f;
  pc.rect[0] = 0.0f;
  pc.rect[1] = 0.0f;
  pc.rect[2] = 1.0f;
  pc.rect[3] = 1.0f;
  const bool use_fast_blit =
      pc.extra[0] == 0.0f && pc.extra[3] == 0.0f && pc.colorAdjust[3] == 0.0f;
  plume::RenderPipeline *pso = use_fast_blit ? GetFastBlitPipeline(s, g_fg.plume_in_format)
                                             : GetBlitPipeline(s, g_fg.plume_in_format);
  if (!pso) {
    res.did_bypass = true;
    g_perf_bypass.fetch_add(1, std::memory_order_relaxed);
    return res;
  }
  cmd->setPipeline(pso);
  s.bound_pipeline = nullptr;
  cmd->discardOnNextPass();
  cmd->setGraphicsPushConstants(kCopyPushConstantRangeIndex, &pc, kCopyPushConstantByteOffset,
                                sizeof(pc));
  cmd->drawInstanced(3, 1, 0, 0);
  TransitionLocked(s, curr_tex, plume::RenderTextureLayout::SHADER_READ);

  g_fg.real_sequence[curr_idx] = g_fg.sequence_counter++;
  g_fg.real_write_idx = (curr_idx + 1) % kRealHistoryCount;
  if (g_fg.real_history_count < 2) {
    g_fg.real_history_count++;
    res.did_bypass = true;
    g_perf_bypass.fetch_add(1, std::memory_order_relaxed);
    return res;
  }

  // 2) Ensure the chosen FG context / Win-FG gmSlot fence has completed before reusing it.
  const u32 ctx_idx = g_fg.fg_ctx_idx;
  g_fg.fg_ctx_idx = (ctx_idx + 1) % kFgContextCount;
  if (g_fg.fg_ctx_used[ctx_idx]) {
    const u32 prev_slot = g_fg.fg_ctx_last_slot[ctx_idx];
    if (prev_slot != cur_slot && s.command_list_submitted[prev_slot] && s.fences[prev_slot]) {
      s.queue->waitForCommandFence(s.fences[prev_slot].get());
      GpuTimingCollect(s, prev_slot);
      s.command_list_submitted[prev_slot] = false;
    }
  }
  g_fg.fg_ctx_used[ctx_idx] = true;
  g_fg.fg_ctx_last_slot[ctx_idx] = cur_slot;

  auto *vk_cmd = static_cast<plume::VulkanCommandList *>(cmd);
  FlushPendingTransitions(s);
  vk_cmd->endActiveRenderPass();

  HostTexture &gen_slot = g_fg.gen_tex[ctx_idx];
  auto *vk_prev = static_cast<plume::VulkanTexture *>(prev_tex.texture.get());
  auto *vk_curr = static_cast<plume::VulkanTexture *>(curr_tex.texture.get());
  auto *vk_gen = static_cast<plume::VulkanTexture *>(gen_slot.texture.get());

  // Plume's TransitionLocked(SHADER_READ) only targets VERTEX|FRAGMENT stages, not COMPUTE.
  // Explicitly order graphics color-attachment writes of prev/curr before ZeroFG/Win-FG compute
  // reads so TBDR GPUs (Mali-G57/G610) never sample half-rendered or stale tiles.
  {
    VkImageMemoryBarrier pre_barriers[2] = {};
    VkImage pre_imgs[2] = {vk_prev->vk, vk_curr->vk};
    for (int i = 0; i < 2; ++i) {
      pre_barriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      pre_barriers[i].srcAccessMask =
          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
      pre_barriers[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      pre_barriers[i].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      pre_barriers[i].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      pre_barriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      pre_barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      pre_barriers[i].image = pre_imgs[i];
      pre_barriers[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    vkCmdPipelineBarrier(
        vk_cmd->vk,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
            VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 2, pre_barriers);
  }

  bool generated = false;
  if ((g_fg.backend == FgBackend::kZeroFgAuto || g_fg.backend == FgBackend::kZeroFgCompat) &&
      g_fg.zerofg) {
    // Transition gen_slot to SHADER_READ once if UNKNOWN so ZeroFG returns it directly ready for
    // our swapchain blit without an extra barrier afterward.
    if (gen_slot.layout == plume::RenderTextureLayout::UNKNOWN) {
      TransitionLocked(s, gen_slot, plume::RenderTextureLayout::SHADER_READ);
    }
    zerofg::Image img_prev;
    img_prev.image = vk_prev->vk;
    img_prev.view = vk_prev->imageView;
    img_prev.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    img_prev.format = g_fg.in_format;
    img_prev.width = g_fg.fg_width;
    img_prev.height = g_fg.fg_height;
    img_prev.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    img_prev.tiling = VK_IMAGE_TILING_OPTIMAL;
    img_prev.view_type = VK_IMAGE_VIEW_TYPE_2D;
    img_prev.creation_facts_known = true;
    img_prev.sequence = g_fg.real_sequence[prev_idx];

    zerofg::Image img_curr = img_prev;
    img_curr.image = vk_curr->vk;
    img_curr.view = vk_curr->imageView;
    img_curr.sequence = g_fg.real_sequence[curr_idx];

    zerofg::Image img_out;
    img_out.image = vk_gen->vk;
    img_out.view = vk_gen->imageView;
    img_out.layout = (gen_slot.layout == plume::RenderTextureLayout::SHADER_READ)
                         ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                         : VK_IMAGE_LAYOUT_GENERAL;
    img_out.format = g_fg.out_format;
    img_out.width = g_fg.fg_width;
    img_out.height = g_fg.fg_height;
    img_out.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    img_out.tiling = VK_IMAGE_TILING_OPTIMAL;
    img_out.view_type = VK_IMAGE_VIEW_TYPE_2D;
    img_out.creation_facts_known = true;

    const zerofg::Status st = g_fg.zerofg->Interpolate(vk_cmd->vk, ctx_idx, img_prev, img_curr,
                                                       kZeroFgPhase, img_out);
    if (st == zerofg::Status::kSuccess) {
      const bool is_srv = (img_out.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      gen_slot.layout = is_srv ? plume::RenderTextureLayout::SHADER_READ
                               : plume::RenderTextureLayout::GENERAL;
      vk_gen->textureLayout = gen_slot.layout;
      generated = true;
    } else {
      EOT_WARN("[fg] ZeroFG Interpolate failed (status={}); bypassing frame",
               static_cast<int>(st));
    }
  } else if (g_fg.backend == FgBackend::kWinFg && g_fg.winfg) {
    TransitionLocked(s, gen_slot, plume::RenderTextureLayout::GENERAL);
    g_fg.winfg->record(vk_cmd->vk, vk_prev->imageView, vk_curr->imageView, vk_gen->imageView,
                       kWinFgAlpha, ctx_idx);
    TransitionLocked(s, gen_slot, plume::RenderTextureLayout::SHADER_READ);
    generated = true;
  }

  // Explicitly make ZeroFG/Win-FG compute/transfer writes visible to the present fragment blit.
  if (generated) {
    VkImageMemoryBarrier post_barrier{};
    post_barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    post_barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    post_barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    post_barrier.oldLayout = (gen_slot.layout == plume::RenderTextureLayout::SHADER_READ)
                                 ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                 : VK_IMAGE_LAYOUT_GENERAL;
    post_barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    post_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    post_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    post_barrier.image = vk_gen->vk;
    post_barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(
        vk_cmd->vk,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &post_barrier);
    gen_slot.layout = plume::RenderTextureLayout::SHADER_READ;
    vk_gen->textureLayout = plume::RenderTextureLayout::SHADER_READ;
    vk_gen->barrierStages = plume::RenderBarrierStage::GRAPHICS;
  }

  // Re-bind Plume's graphics pipeline layout and descriptor sets after external compute passes.
  cmd->setGraphicsPipelineLayout(s.pipeline_layout.get());
  cmd->setGraphicsDescriptorSet(s.texture_descriptor_set.get(), 0);
  if (!s.use_dynamic_ssbo && s.dummy_descriptor_set) {
    cmd->setGraphicsDescriptorSet(s.dummy_descriptor_set.get(), 1);
  }
  cmd->setGraphicsDescriptorSet(CubeTextureDescriptorSet(s), 2);
  cmd->setGraphicsDescriptorSet(s.sampler_descriptor_set.get(), 3);
  s.bound_pipeline = nullptr;
  s.bound_framebuffer = nullptr;
  s.bound_ssbo_set = nullptr;

  if (!generated) {
    g_fg_generating_now.store(false, std::memory_order_release);
    res.did_bypass = true;
    g_perf_bypass.fetch_add(1, std::memory_order_relaxed);
    return res;
  }
  g_fg_generating_now.store(true, std::memory_order_release);
  res.did_generate = true;
  res.gen_texture = &gen_slot;
  g_perf_gen.fetch_add(1, std::memory_order_relaxed);
  return res;
#endif
}

bool FrameGenPresentRealAfterMidpoint(VideoState &s, HostTexture &front_tex, u32 front_srv_index,
                                      u32 lut_srv_index, const float color_adjust[4], bool fxaa,
                                      u32 cur_slot, u32 gen_image,
                                      plume::RenderCommandSemaphore *gen_signal_sem, float fit_x,
                                      float fit_y, float fit_w, float fit_h, u32 out_w, u32 out_h,
                                      double real_work_ms, bool *swapchain_failed) {
  if (swapchain_failed) {
    *swapchain_failed = false;
  }
#if defined(EOT_D3D12)
  (void)s;
  (void)front_tex;
  (void)front_srv_index;
  (void)lut_srv_index;
  (void)color_adjust;
  (void)fxaa;
  (void)cur_slot;
  (void)gen_image;
  (void)gen_signal_sem;
  (void)fit_x;
  (void)fit_y;
  (void)fit_w;
  (void)fit_h;
  (void)out_w;
  (void)out_h;
  (void)real_work_ms;
  return false;
#else
  if (!g_fg.ready || !s.swap_chain || !s.queue || cur_slot >= kNumFrames || !gen_signal_sem ||
      !g_fg.real_cmd[cur_slot] || !g_fg.real_fence[cur_slot] ||
      !g_fg.real_acquire_sem[cur_slot] || g_fg.real_render_sem.empty()) {
    return false;
  }

  // Surface any async present failure reported by the previous pair.
  if (g_fg.present_failed.exchange(false, std::memory_order_acq_rel)) {
    // Still release gen_image so it is never orphaned on failure.
    s.swap_chain->present(gen_image, &gen_signal_sem, 1);
    if (swapchain_failed) {
      *swapchain_failed = true;
    }
    return false;
  }

  const u32 hz = s.display_refresh_hz > 0 ? s.display_refresh_hz : 60u;

  FrameGenWaitSlotFence(s, cur_slot);

  u32 image = 0;
  if (s.present_wait) {
    s.swap_chain->wait();
  }
  if (!s.swap_chain->acquireTexture(g_fg.real_acquire_sem[cur_slot].get(), &image) ||
      image >= s.swap_framebuffers.size() || image >= g_fg.real_render_sem.size()) {
    s.swap_chain->present(gen_image, &gen_signal_sem, 1);
    if (swapchain_failed) {
      *swapchain_failed = true;
    }
    return false;
  }
  // Ensure the previous in-flight pair isn't still presenting this exact swapchain image slot.
  FrameGenWaitImageNotInFlight(image);

  plume::RenderCommandList *cmd = g_fg.real_cmd[cur_slot].get();
  cmd->begin();
  cmd->setGraphicsPipelineLayout(s.pipeline_layout.get());
  cmd->setGraphicsDescriptorSet(s.texture_descriptor_set.get(), 0);
  if (!s.use_dynamic_ssbo && s.dummy_descriptor_set) {
    cmd->setGraphicsDescriptorSet(s.dummy_descriptor_set.get(), 1);
  }
  cmd->setGraphicsDescriptorSet(CubeTextureDescriptorSet(s), 2);
  cmd->setGraphicsDescriptorSet(s.sampler_descriptor_set.get(), 3);

  plume::RenderTexture *back = s.swap_chain->getTexture(image);
  plume::RenderTextureBarrier to_rt(back, plume::RenderTextureLayout::COLOR_WRITE);
  cmd->barriers(plume::RenderBarrierStage::GRAPHICS, &to_rt, 1);

  cmd->setFramebuffer(s.swap_framebuffers[image].get());
  const bool uncovered = fit_w < static_cast<float>(out_w) || fit_h < static_cast<float>(out_h);
  if (uncovered) {
    cmd->clearColor(0, plume::RenderColor(0, 0, 0, 1), nullptr, 0);
  }

  // Present the REAL frame straight from full-res `front_tex` so sharpness matches FG OFF exactly.
  const SwapchainRotation rot = CurrentSwapchainRotation(s);
  if (front_srv_index != kInvalidDescriptorIndex) {
    const RotatedViewport rvp =
        RotateViewport(fit_x, fit_y, fit_w, fit_h, static_cast<float>(out_w),
                       static_cast<float>(out_h), rot);
    const RotatedRect rsc =
        RotateRect(static_cast<i32>(fit_x), static_cast<i32>(fit_y),
                   static_cast<i32>(fit_x + fit_w), static_cast<i32>(fit_y + fit_h),
                   static_cast<i32>(out_w), static_cast<i32>(out_h), rot);
    const plume::RenderViewport vp(rvp.x, rvp.y, rvp.width, rvp.height, 0.0f, 1.0f);
    const plume::RenderRect sc(rsc.left, rsc.top, rsc.right, rsc.bottom);
    cmd->setScissors(&sc, 1);
    cmd->setViewports(&vp, 1);
    CopyPushConstants pc;
    pc.resourceDescriptorIndex = front_srv_index;
    pc.resourceDescriptorIndex2 = lut_srv_index != kInvalidDescriptorIndex ? lut_srv_index : 0u;
    pc.param0 = 1.0f;
    SelectPresentBlitMode(front_tex.width, front_tex.height, fit_w, fit_h, pc.extra);
    pc.extra[3] = fxaa ? 1.0f : 0.0f;
    pc.colorAdjust[0] = color_adjust[0];
    pc.colorAdjust[1] = color_adjust[1];
    pc.colorAdjust[2] = color_adjust[2];
    pc.colorAdjust[3] = color_adjust[3];
    pc.param1 = lut_srv_index != kInvalidDescriptorIndex ? 2.0f : 1.0f;
    pc.rect[0] = 0.0f;
    pc.rect[1] = 0.0f;
    pc.rect[2] = 1.0f;
    pc.rect[3] = 1.0f;
    const bool use_fast_blit =
        pc.extra[0] == 0.0f && pc.extra[3] == 0.0f && pc.colorAdjust[3] == 0.0f;
    plume::RenderPipeline *pso = GetPresentPipeline(s, s.swap_chain->getFormat(), use_fast_blit);
    if (pso) {
      cmd->setPipeline(pso);
      if (!uncovered) {
        cmd->discardOnNextPass();
      }
      const u32 rot_u = static_cast<u32>(rot);
      if (kCopyPushConstantByteOffset >= sizeof(rot_u))
        cmd->setGraphicsPushConstants(kCopyPushConstantRangeIndex, &rot_u, 0, sizeof(rot_u));
      cmd->setGraphicsPushConstants(kCopyPushConstantRangeIndex, &pc, kCopyPushConstantByteOffset,
                                    sizeof(pc));
      cmd->drawInstanced(3, 1, 0, 0);
    }
  }

  // Composite the exact same fresh overlay/touch UI on top of the REAL frame (zero double-ticking!).
  const RotatedExtent phys = LogicalToPhysicalExtent(out_w, out_h, rot);
  const plume::RenderViewport full_vp(0.0f, 0.0f, static_cast<float>(phys.width),
                                      static_cast<float>(phys.height), 0.0f, 1.0f);
  const plume::RenderRect full_sc(0, 0, static_cast<i32>(phys.width), static_cast<i32>(phys.height));
  cmd->setScissors(&full_sc, 1);
  cmd->setViewports(&full_vp, 1);
  RunOverlayReplayHook(cmd, s.swap_framebuffers[image].get(), out_w, out_h);

  plume::RenderTextureBarrier to_present(back, plume::RenderTextureLayout::PRESENT);
  cmd->barriers(plume::RenderBarrierStage::NONE, &to_present, 1);
  cmd->end();

  UploadRingFlushSlot(cur_slot);
  const plume::RenderCommandList *lists[] = {cmd};
  plume::RenderCommandSemaphore *wait[] = {g_fg.real_acquire_sem[cur_slot].get()};
  plume::RenderCommandSemaphore *signal[] = {g_fg.real_render_sem[image].get()};
  s.queue->executeCommandLists(lists, 1, wait, 1, signal, 1, g_fg.real_fence[cur_slot].get());
  g_fg.real_cmd_submitted[cur_slot] = true;

  // Hand BOTH FIFO presents (gen, then real) to the lightweight FG present thread so the render
  // thread can immediately start recording frame N+1 instead of stalling ~26 ms in submit_ms.
  {
    std::unique_lock<std::mutex> lock(g_fg.present_mu);
    EnsurePresentThreadLocked();
    g_fg.present_cv.wait(lock, []() { return !g_fg.present_pending; });
    g_fg.present_job = FgState::PresentJob{
        .swap_chain = s.swap_chain.get(),
        .gen_image = gen_image,
        .gen_sem = gen_signal_sem,
        .real_image = image,
        .real_sem = g_fg.real_render_sem[image].get(),
        .hz = hz,
        .real_work_ms = real_work_ms > 1.0 ? real_work_ms : g_fg.real_work_ms_ema,
    };
    g_fg.present_pending = true;
    g_fg.present_any_inflight.store(true, std::memory_order_release);
  }
  g_fg.present_cv.notify_one();
  g_fg.last_real_present = std::chrono::steady_clock::now();
  return true;
#endif
}

}  // namespace eot::gpu
